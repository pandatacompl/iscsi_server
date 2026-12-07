#include "winutil.h"
#include <QByteArray>

#ifdef Q_OS_WIN
#include <windows.h>
#include <wincrypt.h>
#include <dpapi.h>

namespace {
// Fixed extra entropy: a blob is only useful to this application.
const char kEntropy[] = "PANDATA iSCSI Target CHAP v1";
}

QString WinUtil::protectSecret(const QString &plain)
{
    QByteArray in = plain.toUtf8();
    DATA_BLOB inBlob  { (DWORD)in.size(), reinterpret_cast<BYTE*>(in.data()) };
    DATA_BLOB entropy { (DWORD)(sizeof(kEntropy) - 1),
                        reinterpret_cast<BYTE*>(const_cast<char*>(kEntropy)) };
    DATA_BLOB outBlob {};
    if (!CryptProtectData(&inBlob, L"iSCSI CHAP secret", &entropy, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN | CRYPTPROTECT_LOCAL_MACHINE, &outBlob))
        return QString();
    QByteArray out(reinterpret_cast<const char*>(outBlob.pbData), (int)outBlob.cbData);
    LocalFree(outBlob.pbData);
    return QString::fromLatin1(out.toBase64());
}

bool WinUtil::unprotectSecret(const QString &blob, QString &plain)
{
    QByteArray in = QByteArray::fromBase64(blob.toLatin1());
    if (in.isEmpty()) return false;
    DATA_BLOB inBlob  { (DWORD)in.size(), reinterpret_cast<BYTE*>(in.data()) };
    DATA_BLOB entropy { (DWORD)(sizeof(kEntropy) - 1),
                        reinterpret_cast<BYTE*>(const_cast<char*>(kEntropy)) };
    DATA_BLOB outBlob {};
    if (!CryptUnprotectData(&inBlob, nullptr, &entropy, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &outBlob))
        return false;
    plain = QString::fromUtf8(reinterpret_cast<const char*>(outBlob.pbData), (int)outBlob.cbData);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    return true;
}

bool WinUtil::isElevated()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    TOKEN_ELEVATION elevation {};
    DWORD size = 0;
    BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
    CloseHandle(token);
    return ok && elevation.TokenIsElevated;
}

long long WinUtil::overlappedIo(void *handle, bool write, unsigned long long offset,
                                void *buffer, unsigned long length, unsigned long *error)
{
    // A fresh event per request: each concurrent request needs its own, and
    // creating one costs about a microsecond, far below any disk I/O.
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        if (error) *error = GetLastError();
        return -1;
    }
    OVERLAPPED ov = {};
    ov.Offset     = (DWORD)(offset & 0xFFFFFFFFull);
    ov.OffsetHigh = (DWORD)(offset >> 32);
    ov.hEvent     = ev;

    BOOL ok = write ? WriteFile((HANDLE)handle, buffer, length, nullptr, &ov)
                    : ReadFile((HANDLE)handle, buffer, length, nullptr, &ov);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    DWORD done = 0;
    if (ok || err == ERROR_IO_PENDING) {
        // Also covers synchronous completion (cached I/O often completes inline).
        ok  = GetOverlappedResult((HANDLE)handle, &ov, &done, TRUE);
        err = ok ? ERROR_SUCCESS : GetLastError();
    }
    CloseHandle(ev);

    if (!ok) {
        if (!write && err == ERROR_HANDLE_EOF) return 0;
        if (error) *error = err;
        return -1;
    }
    return (long long)done;
}

#else  // non-Windows: no DPAPI; secrets stay in plain text

QString WinUtil::protectSecret(const QString &) { return QString(); }
bool WinUtil::unprotectSecret(const QString &, QString &) { return false; }
bool WinUtil::isElevated() { return true; }
long long WinUtil::overlappedIo(void *, bool, unsigned long long, void *, unsigned long,
                                unsigned long *error) { if (error) *error = 1; return -1; }

#endif
