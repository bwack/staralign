; Per-user installer for staralign; needs no administrator rights.
; Build from the project folder with:  make installer
Unicode true
!include "MUI2.nsh"
!include "LogicLib.nsh"

!define UNKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\staralign"
!define PS '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$INSTDIR\path.ps1"'

Name "staralign"
OutFile "..\staralign-setup.exe"
InstallDir "$LOCALAPPDATA\Programs\staralign"
RequestExecutionLevel user

!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

!macro UpdatePath action
  nsExec::ExecToLog '${PS} ${action} "$INSTDIR"'
  Pop $0
  ${If} $0 != 0
    MessageBox MB_ICONEXCLAMATION "Could not update PATH. The folder is: $INSTDIR" /SD IDOK
  ${EndIf}
  ; tell running programs that the environment changed
  SendMessage ${HWND_BROADCAST} ${WM_WININICHANGE} 0 "STR:Environment" /TIMEOUT=5000
!macroend

Section "Install"
  SetOutPath "$INSTDIR"
  File "..\staralign.exe"
  File "path.ps1"
  File "..\LICENSE"
  File "..\THIRD-PARTY.txt"
  WriteUninstaller "$INSTDIR\uninstall.exe"
  WriteRegStr HKCU "${UNKEY}" "DisplayName" "staralign"
  WriteRegStr HKCU "${UNKEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${UNKEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKCU "${UNKEY}" "InstallLocation" "$INSTDIR"
  WriteRegDWORD HKCU "${UNKEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNKEY}" "NoRepair" 1
  !insertmacro UpdatePath add

  SearchPath $1 "ffmpeg.exe"
  SearchPath $2 "ffprobe.exe"
  ${If} $1 == ""
  ${OrIf} $2 == ""
    MessageBox MB_ICONINFORMATION "staralign needs ffmpeg, which was not found.$\n$\nInstall it with:  winget install Gyan.FFmpeg" /SD IDOK
  ${EndIf}
SectionEnd

Section "Uninstall"
  !insertmacro UpdatePath remove
  Delete "$INSTDIR\staralign.exe"
  Delete "$INSTDIR\path.ps1"
  Delete "$INSTDIR\LICENSE"
  Delete "$INSTDIR\THIRD-PARTY.txt"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"          ; only if nothing else is left in it
  DeleteRegKey HKCU "${UNKEY}"
SectionEnd
