# iSCSI Target Server for Windows

iSCSI target server (RFC 3720) for Windows with a Qt GUI. It exports physical disks, partitions,
disk image files, VHD/VHDX files and software RAID arrays (RAID 0 / 1 / 5 / JBOD) as iSCSI LUNs
on TCP port 3260. Supports CHAP and mutual CHAP, persistent reservations and changing targets
and LUNs while the server is running.

Physical disk access and VHDX attach require running as Administrator.

Website: [pandata.com.pl](https://pandata.com.pl)

## Build

Requirements: Qt 5.14+ (Core, GUI, Widgets, Network, Concurrent), MinGW-w64 or MSVC 2017+,
Windows SDK 10+.

```powershell
qmake iSCSITarget.pro
mingw32-make
```

or `.\build.ps1` (Qt 5.14.2 + MinGW 7.3.0; `-Deploy` copies the Qt DLLs, `-Installer` builds
the NSIS installer). The version is in `src/version.h`.

## License

Copyright (C) 2026 [Pandata Sp. z o.o.](https://pandata.com.pl)

This program is free software: you can redistribute it and/or modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, either version 3 of
the License, or (at your option) any later version. It is distributed WITHOUT ANY WARRANTY.
See [LICENSE](LICENSE). Third-party components: [installer/THIRD_PARTY.txt](installer/THIRD_PARTY.txt).
