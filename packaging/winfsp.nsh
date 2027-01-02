; Installs WinFsp, embedded from WINFSP_MSI, unless there is one already. NSIS
; is 32-bit, as is the registry view WinFsp writes to. Uninstalling makebelieve
; leaves WinFsp, as other programs may use it.
ReadRegStr $0 HKLM "SOFTWARE\WinFsp" "InstallDir"
StrCmp $0 "" 0 winfsp_done
MessageBox MB_YESNO|MB_ICONQUESTION \
  "makebelieve mounts its outputs through WinFsp, a filesystem driver that is not installed.$\r$\n$\r$\nInstall WinFsp now?" \
  /SD IDYES IDNO winfsp_done
InitPluginsDir
SetOutPath "$PLUGINSDIR"
File "/oname=winfsp.msi" "${WINFSP_MSI}"
SetOutPath "$INSTDIR"
ClearErrors
ExecWait 'msiexec /i "$PLUGINSDIR\winfsp.msi" /qn /norestart' $0
; $0 is undefined if msiexec did not start, so report ERROR_INSTALL_FAILURE.
IfErrors 0 +2
StrCpy $0 1603
StrCmp $0 "0" winfsp_done
StrCmp $0 "3010" 0 winfsp_failed
SetRebootFlag true
Goto winfsp_done
winfsp_failed:
; Exit with msiexec's code, as a silent install shows no message.
SetErrorLevel $0
DetailPrint "Installing WinFsp failed: msiexec exited with $0"
MessageBox MB_OK|MB_ICONEXCLAMATION \
  "WinFsp could not be installed (msiexec exited with $0). Install it from https://winfsp.dev/rel/ before running makebelieve." \
  /SD IDOK
winfsp_done:
