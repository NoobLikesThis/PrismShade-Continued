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
!include "nsDialogs.nsh"

!ifndef OUTFILE
   !define OUTFILE "PrismShade-Setup.exe"
!endif
!ifndef SOURCE_EXE
   !define SOURCE_EXE "PrismShade.exe"
!endif
!ifndef ICON_FILE
   !define ICON_FILE "icon.ico"
!endif
!ifndef LICENSES_DIR
   !define LICENSES_DIR "licenses"
!endif
; The Ansel shader library, when the build had one to bundle. Without it the
; section is not offered at all rather than offered and empty.
!ifndef ANSEL_DIR
   !define NO_ANSEL
!endif
!ifdef ANSEL_DIR
   !if "${ANSEL_DIR}" == ""
      !define NO_ANSEL
   !endif
!endif

!define APPNAME "PrismShade"
!define PUBLISHER "PrismShade devs"
; The version comes from the launcher's tauri.conf.json through build-spoofed.ps1.
; One source; this file only defaults when makensis is run by hand.
!ifndef APP_VERSION
   !define APP_VERSION "0.1.0"
!endif
!define VERSION "${APP_VERSION}"
!define UNINSTKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${APPNAME}"

; The uninstaller's answers. Set in un.onInit so a silent uninstall behaves like the
; page's defaults rather than deleting a folder the page never asked about.
Var UnKeepEffects
Var UnBackupEffects
Var UnKeepControl
Var UnBackupControl
Var UnEffectCount

Caption "${APPNAME} setup"
Name "${APPNAME}"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES64\${APPNAME}"
InstallDirRegKey HKLM "Software\${APPNAME}" "InstallDir"
RequestExecutionLevel admin
SetCompressor /SOLID lzma
ShowInstDetails show

VIProductVersion "${APP_VERSION}.0"
VIAddVersionKey "ProductName" "${APPNAME}"
VIAddVersionKey "FileDescription" "${APPNAME} setup"
VIAddVersionKey "FileVersion" "${APP_VERSION}.0"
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
UninstPage custom un.effectsPage un.effectsPageLeave
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

Function un.onInit
   StrCpy $UnKeepEffects 1
   ${If} ${Silent}
      ; A silent uninstall writes no copy anywhere: nobody asked, and a 300 MB write is
      ; a poor surprise. Keeping the folder needs no prompt.
      StrCpy $UnBackupEffects 0
   ${Else}
      StrCpy $UnBackupEffects 1
   ${EndIf}
FunctionEnd

; The page the ticket asked for: see what is there, choose what survives.
Function un.effectsPage
   nsExec::ExecToStack 'cmd /c dir /s /b "$LOCALAPPDATA\PrismShade\user-effects\*.fx" 2>nul | find /c /v ""'
   Pop $0
   Pop $UnEffectCount
   ${If} $UnEffectCount == ""
      StrCpy $UnEffectCount "0"
   ${EndIf}
   ; nsExec hands back the line ending; a count reads better without it.
   ${Do}
      StrCpy $0 $UnEffectCount 1 -1
      ${If} $0 != "$\r"
      ${AndIf} $0 != "$\n"
         ${ExitDo}
      ${EndIf}
      StrCpy $UnEffectCount $UnEffectCount -1
   ${Loop}
   ${If} $UnEffectCount == "0"
      Abort
   ${EndIf}

   !insertmacro MUI_HEADER_TEXT "Your effects" "PrismShade found effects you installed yourself."

   nsDialogs::Create 1018
   Pop $0
   ${If} $0 == error
      Abort
   ${EndIf}

   ${NSD_CreateLabel} 0 0 100% 30u "$UnEffectCount effect file(s) live in your own folder. They are not part of PrismShade:$\r$\n$LOCALAPPDATA\PrismShade\user-effects"
   Pop $0

   ${NSD_CreateCheckbox} 0 38u 100% 12u "Keep my effects where they are (recommended)"
   Pop $UnKeepControl
   ${NSD_SetState} $UnKeepControl 1

   ${NSD_CreateCheckbox} 0 56u 100% 12u "Save a backup copy in Documents\PrismShade Effects"
   Pop $UnBackupControl
   ${NSD_SetState} $UnBackupControl 1

   ${NSD_CreateLabel} 0 76u 100% 32u "The backup is a second copy and is written before anything is removed. Untick Keep as well to have the folder deleted after the copy exists."
   Pop $0

   nsDialogs::Show
FunctionEnd

Function un.effectsPageLeave
   ${NSD_GetState} $UnKeepControl $UnKeepEffects
   ${NSD_GetState} $UnBackupControl $UnBackupEffects
FunctionEnd

; Copies the person's effects to Documents, beside a note that says where they came
; from and how to put them back. Used by the installer's upgrade path and by the
; uninstaller, so both leave the same kind of copy behind.
!macro backup_effects SOURCE
   nsExec::ExecToLog 'cmd /c xcopy /E /I /Y /Q "${SOURCE}" "$DOCUMENTS\PrismShade Effects"'
   Pop $0
   ClearErrors
   FileOpen $1 "$DOCUMENTS\PrismShade Effects\where-this-came-from.txt" w
   ${IfNot} ${Errors}
      FileWrite $1 "PrismShade kept this copy of your effects when it was removed.$\r$\n$\r$\nOriginal folder: ${SOURCE}$\r$\nTo restore: reinstall PrismShade, then copy Shaders and Textures from here back to that path.$\r$\nNothing in this folder is encrypted; the files are plain .fx, .fxh and textures.$\r$\n"
      FileClose $1
   ${EndIf}
!macroend

