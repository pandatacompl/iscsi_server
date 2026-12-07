; iSCSI Target Server - installer. Built by `.\build.ps1 -Installer`:
;   makensis /DVERSION=x.y.z /DVERSION_STR=... /DSTAGE=<dir> /DOUTFILE=<setup.exe> installer\iscsitarget.nsi
; STAGE holds exactly what is installed (exe, Qt runtime, plugins, licenses, README.txt).
;
; - per-machine, %ProgramFiles%\Pandata\iSCSI Target, administrator rights
; - Start menu shortcut to iSCSITarget.exe (asks for elevation itself, manifest), optional desktop one
; - optional Windows Firewall rule (inbound, program-based), removed by the uninstaller
; - refuses to install / uninstall while iSCSITarget.exe runs (initiators may be connected)
; - the configuration in %LOCALAPPDATA% is kept on uninstall

Unicode true
ManifestDPIAware true
RequestExecutionLevel admin
SetCompressor /SOLID lzma

; build.ps1 -Sign: sign the generated uninstaller; a failure stops the build
!ifdef SIGNCMD
  ; sign.ps1 binds the first positional argument to -Description: pass it explicitly
  !uninstfinalize '"${SIGNCMD}" -Description "iSCSI Target Server" "%1"' = 0
!endif

!ifndef VERSION
  !error "VERSION not defined (use build.ps1 -Installer)"
!endif

!define PRODUCT     "iSCSI Target Server"
!define PUBLISHER   "Pandata Sp. z o.o."
!define EXE         "iSCSITarget.exe"
!define REGKEY      "Software\Microsoft\Windows\CurrentVersion\Uninstall\PandataIscsiTarget"
!define FWRULE      "iSCSI Target Server"
; names used by 0.0.1 and older, removed on upgrade
!define OLD_PRODUCT "PANDATA iSCSI Target"
!define OLD_FWRULE  "PANDATA iSCSI Target Server"

!include "MUI2.nsh"
!include "x64.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"

Name "${PRODUCT} ${VERSION_STR}"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES64\Pandata\iSCSI Target"
InstallDirRegKey HKLM "${REGKEY}" "InstallLocation"
BrandingText "${PRODUCT} ${VERSION_STR}"

VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=1033 "ProductName" "${PRODUCT}"
VIAddVersionKey /LANG=1033 "CompanyName" "${PUBLISHER}"
VIAddVersionKey /LANG=1033 "FileDescription" "${PRODUCT} setup"
VIAddVersionKey /LANG=1033 "FileVersion" "${VERSION_STR}"
VIAddVersionKey /LANG=1033 "ProductVersion" "${VERSION_STR}"
VIAddVersionKey /LANG=1033 "LegalCopyright" "(c) ${PUBLISHER}"

!define MUI_ABORTWARNING
!define MUI_ICON   "${__FILEDIR__}\..\app.ico"
!define MUI_UNICON "${__FILEDIR__}\..\app.ico"
!define MUI_FINISHPAGE_RUN "$INSTDIR\${EXE}"
!define MUI_FINISHPAGE_RUN_NOTCHECKED
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\README.txt"
!define MUI_FINISHPAGE_SHOWREADME_NOTCHECKED

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${STAGE}\licenses\THIRD_PARTY.txt"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

; English only, like the program itself.
!insertmacro MUI_LANGUAGE "English"

LangString S_Main      ${LANG_ENGLISH} "iSCSI Target Server (required)"
LangString S_Firewall  ${LANG_ENGLISH} "Windows Firewall rule (incoming iSCSI connections)"
LangString S_Desktop   ${LANG_ENGLISH} "Desktop shortcut"
LangString M_Running   ${LANG_ENGLISH} "iSCSI Target Server is running (${EXE}). Close it (File -> Exit, also from the tray), then press Retry."
LangString M_64        ${LANG_ENGLISH} "64-bit Windows 10 or 11 is required."

; ---------------------------------------------------------------- helpers

