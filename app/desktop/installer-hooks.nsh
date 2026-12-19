; kismet.exe can still be watching an editor. Closing it does not close the editor,
; and the next launch of the app watches that editor again.
!macro NSIS_HOOK_PREINSTALL
  !insertmacro CheckIfAppIsRunning "$INSTDIR\kismet.exe" "${PRODUCTNAME}"
!macroend

!macro NSIS_HOOK_PREUNINSTALL
  !insertmacro CheckIfAppIsRunning "$INSTDIR\kismet.exe" "${PRODUCTNAME}"
  ; "Delete the application data" covers the settings and the stored provider keys.
  ${If} $DeleteAppDataCheckboxState = 1
  ${AndIf} $UpdateMode <> 1
    nsExec::Exec '"$INSTDIR\kismet.exe" forget'
    Pop $0
  ${EndIf}
!macroend