; An upgrade deletes the kit before the launcher can read it, and the launcher is what
; moves hand-installed effects into user-effects. The library is moved aside here, and
; the launcher adopts it on the next start: a move, not a copy, so the payload does not
; have to write the whole library out again.
!macro stage_effects
   ${If} ${FileExists} "$LOCALAPPDATA\PrismShade\kit\prismshade-shaders\*.*"
      RMDir /r "$LOCALAPPDATA\PrismShade\pending-effects"
      nsExec::Exec 'cmd /c move /Y "$LOCALAPPDATA\PrismShade\kit\prismshade-shaders" "$LOCALAPPDATA\PrismShade\pending-effects"'
      Pop $1
   ${EndIf}
!macroend

; Stops only PrismShade-owned processes. The resolved image path decides, never the
; file name: eurotrucks2.exe is also the real Euro Truck Simulator 2 executable and
; injector.exe is a common modding tool, and killing those by name was killing other
; people's programs. The current process is excluded so the uninstaller does not
; delete itself mid-run.
!macro stop_owned_processes
   InitPluginsDir
   FileOpen $2 "$PLUGINSDIR\stop-owned.ps1" w
   FileWrite $2 "Get-CimInstance Win32_Process | Where-Object { $$_.ExecutablePath -and ($$_.ExecutablePath.StartsWith($\"$INSTDIR$\" + [System.IO.Path]::DirectorySeparatorChar, [System.StringComparison]::OrdinalIgnoreCase) -or $$_.ExecutablePath.StartsWith($\"$$env:LOCALAPPDATA\PrismShade$\" + [System.IO.Path]::DirectorySeparatorChar, [System.StringComparison]::OrdinalIgnoreCase)) -and $$_.ProcessId -ne $$PID } | ForEach-Object { Stop-Process -Id $$_.ProcessId -Force -ErrorAction SilentlyContinue }$\r$\n"
   FileClose $2
   nsExec::Exec '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$PLUGINSDIR\stop-owned.ps1"'
   Pop $1
   Delete "$PLUGINSDIR\stop-owned.ps1"
!macroend

; An upgrade used to delete the old install before the new one was written, so a
; failed write left nothing installed. The new launcher is written over the old one
; first; nothing is removed until that write has succeeded.
Section "-Before install"
   !insertmacro stop_owned_processes
   Sleep 700
   !insertmacro stage_effects
SectionEnd

Section "PrismShade" MainSection
   SetOutPath "$INSTDIR"
   ClearErrors
   File "/oname=PrismShade.exe" "${SOURCE_EXE}"
   ${If} ${Errors}
      ; A write that did not land is not a successful install, and silent mode must not
      ; report one: the exit code is what a script checks.
      ${IfNot} ${Silent}
         MessageBox MB_ICONSTOP|MB_OK "PrismShade could not be replaced. Close it, then run the setup again."
      ${EndIf}
      SetErrorLevel 3
      Abort
   ${EndIf}
   ; Only now is the old unpacked kit removed: the new launcher is on disk and will
   ; unpack its own payload on first run. A failed write above left it untouched.
   RMDir /r "$LOCALAPPDATA\PrismShade\kit"
   SetOutPath "$INSTDIR\licenses"
   File /r "${LICENSES_DIR}\*.*"
   SetOutPath "$INSTDIR"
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
   ; A running launcher or overlay holds its files open; the uninstaller used to
   ; leave them behind silently.
   !insertmacro stop_owned_processes
   Sleep 700
   Delete "$INSTDIR\PrismShade.exe"
   Delete "$INSTDIR\Uninstall.exe"
   RMDir /r "$INSTDIR\licenses"
   RMDir "$INSTDIR"

   Delete "$SMPROGRAMS\${APPNAME}\${APPNAME}.lnk"
   Delete "$SMPROGRAMS\${APPNAME}\Uninstall ${APPNAME}.lnk"
   RMDir "$SMPROGRAMS\${APPNAME}"
   Delete "$DESKTOP\${APPNAME}.lnk"

   ; An upgrade staged the old library instead of silently deleting it. Fold it into
   ; the person's folder before the copy is taken.
   ${If} ${FileExists} "$LOCALAPPDATA\PrismShade\pending-effects\*.*"
      CreateDirectory "$LOCALAPPDATA\PrismShade\user-effects\Shaders\From an older kit"
      nsExec::ExecToLog 'cmd /c xcopy /E /I /Y /Q "$LOCALAPPDATA\PrismShade\pending-effects" "$LOCALAPPDATA\PrismShade\user-effects\Shaders\From an older kit"'
      Pop $0
      RMDir /r "$LOCALAPPDATA\PrismShade\pending-effects"
   ${EndIf}

   ; The person's own effects. Kept by default; the copy is written before the folder
   ; is touched, and the folder is only removed when Keep was unticked.
   ${If} $UnBackupEffects == 1
   ${AndIf} ${FileExists} "$LOCALAPPDATA\PrismShade\user-effects\*.*"
      !insertmacro backup_effects "$LOCALAPPDATA\PrismShade\user-effects"
   ${EndIf}
   ${If} $UnKeepEffects != 1
      RMDir /r "$LOCALAPPDATA\PrismShade\user-effects"
   ${EndIf}

   ; The kit and the logs. user-effects is not touched here.
   RMDir /r "$LOCALAPPDATA\PrismShade\kit"
   RMDir /r "$LOCALAPPDATA\PrismShade\Logs"

   DeleteRegKey HKLM "${UNINSTKEY}"
   DeleteRegKey HKLM "Software\${APPNAME}"
SectionEnd
