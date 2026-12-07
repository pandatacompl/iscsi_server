#ifndef BACKEND_FILE_H
#define BACKEND_FILE_H

#include "ibackend.h"
#include <QString>

#ifdef Q_OS_WIN
#  include <windows.h>
#else
#  include <QFile>
#  include <QMutex>
#endif

class BackendFile : public IBackend {
public:
    explicit BackendFile(const QString &filePath);
    ~BackendFile() override;

    bool open(bool readOnly, bool takeOffline = true) override;
    void close() override;
    bool isOpen() const override;
    uint64_t size() const override;
    int64_t read(uint64_t offset, uint8_t *buffer, uint32_t length) override;
    int64_t write(uint64_t offset, const uint8_t *buffer, uint32_t length) override;
    bool flush() override;
    uint32_t sectorSize() const override { return 512; }
    QString typeName() const override { return QStringLiteral("FileImage"); }
    QString path() const override { return m_filePath; }
    void setDirectIO(bool enabled) override { m_directIO = enabled; }
    void setWriteThrough(bool enabled) override { m_writeThrough = enabled; }

private:
    QString m_filePath;
    bool    m_directIO    = false;
    bool    m_writeThrough = false;
#ifdef Q_OS_WIN
    // m_handle      — buffered read/write handle (FILE_FLAG_SEQUENTIAL_SCAN).
    // m_writeHandle — NO_BUFFERING write-only handle, opened alongside m_handle
    //                 when m_directIO=true.  Bypasses the NTFS cache manager so
    //                 concurrent writes from multiple threads to different files
    //                 on the same volume are not serialised by the cache lock.
    //                 Reads always use m_handle (buffered) because the iSCSI read
    //                 path uses caller-supplied buffers that may not be 4096-aligned.
    HANDLE   m_handle      = INVALID_HANDLE_VALUE;
    HANDLE   m_writeHandle = INVALID_HANDLE_VALUE;  // NO_BUFFERING, only when m_directIO
    uint64_t m_size        = 0;
#else
    QFile  m_file;
    QMutex m_mutex;
#endif
};

#endif // BACKEND_FILE_H