; Retry/cancel while iSCSITarget.exe from anywhere runs (tasklist: no plugin needed).
!macro WaitNotRunning un
Function ${un}WaitNotRunning
  retry:
    nsExec::ExecToStack 'cmd /c tasklist /FI "IMAGENAME eq ${EXE}" /NH | find /I "${EXE}" >nul'
    Pop $0
    Pop $1
    ${If} $0 == 0
      MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "$(M_Running)" IDRETRY retry
      Abort
    ${EndIf}
FunctionEnd
!macroend
!insertmacro WaitNotRunning ""
!insertmacro WaitNotRunning "un."

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "$(M_64)"
    Abort
  ${EndIf}
  SetRegView 64
  SetShellVarContext all ; per-machine: Start menu / desktop of all users
FunctionEnd

Function un.onInit
  SetRegView 64
  SetShellVarContext all
FunctionEnd

; ---------------------------------------------------------------- sections

Section "!$(S_Main)" SecMain
  SectionIn RO
  Call WaitNotRunning
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\*.*"
  WriteUninstaller "$INSTDIR\uninstall.exe"

  ; upgrade from a version with the old product name
  RMDir /r "$SMPROGRAMS\${OLD_PRODUCT}"
  Delete "$DESKTOP\${OLD_PRODUCT}.lnk"
  nsExec::Exec 'netsh advfirewall firewall delete rule name="${OLD_FWRULE}"'
  Pop $0

  CreateDirectory "$SMPROGRAMS\${PRODUCT}"
  CreateShortcut "$SMPROGRAMS\${PRODUCT}\${PRODUCT}.lnk" "$INSTDIR\${EXE}"
  CreateShortcut "$SMPROGRAMS\${PRODUCT}\README.lnk" "$INSTDIR\README.txt"
  CreateShortcut "$SMPROGRAMS\${PRODUCT}\Uninstall.lnk" "$INSTDIR\uninstall.exe"

  WriteRegStr HKLM "${REGKEY}" "DisplayName" "${PRODUCT}"
  WriteRegStr HKLM "${REGKEY}" "DisplayVersion" "${VERSION_STR}"
  WriteRegStr HKLM "${REGKEY}" "Publisher" "${PUBLISHER}"
  WriteRegStr HKLM "${REGKEY}" "URLInfoAbout" "https://pandata.com.pl"
  WriteRegStr HKLM "${REGKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "${REGKEY}" "DisplayIcon" "$INSTDIR\${EXE}"
  WriteRegStr HKLM "${REGKEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKLM "${REGKEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegDWORD HKLM "${REGKEY}" "NoModify" 1
  WriteRegDWORD HKLM "${REGKEY}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKLM "${REGKEY}" "EstimatedSize" "$0"
SectionEnd

Section "$(S_Firewall)" SecFirewall
  ; delete first: a reinstall must not leave duplicate rules
  nsExec::Exec 'netsh advfirewall firewall delete rule name="${FWRULE}"'
  Pop $0
  nsExec::ExecToLog 'netsh advfirewall firewall add rule name="${FWRULE}" dir=in action=allow program="$INSTDIR\${EXE}" protocol=TCP enable=yes profile=any'
  Pop $0
SectionEnd

Section /o "$(S_Desktop)" SecDesktop
  CreateShortcut "$DESKTOP\${PRODUCT}.lnk" "$INSTDIR\${EXE}"
SectionEnd


Section "Uninstall"
  Call un.WaitNotRunning
  nsExec::Exec 'netsh advfirewall firewall delete rule name="${FWRULE}"'
  Pop $0
  Delete "$DESKTOP\${PRODUCT}.lnk"
  RMDir /r "$SMPROGRAMS\${PRODUCT}"
  ; only what the installer put there (the configuration lives in %LOCALAPPDATA%)
  Delete "$INSTDIR\${EXE}"
  Delete "$INSTDIR\*.dll"
  Delete "$INSTDIR\README.txt"
  RMDir /r "$INSTDIR\platforms"
  RMDir /r "$INSTDIR\styles"
  RMDir /r "$INSTDIR\imageformats"
  RMDir /r "$INSTDIR\licenses"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"
  RMDir "$PROGRAMFILES64\Pandata"
  DeleteRegKey HKLM "${REGKEY}"
SectionEnd
