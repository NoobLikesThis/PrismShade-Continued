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
!include "LogicLib.nsh"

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

; MUI_BGCOLOR tints the welcome and finish panels; every other page is a plain
; Win32 dialog with the system's own colours, which is why the install page came up
; white. This paints the dialog and its controls in the app's palette, on every page.
!define LVM_SETBKCOLOR 0x1001
!define LVM_SETTEXTCOLOR 0x1024
!define LVM_SETTEXTBKCOLOR 0x1026

Function theme_page
   SetCtlColors $HWNDPARENT "F4F4F8" "0F0F14"

   ; Status line, details log, and the "Show details" button.
   GetDlgItem $0 $HWNDPARENT 1006
   ${If} $0 != 0
      SetCtlColors $0 "F4F4F8" "0F0F14"
   ${EndIf}
   GetDlgItem $0 $HWNDPARENT 1000
   ${If} $0 != 0
      SetCtlColors $0 "9AA0AD" "0F0F14"
   ${EndIf}
   GetDlgItem $0 $HWNDPARENT 1004
   ${If} $0 != 0
      SetCtlColors $0 "F4F4F8" "0F0F14"
   ${EndIf}

   ; The components list keeps the system colours: theming a ListView needs
   ; owner-draw, and a failed enumeration here ran on the page callback - the setup
   ; came up and never drew. White list, dark page, working installer.

   ; Back, Next, Cancel.
   GetDlgItem $0 $HWNDPARENT 1
   ${If} $0 != 0
      SetCtlColors $0 "F4F4F8" "1A1B22"
   ${EndIf}
   GetDlgItem $0 $HWNDPARENT 2
   ${If} $0 != 0
      SetCtlColors $0 "F4F4F8" "1A1B22"
   ${EndIf}
   GetDlgItem $0 $HWNDPARENT 3
   ${If} $0 != 0
      SetCtlColors $0 "F4F4F8" "1A1B22"
   ${EndIf}
FunctionEnd

!define MUI_PAGE_CUSTOMFUNCTION_SHOW theme_page
!insertmacro MUI_PAGE_WELCOME
; Without this page an optional section has nowhere to be ticked: it exists in the
; script, the files are in the installer, and the person never sees a checkbox.
!define MUI_PAGE_CUSTOMFUNCTION_SHOW theme_page
!insertmacro MUI_PAGE_COMPONENTS
!define MUI_PAGE_CUSTOMFUNCTION_SHOW theme_page
!insertmacro MUI_PAGE_DIRECTORY
!define MUI_PAGE_HEADER_TEXT "Installing"
!define MUI_PAGE_HEADER_SUBTEXT "Please wait while PrismShade is installed."
!define MUI_PAGE_CUSTOMFUNCTION_SHOW theme_page
!insertmacro MUI_PAGE_INSTFILES

; Offer to open it when the copy is done, the way a modern setup does.
!define MUI_FINISHPAGE_RUN "$INSTDIR\PrismShade.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Open PrismShade"
!define MUI_PAGE_CUSTOMFUNCTION_SHOW theme_page
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; Runs first, before any file is written. An older PrismShade is stopped, its program
; folder removed, and the kit it unpacked in LocalAppData deleted: that unpacked kit
; is what made a fresh install keep running a broken payload, and no amount of
; reinstalling the executable could change it.
Section "-Before install"
   ReadRegStr $0 HKLM "${UNINSTKEY}" "InstallLocation"
   ${If} $0 != ""
      nsExec::Exec 'taskkill /IM eurotrucks2.exe /F'
      Pop $1
      nsExec::Exec 'taskkill /IM injector.exe /F'
      Pop $1
      nsExec::Exec 'taskkill /IM prismshade-injector.exe /F'
      Pop $1
      Sleep 700
      ; The kit only. user-effects is the person's own folder and outlives every
      ; install, update and uninstall.
      RMDir /r "$LOCALAPPDATA\PrismShade\kit"
      RMDir /r "$0"
   ${Else}
      ; A portable copy leaves no registry entry but still leaves its kit behind.
      RMDir /r "$LOCALAPPDATA\PrismShade\kit"
   ${EndIf}
SectionEnd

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

   ; The kit and the logs. user-effects stays: it is the person's own work.
   RMDir /r "$LOCALAPPDATA\PrismShade\kit"
   RMDir /r "$LOCALAPPDATA\PrismShade\Logs"

   DeleteRegKey HKLM "${UNINSTKEY}"
   DeleteRegKey HKLM "Software\${APPNAME}"
SectionEnd
