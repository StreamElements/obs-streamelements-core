!ifndef SE_WINDOWS_LAYOUT_NSH
!define SE_WINDOWS_LAYOUT_NSH

!define SE_MODULE "obs-streamelements-core"
!define SE_WER_KEY "Software\Microsoft\Windows\Windows Error Reporting\RuntimeExceptionHelperModules"
!define SE_UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_CODE_NAME}"

Var g_portable
Var g_pluginBase
Var g_pluginDir
Var g_legacyBin
Var g_legacyData

Function ResolveSELiveLayout
    Push $0
    Push $1
    StrCpy $g_portable "0"
    ${GetParameters} $0
    ClearErrors
    ${GetOptions} $0 "/PORTABLE" $1
    IfErrors +2
        StrCpy $g_portable "1"
    IfFileExists "$INSTDIR\portable_mode" portable
    IfFileExists "$INSTDIR\portable_mode.txt" portable
    IfFileExists "$INSTDIR\obs_portable_mode" portable
    IfFileExists "$INSTDIR\obs_portable_mode.txt" portable
    IfFileExists "$INSTDIR\selive-portable.ini" portable
    StrCmp $g_portable "1" portable

    SetShellVarContext all
    StrCpy $g_pluginBase "$APPDATA\obs-studio\plugins"
    SetShellVarContext current
    StrCpy $g_pluginDir "$g_pluginBase\${SE_MODULE}"
    StrCpy $g_legacyBin "$g_pluginDir\bin\64bit"
    StrCpy $g_legacyData "$g_pluginDir\data"
    Goto done

portable:
    StrCpy $g_portable "1"
    StrCpy $g_pluginBase "$INSTDIR\plugins"
    StrCpy $g_pluginDir "$g_pluginBase\${SE_MODULE}"
    StrCpy $g_legacyBin "$INSTDIR\obs-plugins\64bit"
    StrCpy $g_legacyData "$INSTDIR\data\obs-plugins\${SE_MODULE}"
done:
    Pop $1
    Pop $0
FunctionEnd

; NSISLockDetector enumerates the parent directory even for exact filenames.
; A missing parent throws std::filesystem::filesystem_error out of Dialog.
; NSIS's directory test also recognizes existing empty directories.
; In restartmanager mode the plug-in compares the mask to the full file
; path, so even filename-specific masks must start with '*'.
!macro SEAddLockPattern directory pattern
    IfFileExists "${directory}\*.*" 0 +2
        NSISLockDetector::AddWildcardPattern "${directory}\${pattern}"
!macroend

; Reject reparse points and user-owned directories under ProgramData.
; $0 is the directory to verify; leaves the NSIS error flag as the result.
Function CheckSELiveSharedDirectory
    Push $1
    Push $2
    Push $3
    System::Call 'kernel32::GetFileAttributesW(w r0) i .r1'
    IntOp $2 $1 & 0x410
    IntCmp $2 16 attributes_ok invalid invalid

attributes_ok:
    System::Call 'advapi32::GetNamedSecurityInfoW(w r0, i 1, i 1, *p .r1, p 0, p 0, p 0, *p .r2) i .r3'
    StrCmp $3 0 0 invalid
    System::Call 'advapi32::ConvertSidToStringSidW(p r1, *p .r3) i .r1'
    System::Call 'kernel32::LocalFree(p r2) p'
    StrCmp $1 0 invalid
    System::Call 'kernel32::lstrcpynW(w .r1, p r3, i 96) p'
    System::Call 'kernel32::LocalFree(p r3) p'
    StrCmp $1 "S-1-5-18" valid
    StrCmp $1 "S-1-5-32-544" valid invalid
valid:
    ClearErrors
    Goto done
invalid:
    SetErrors
done:
    Pop $3
    Pop $2
    Pop $1
FunctionEnd

!macro SEDeleteWerValue directory
    DeleteRegValue HKCU "${SE_WER_KEY}" "${directory}\se-crash-wer.dll"
    DeleteRegValue HKCU "${SE_WER_KEY}" "${directory}\sentry-wer.dll"
!macroend

!macro SEDeletePayload directory
    Delete "${directory}\${SE_MODULE}.dll"
    Delete "${directory}\${SE_MODULE}.pdb"
    Delete "${directory}\obs-streamelements-set-machine-config.exe"
    Delete "${directory}\obs-streamelements-set-machine-config.pdb"
    Delete "${directory}\${SE_MODULE}-streamelements-restore-script-host.exe"
    Delete "${directory}\${SE_MODULE}-streamelements-restore-script-host.pdb"
!macroend

!macro SEDeleteSentryPayload directory
    Delete "${directory}\sentry-crash.exe"
    Delete "${directory}\se-crash-wer.dll"
    Delete "${directory}\sentry-wer.dll"
!macroend

!macro SEDeleteLegacyAliases directory
    Delete "${directory}\obs-streamelements.dll"
    Delete "${directory}\obs-streamelements.pdb"
    Delete "${directory}\obs-streamelements.qt5.dymod"
    Delete "${directory}\obs-streamelements.qt5.pdb"
    Delete "${directory}\${SE_MODULE}.qt5.dymod"
    Delete "${directory}\${SE_MODULE}.qt5.pdb"
    Delete "${directory}\obs-streamelements.qt6.dymod"
    Delete "${directory}\obs-streamelements.qt6.pdb"
    Delete "${directory}\${SE_MODULE}.qt6.dymod"
    Delete "${directory}\${SE_MODULE}.qt6.pdb"
    Delete "${directory}\obs-streamelements_qt5.dll"
    Delete "${directory}\obs-streamelements_qt5.pdb"
    Delete "${directory}\${SE_MODULE}_qt5.dll"
    Delete "${directory}\${SE_MODULE}_qt5.pdb"
    Delete "${directory}\obs-streamelements_qt6.dll"
    Delete "${directory}\obs-streamelements_qt6.pdb"
    Delete "${directory}\${SE_MODULE}_qt6.dll"
    Delete "${directory}\${SE_MODULE}_qt6.pdb"
!macroend

!endif
