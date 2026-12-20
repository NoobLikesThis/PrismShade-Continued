; PrismShade installer hook.
;
; NVIDIA Ansel reads its shaders from its own Program Files directory.  That
; copy is optional: it needs an elevated write into a folder NVIDIA owns, and a
; machine without Ansel, or with a locked-down folder, should still finish the
; install.  So the installer asks, and a refused or failed write is a note in
; the log, never an aborted setup.
; The Ansel shader set is optional and only exists in a build that stages it:
; the build has to pass PRISMSHADE_ANSEL as a define (as build-spoofed.ps1 does
; for the other installer). Without it the hook compiles and offers nothing -
; the old default was one developer's machine path, so no other machine could
; build the bundle at all.
!macro NSIS_HOOK_POSTINSTALL
!ifdef PRISMSHADE_ANSEL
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
!endif
!macroend
