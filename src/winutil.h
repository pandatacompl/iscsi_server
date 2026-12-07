#ifndef WINUTIL_H
#define WINUTIL_H

#include <QString>

// Small Windows helpers kept out of the Qt headers (no <windows.h> here).
namespace WinUtil {

// Encrypt a secret with DPAPI (machine scope: any account on this computer
// can decrypt it, no other computer can). Returns base64, or an empty string
// if encryption is unavailable.
QString protectSecret(const QString &plain);

// Reverse of protectSecret(). Returns false if the blob cannot be decrypted
// (e.g. the config was written on another computer).
bool unprotectSecret(const QString &blob, QString &plain);

// True when the process runs elevated (needed for physical disks and VHDX).
bool isElevated();

// Positioned read or write on a handle opened with FILE_FLAG_OVERLAPPED;
// blocks until the request completes. Windows serializes all I/O issued
// through a synchronous handle, so backends use overlapped handles to let
// requests from several worker threads reach the device at the same time.
// Returns the bytes transferred (0 at end of file) or -1, with the Win32
// error code in *error. `handle` is a HANDLE.
long long overlappedIo(void *handle, bool write, unsigned long long offset,
                       void *buffer, unsigned long length,
                       unsigned long *error = nullptr);

} // namespace WinUtil

#endif // WINUTIL_H
