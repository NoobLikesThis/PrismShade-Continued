; PrismShade, spoofed single-file build: installer.
;
; Installs one executable. The kit travels inside it and is unpacked on first run,
; so there is nothing else to lay down and nothing to point at afterwards.
;
; Built by tools/build-spoofed.ps1, which passes every path in:
;
;     makensis /DOUTFILE=... /DSOURCE_EXE=... /DICON_FILE=... spoofed-installer.nsi

Unicode true
!include "MUI2.nsh"

!ifndef OUTFILE
   !define OUTFILE "PrismShade-Setup.exe"
!endif
!ifndef SOURCE_EXE
   !define SOURCE_EXE "PrismShade.exe"
!endif
!ifndef ICON_FILE
   !define ICON_FILE "icon.ico"
!endif
; The Ansel shader library, when the build had one to bundle. Without it the
; section is not offered at all rather than offered and empty.
!ifndef ANSEL_DIR
   !define NO_ANSEL
!endif

!define APPNAME "PrismShade"
!define PUBLISHER "PrismShade devs"
!define VERSION "0.1.0"
!define UNINSTKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${APPNAME}"

Caption "${APPNAME} setup"
Name "${APPNAME}"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES64\${APPNAME}"
InstallDirRegKey HKLM "Software\${APPNAME}" "InstallDir"
RequestExecutionLevel admin
SetCompressor /SOLID lzma
ShowInstDetails show

VIProductVersion "0.1.0.0"
VIAddVersionKey "ProductName" "${APPNAME}"
VIAddVersionKey "FileDescription" "${APPNAME} setup"
VIAddVersionKey "FileVersion" "0.1.0.0"
VIAddVersionKey "LegalCopyright" "${PUBLISHER}"

!define MUI_ICON "${ICON_FILE}"
!define MUI_UNICON "${ICON_FILE}"

!insertmacro MUI_PAGE_WELCOME
; Without this page an optional section has nowhere to be ticked: it exists in the
; script, the files are in the installer, and the person never sees a checkbox.
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES

; Offer to open it when the copy is done, the way a modern setup does.
!define MUI_FINISHPAGE_RUN "$INSTDIR\PrismShade.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Open PrismShade"
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

Section "PrismShade" MainSection
   SetOutPath "$INSTDIR"
   File "/oname=PrismShade.exe" "${SOURCE_EXE}"
   WriteUninstaller "$INSTDIR\Uninstall.exe"

   CreateDirectory "$SMPROGRAMS\${APPNAME}"
   CreateShortCut "$SMPROGRAMS\${APPNAME}\${APPNAME}.lnk" "$INSTDIR\PrismShade.exe"
   CreateShortCut "$SMPROGRAMS\${APPNAME}\Uninstall ${APPNAME}.lnk" "$INSTDIR\Uninstall.exe"

   WriteRegStr HKLM "Software\${APPNAME}" "InstallDir" "$INSTDIR"
   WriteRegStr HKLM "${UNINSTKEY}" "DisplayName" "${APPNAME}"
   WriteRegStr HKLM "${UNINSTKEY}" "DisplayIcon" "$INSTDIR\PrismShade.exe"
   WriteRegStr HKLM "${UNINSTKEY}" "DisplayVersion" "${VERSION}"
   WriteRegStr HKLM "${UNINSTKEY}" "Publisher" "${PUBLISHER}"
   WriteRegStr HKLM "${UNINSTKEY}" "InstallLocation" "$INSTDIR"
   WriteRegStr HKLM "${UNINSTKEY}" "UninstallString" "$\"$INSTDIR\Uninstall.exe$\""
   WriteRegStr HKLM "${UNINSTKEY}" "QuietUninstallString" "$\"$INSTDIR\Uninstall.exe$\" /S"
   WriteRegDWORD HKLM "${UNINSTKEY}" "NoModify" 1
   WriteRegDWORD HKLM "${UNINSTKEY}" "NoRepair" 1
SectionEnd

Section /o "Desktop shortcut" DesktopShortcut
   CreateShortCut "$DESKTOP\${APPNAME}.lnk" "$INSTDIR\PrismShade.exe"
SectionEnd

; Optional, and off by default. NVIDIA owns this folder; the copy is additive -
; SetOverwrite off means PrismShade never replaces a file that is already there, and
; the uninstaller leaves the library behind for the same reason.
!ifndef NO_ANSEL
Section /o "NVIDIA Ansel shader library (44 MB)" AnselSection
   SetOverwrite off
   SetOutPath "$PROGRAMFILES64\NVIDIA Corporation\Ansel"
   File /r "${ANSEL_DIR}\*.*"
   SetOverwrite on
SectionEnd
!endif

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
   !insertmacro MUI_DESCRIPTION_TEXT ${MainSection} "PrismShade itself: one executable, the kit inside it."
   !insertmacro MUI_DESCRIPTION_TEXT ${DesktopShortcut} "A shortcut on the desktop. The Start menu entry is always made."
!ifndef NO_ANSEL
   !insertmacro MUI_DESCRIPTION_TEXT ${AnselSection} "NVIDIA's shader library, 44 MB. Unticked: it is only useful if you use Ansel. Never replaces a file NVIDIA already put there, and is left behind on uninstall."
!endif
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Section "Uninstall"
   Delete "$INSTDIR\PrismShade.exe"
   Delete "$INSTDIR\Uninstall.exe"
   RMDir "$INSTDIR"

   Delete "$SMPROGRAMS\${APPNAME}\${APPNAME}.lnk"
   Delete "$SMPROGRAMS\${APPNAME}\Uninstall ${APPNAME}.lnk"
   RMDir "$SMPROGRAMS\${APPNAME}"
   Delete "$DESKTOP\${APPNAME}.lnk"

   ; The unpacked kit and the process logs live here, and nothing else does.
   RMDir /r "$LOCALAPPDATA\PrismShade"

   DeleteRegKey HKLM "${UNINSTKEY}"
   DeleteRegKey HKLM "Software\${APPNAME}"
SectionEnd
