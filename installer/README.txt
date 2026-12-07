iSCSI Target Server for Windows — share physical disks, partitions, disk images
(raw, VHD, VHDX) and software RAID 0/1/5/JBOD arrays over the network as iSCSI disks
(RFC 3720, TCP port 3260).

USE AT YOUR OWN RISK
This program gives network clients direct read/write access to disks and can take local
disks offline. A wrong configuration or a fault may damage or destroy data. Back up your
data first. You use it at your own risk and take responsibility for the consequences.
To the extent permitted by applicable law, Pandata Sp. z o.o. gives no warranty and accepts
no liability for data loss or other damage (see also GNU GPL v3, sections 15-16).

GETTING STARTED
  Start -> iSCSI Target Server (iSCSITarget.exe). The program asks for administrator
  rights (UAC): it needs direct disk access.

  1. "Add Target": enter the IQN; optionally CHAP (and mutual CHAP).
  2. "Add LUN": pick a physical disk, a partition, an image file, a VHD/VHDX or a RAID array.
  3. Pick the IP interface and press "Start". Connect from the initiator (Windows: iSCSI
     Initiator, Linux: open-iscsi) to this computer, port 3260.

  The configuration is saved automatically to
  %LOCALAPPDATA%\iSCSI-Target\iSCSI Target Server\config.json and restored at start-up.
  Closing the window keeps the server running in the system tray; File -> Exit stops it.

IMPORTANT
  * A disk shared read-write must not be used by Windows at the same time: "Take offline"
    (default for physical disks) takes its volumes offline while the LUN is open.
  * Two initiators writing the same LUN need a cluster file system or reservations
    (SCSI persistent reservations are supported); otherwise the data is corrupted.
  * The installer can add a Windows Firewall rule for the program (inbound, port 3260).

LICENSE
  Free software under the GNU General Public License, version 3 or later.
  Copyright (C) 2026 Pandata Sp. z o.o. Source code: https://pandata.com.pl
  License texts of this program and of the third-party components: licenses\ folder,
  and in the program: Help -> Licenses.

  Contact: info@pandata.com.pl
