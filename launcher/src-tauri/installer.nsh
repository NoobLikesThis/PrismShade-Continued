; PrismShade installer hook.
;
; NVIDIA Ansel reads its shaders from its own Program Files directory.  That
; copy is optional: it needs an elevated write into a folder NVIDIA owns, and a
; machine without Ansel, or with a locked-down folder, should still finish the
; install.  So the installer asks, and a refused or failed write is a note in
; the log, never an aborted setup.
!define PRISMSHADE_ANSEL "C:\Users\Kai\Windows-prism-shade\out\launcher-kit\ansel"

!macro NSIS_HOOK_POSTINSTALL
  StrCpy $R9 "no"
  ${IfNot} ${Silent}
    MessageBox MB_YESNO|MB_ICONQUESTION \
      "Copy the NVIDIA Ansel shader set into Program Files\NVIDIA Corporation\Ansel?$\r$\n$\r$\nChoose No to skip it - the overlay does not need it." \
      IDNO prisms_hook_ansel_skip
  ${EndIf}
  ClearErrors
  SetOutPath "$PROGRAMFILES64\NVIDIA Corporation\Ansel"
  File /r "${PRISMSHADE_ANSEL}\*.*"
  IfErrors 0 prisms_hook_ansel_ok
    DetailPrint "Ansel shaders could not be written; skipped."
    Goto prisms_hook_ansel_skip
  prisms_hook_ansel_ok:
    StrCpy $R9 "yes"
  prisms_hook_ansel_skip:
  SetOutPath "$INSTDIR"
  ${If} $R9 == "no"
    DetailPrint "Ansel shaders not installed."
  ${EndIf}
!macroend
