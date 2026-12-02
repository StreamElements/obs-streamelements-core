!ifndef SE_WINDOWS_LOCKS_NSH
!define SE_WINDOWS_LOCKS_NSH

!define SE_RM_BUSY 234 ; ERROR_MORE_DATA: the zero-entry buffer would not fit
!define SE_RM_WAIT_ATTEMPTS 20

Var g_seRmSession
Var g_seRmResult

; RmRegisterResources takes a pointer to an array of UTF-16 string pointers.
; Do not register directories, glob patterns, or files absent on fresh installs.
Function SERegisterLockResource
    Exch $0
    Push $1
    Push $2

    IntCmp $g_seRmResult 0 0 done done
    System::Call 'kernel32::GetFileAttributesW(w r0) i .r1 ?e'
    Pop $2
    ${If} $1 == "-1"
        ${If} $2 != 2 ; ERROR_FILE_NOT_FOUND
        ${AndIf} $2 != 3 ; ERROR_PATH_NOT_FOUND
            StrCpy $g_seRmResult $2
        ${EndIf}
        Goto done
    ${EndIf}
    IntOp $1 $1 & 0x10 ; FILE_ATTRIBUTE_DIRECTORY
    ${If} $1 != 0
        StrCpy $g_seRmResult 5 ; ERROR_ACCESS_DENIED
        Goto done
    ${EndIf}

    System::Call '*(&w${NSIS_MAX_STRLEN} r0) p .r1'
    System::Call '*(p r1) p .r2'
    System::Call 'RstrtMgr::RmRegisterResources(i $g_seRmSession, i 1, p r2, i 0, p 0, i 0, p 0) i .r0'
    StrCpy $g_seRmResult $0
    System::Free $2
    System::Free $1

done:
    Pop $2
    Pop $1
    Pop $0
FunctionEnd

!macro SERegisterLock path
    Push "${path}"
    Call SERegisterLockResource
!macroend

!macro SERegisterPayloadLocks path
    !insertmacro SERegisterLock "${path}\${SE_MODULE}.dll"
    !insertmacro SERegisterLock "${path}\sentry-crash.exe"
    !insertmacro SERegisterLock "${path}\se-crash-wer.dll"
    !insertmacro SERegisterLock "${path}\sentry-wer.dll"
    !insertmacro SERegisterLock "${path}\obs-streamelements-set-machine-config.exe"
    !insertmacro SERegisterLock "${path}\${SE_MODULE}-streamelements-restore-script-host.exe"
!macroend

; Query only. Do not terminate OBS: it may be streaming or recording.
Function SECheckTargetLocks
    Push $0
    Push $1
    Push $2
    System::Call 'RstrtMgr::RmStartSession(*i .r0, i 0, w .r1) i .r2'
    StrCpy $g_seRmResult $2
    IntCmp $g_seRmResult 0 0 done done
    StrCpy $g_seRmSession $0

    !insertmacro SERegisterLock "$INSTDIR\bin\64bit\obs64.exe"
    !insertmacro SERegisterLock "$INSTDIR\bin\32bit\obs32.exe"
    !insertmacro SERegisterLock "$INSTDIR\bin\64bit\BsSndRpt64.exe"
    !insertmacro SERegisterLock "$INSTDIR\bin\64bit\BugSplat64.dll"
    !insertmacro SERegisterLock "$INSTDIR\bin\64bit\BugSplatHD64.exe"
    !insertmacro SERegisterLock "$INSTDIR\bin\64bit\BugSplatRc64.dll"
    !insertmacro SERegisterPayloadLocks "$g_pluginDir"
    !insertmacro SERegisterPayloadLocks "$INSTDIR\obs-plugins\64bit"
    ${If} $g_legacyBin != "$INSTDIR\obs-plugins\64bit"
        !insertmacro SERegisterPayloadLocks "$g_legacyBin"
    ${EndIf}
    IntCmp $g_seRmResult 0 0 end_session end_session

    System::Call 'RstrtMgr::RmGetList(i $g_seRmSession, *i 0, *i 0, p 0, *i 0) i .r1'
    StrCpy $g_seRmResult $1

end_session:
    System::Call 'RstrtMgr::RmEndSession(i $g_seRmSession) i'
done:
    Pop $2
    Pop $1
    Pop $0
FunctionEnd

Function RequireSELiveFilesUnlocked
    Push $0
retry:
    DetailPrint "Checking whether OBS Studio or SE.Live files are in use..."
    StrCpy $0 0
check:
    ; A fresh session observes locks released since the last check. Allow
    ; OBS to exit on its own: the updater starts setup before closing OBS.
    Call SECheckTargetLocks
    IntCmp $g_seRmResult 0 done
    IntCmp $g_seRmResult ${SE_RM_BUSY} wait_for_exit
    MessageBox MB_OK|MB_ICONSTOP "Could not check whether OBS Studio files are in use (Windows error $g_seRmResult)." /SD IDOK
    SetErrorLevel 1
    Push "Restart Manager could not check for locked OBS/SE.Live files ($g_seRmResult)"
    Call AbortByLocalError

wait_for_exit:
    IntCmp $0 ${SE_RM_WAIT_ATTEMPTS} busy 0 busy
    Sleep 500
    IntOp $0 $0 + 1
    Goto check

busy:
    MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "OBS Studio or a SE.Live component is still running. Close it, then click Retry." /SD IDCANCEL IDRETRY retry
    SetErrorLevel 1
    Push "OBS Studio or a SE.Live component is still using files"
    Call AbortByLocalError
done:
    Pop $0
FunctionEnd

!endif
