!ifndef SE_INSTALLER_DIAGNOSTICS
!define SE_INSTALLER_DIAGNOSTICS

Var g_setupLog
Var g_setupLogPath
Var g_payloadStep
Var g_payloadTarget
Var g_payloadReason
Var g_payloadError
Var g_payloadFailed

!macro SELog text
    Push "${text}"
    Call LogSetupDetail
!macroend

; A failed diagnostic write must not mask a real install error or create one.
Function LogSetupDetail
    Exch $R9
    Push $R8
    StrCpy $R8 "0"
    IfErrors 0 +2
        StrCpy $R8 "1"
    DetailPrint "$R9"
    StrCmp $g_setupLog "" +2
        FileWriteUTF16LE $g_setupLog "$R9$\r$\n"
    ClearErrors
    StrCmp $R8 "1" 0 +2
        SetErrors
    Pop $R8
    Pop $R9
FunctionEnd

Function OpenSetupLog
    ; Do not make an elevated write to a caller-supplied path. Create a fresh
    ; directory, readable but not writable by ordinary users, and never reuse it.
    System::Call 'ole32::CoCreateGuid(g .r1) i .r2'
    StrCmp $2 0 0 unavailable
    SetShellVarContext all
    StrCpy $0 "$APPDATA\SE.Live-Setup-$1"
    SetShellVarContext current
    Call CreateProtectedDirectory
    IfErrors unavailable
    StrCpy $g_setupLogPath "$0\install.log"
    FileOpen $g_setupLog "$g_setupLogPath" w
    IfErrors unavailable
    FileWriteWord $g_setupLog 0xFEFF
    ClearErrors
    !insertmacro SELog "SE.Live installer ${PRODUCT_VERSION} (setup ${SETUP_VERSION})"
    Return
unavailable:
    StrCpy $g_setupLog ""
    StrCpy $g_setupLogPath ""
    ClearErrors
FunctionEnd

!macro SEPayloadStep step target
    StrCpy $g_payloadStep "${step}"
    StrCpy $g_payloadTarget "${target}"
    StrCpy $g_payloadReason ""
    StrCpy $g_payloadError ""
    !insertmacro SELog "[$g_payloadStep] $g_payloadTarget"
!macroend

!macro SEPayloadCheck unwind
    IfErrors 0 +3
        Call LogPayloadFailure
        Goto ${unwind}
!macroend

; Without /REBOOTOK, NSIS Rename calls MoveFileW too, but only exposes an
; error flag. Capture GetLastError in the same call, before logging or cleanup.
!macro SEMoveFile source dest
    Push $7
    System::Call 'kernel32::MoveFileW(w "${source}", w "${dest}") i .r7 ?e'
    Pop $g_payloadError
    ${If} $7 == 0
        StrCpy $g_payloadReason "MoveFileW failed"
        SetErrors
    ${Else}
        StrCpy $g_payloadError ""
    ${EndIf}
    Pop $7
!macroend

Function LogPayloadFailure
    StrCmp $g_payloadFailed "" 0 done
    StrCpy $g_payloadFailed "1"
    !insertmacro SELog "FAILED [$g_payloadStep] $g_payloadTarget"
    StrCmp $g_payloadReason "" 0 +2
        StrCpy $g_payloadReason "NSIS reported a failure without a Windows error code"
    !insertmacro SELog "Reason: $g_payloadReason"
    Call LogPayloadWin32Error
done:
FunctionEnd

Function LogPayloadWin32Error
    StrCmp $g_payloadError "" done
    Push $0
    Push $1
    Push $2
    StrCpy $1 $g_payloadError
    System::Call 'kernel32::FormatMessageW(i 0x1200, p 0, i r1, i 0, w .r0, i ${NSIS_MAX_STRLEN}, p 0) i .r2'
    ${If} $2 == 0
        !insertmacro SELog "Win32 error $g_payloadError"
    ${Else}
        ; FormatMessageW normally appends CRLF. Trim it so one error is one line.
        StrCpy $1 $0 2 -2
        StrCmp $1 "$\r$\n" 0 +2
            StrCpy $0 $0 -2
        !insertmacro SELog "Win32 error $g_payloadError: $0"
    ${EndIf}
    Pop $2
    Pop $1
    Pop $0
done:
FunctionEnd

!macro SERollbackMove source dest
    !insertmacro SELog "[rollback] ${source} -> ${dest}"
    ClearErrors
    !insertmacro SEMoveFile "${source}" "${dest}"
    ${If} ${Errors}
        !insertmacro SELog "[rollback] MoveFileW failed"
        Call LogPayloadWin32Error
    ${Else}
        !insertmacro SELog "[rollback] rename succeeded"
    ${EndIf}
!macroend

Function ShowSetupLogLocation
    ${If} $g_setupLogPath != ""
        DetailPrint "Setup log: $g_setupLogPath"
    ${Else}
        DetailPrint "Could not create the setup log. Save the installer Details instead."
    ${EndIf}
FunctionEnd

!endif
