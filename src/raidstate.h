#ifndef RAIDSTATE_H
#define RAIDSTATE_H

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QString>
#include <QThread>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

// "Was this redundant array closed cleanly?", kept in a small file next to the
// configuration. BackendRaid sets the flag before the first write after open
// and clears it on a clean close; if it is still set at the next open, the
// server or the computer died with writes in flight, so RAID 5 parity (and
// RAID 1 mirrors) may disagree ("write hole") and the array is resynchronised.
//
// The flag is written synchronously (QSaveFile: temp file, flush, rename):
// an acknowledged write must never be possible without it on disk. It is
// keyed by the array's members (not by IQN or LUN id), so renaming a target
// does not lose it. Without setPath() the store is off: nothing is recorded.
namespace RaidState {

inline QMutex &mutex() { static QMutex m; return m; }
inline QString &pathRef() { static QString p; return p; }

inline void setPath(const QString &path)
{
    QMutexLocker l(&mutex());
    pathRef() = path;
}

// Reads the dirty keys. A missing file means nothing is dirty; a file that
// exists but cannot be read or parsed is not trusted (ok = false).
inline QJsonObject load(bool &ok)
{
    ok = true;
    const QString p = pathRef();
    QFile f(p);
    if (!f.exists())
        return QJsonObject();
    if (!f.open(QIODevice::ReadOnly)) { ok = false; return QJsonObject(); }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) { ok = false; return QJsonObject(); }
    return doc.object();
}

inline bool isDirty(const QString &key)
{
    QMutexLocker l(&mutex());
    if (pathRef().isEmpty())
        return false;
    bool ok = true;
    const QJsonObject o = load(ok);
    // An unreadable state file may have lost a dirty flag: resync to be safe.
    return !ok || o.value(key).toBool(false);
}

// Returns false if the state could not be stored.
inline bool setDirty(const QString &key, bool dirty)
{
    QMutexLocker l(&mutex());
    const QString p = pathRef();
    if (p.isEmpty())
        return true;
    bool ok = true;
    QJsonObject o = load(ok);
    if (!ok) {
        // "Cannot open" (transient sharing violation, antivirus, ...) must not
        // be treated like "corrupt": rewriting the file would erase the dirty
        // flags of the other arrays. Retry a few times, then give up; callers
        // keep the array dirty when this returns false.
        for (int i = 0; i < 5 && !ok; ++i) {
            QFile probe(p);
            if (probe.exists() && !probe.open(QIODevice::ReadOnly)) {
                QThread::msleep(20);
                o = load(ok);
                continue;
            }
            break;   // opens fine (or vanished): load() failed on the content
        }
        if (!ok) {
            QFile probe(p);
            if (probe.exists() && !probe.open(QIODevice::ReadOnly))
                return false;   // still cannot be opened: do not overwrite
            // Opened but not valid JSON: it is unrecoverable, so start over
            // with this key only (the other keys are lost) and keep a copy.
            probe.close();
            QFile::remove(p + ".corrupt");
            QFile::copy(p, p + ".corrupt");
            o = QJsonObject();
        }
    }
    if (dirty) o.insert(key, true); else o.remove(key);
    QDir().mkpath(QFileInfo(p).absolutePath());
    QSaveFile f(p);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Compact));
    if (!f.commit())
        return false;
    // The file has been replaced: from here on "false" must not be returned for
    // a clean store, or callers would assume the old (dirty) content is still
    // there. Losing a clean write only causes a needless resync.
    if (!dirty)
        return true;
#ifdef Q_OS_WIN
    // QSaveFile renames without MOVEFILE_WRITE_THROUGH: make the final file
    // durable before returning, so "dirty" is on stable storage before the
    // first write is acknowledged.
    HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(p).utf16()),
                           GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const BOOL flushed = FlushFileBuffers(h);
    CloseHandle(h);
    return flushed != 0;
#else
    return true;
#endif
}

} // namespace RaidState

#endif // RAIDSTATE_H
