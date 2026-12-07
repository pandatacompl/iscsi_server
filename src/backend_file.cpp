#include "backend_file.h"
#include "winutil.h"
#include <QDebug>

BackendFile::BackendFile(const QString &filePath)
    : m_filePath(filePath)
#ifndef Q_OS_WIN
    , m_file(filePath)
#endif
{
}

BackendFile::~BackendFile()
{
    close();
}

#ifdef Q_OS_WIN

bool BackendFile::open(bool readOnly, bool /*takeOffline*/)
{
    m_readOnly = readOnly;
    DWORD access = GENERIC_READ;
    if (!readOnly) access |= GENERIC_WRITE;

    // Primary handle: buffered, used for all reads and as fallback for writes.
    // FILE_FLAG_SEQUENTIAL_SCAN hints the prefetcher for sequential iSCSI access.
    // FILE_FLAG_OVERLAPPED: requests from several worker threads run in
    // parallel instead of being serialized on the handle.
    DWORD flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OVERLAPPED;
    if (m_writeThrough)
        flags |= FILE_FLAG_WRITE_THROUGH;

    m_handle = CreateFileW(
        reinterpret_cast<LPCWSTR>(m_filePath.utf16()),
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        flags,
        nullptr
    );

    if (m_handle == INVALID_HANDLE_VALUE) {
        qWarning() << "BackendFile: failed to open" << m_filePath << "err:" << GetLastError();
        return false;
    }

    LARGE_INTEGER sz;
    m_size = GetFileSizeEx(m_handle, &sz) ? (uint64_t)sz.QuadPart : 0;

    // Secondary write handle: FILE_FLAG_NO_BUFFERING bypasses the NTFS cache
    // manager, allowing concurrent writes from multiple threads on the same
    // volume to proceed in parallel (no shared cache-manager lock).
    // Only opened when m_directIO is set (RAID backends set this flag; they
    // guarantee 4096-aligned offsets, lengths and buffers).
    if (m_directIO && !readOnly) {
        m_writeHandle = CreateFileW(
            reinterpret_cast<LPCWSTR>(m_filePath.utf16()),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED,
            nullptr
        );
        if (m_writeHandle == INVALID_HANDLE_VALUE) {
            qWarning() << "BackendFile: failed to open NO_BUFFERING write handle for"
                       << m_filePath << "- falling back to buffered writes, err:" << GetLastError();
            // Non-fatal: writes will use the buffered handle instead.
        }
    }

    return true;
}

void BackendFile::close()
{
    if (m_writeHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_writeHandle);
        m_writeHandle = INVALID_HANDLE_VALUE;
    }
    if (m_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_handle);
        m_handle = INVALID_HANDLE_VALUE;
        m_size   = 0;
    }
}

bool BackendFile::isOpen() const { return m_handle != INVALID_HANDLE_VALUE; }
uint64_t BackendFile::size() const { return m_size; }

int64_t BackendFile::read(uint64_t offset, uint8_t *buffer, uint32_t length)
{
    if (m_handle == INVALID_HANDLE_VALUE) return -1;

    unsigned long err = 0;
    long long n = WinUtil::overlappedIo(m_handle, false, offset, buffer, length, &err);
    if (n < 0)
        qWarning() << "BackendFile::read failed: offset=" << offset << "err=" << err;
    return n;
}

int64_t BackendFile::write(uint64_t offset, const uint8_t *buffer, uint32_t length)
{
    if (m_readOnly || m_handle == INVALID_HANDLE_VALUE) return -1;

    // Prefer the NO_BUFFERING write handle (avoids NTFS cache-manager lock,
    // enabling true parallelism from RAID worker threads).
    HANDLE h = (m_writeHandle != INVALID_HANDLE_VALUE) ? m_writeHandle : m_handle;

    unsigned long err = 0;
    long long n = WinUtil::overlappedIo(h, true, offset, const_cast<uint8_t *>(buffer), length, &err);
    if (n < 0)
        qWarning() << "BackendFile::write failed: offset=" << offset << "err=" << err;
    return n;
}

bool BackendFile::flush()
{
    if (m_handle != INVALID_HANDLE_VALUE)
        return FlushFileBuffers(m_handle) != 0;
    return true;
}

#else  // non-Windows fallback (QFile + mutex)

bool BackendFile::open(bool readOnly, bool /*takeOffline*/)
{
    m_readOnly = readOnly;
    QIODevice::OpenMode mode = readOnly ? QIODevice::ReadOnly : QIODevice::ReadWrite;
    if (!m_file.open(mode)) {
        qWarning() << "BackendFile: failed to open" << m_filePath << m_file.errorString();
        return false;
    }
    return true;
}
void BackendFile::close()      { if (m_file.isOpen()) m_file.close(); }
bool BackendFile::isOpen() const { return m_file.isOpen(); }
uint64_t BackendFile::size() const { return (uint64_t)m_file.size(); }

int64_t BackendFile::read(uint64_t offset, uint8_t *buffer, uint32_t length)
{
    QMutexLocker lock(&m_mutex);
    if (!m_file.isOpen() || !m_file.seek(offset)) return -1;
    return m_file.read(reinterpret_cast<char*>(buffer), length);
}
int64_t BackendFile::write(uint64_t offset, const uint8_t *buffer, uint32_t length)
{
    if (m_readOnly) return -1;
    QMutexLocker lock(&m_mutex);
    if (!m_file.isOpen() || !m_file.seek(offset)) return -1;
    return m_file.write(reinterpret_cast<const char*>(buffer), length);
}
bool BackendFile::flush()
{
    QMutexLocker lock(&m_mutex);
    if (m_file.isOpen()) return m_file.flush();
    return true;
}

#endif
