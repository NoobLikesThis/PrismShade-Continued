use std::path::{Path, PathBuf};
use std::process::Command;

use crate::kit;

#[cfg(windows)]
const CREATE_NEW_CONSOLE: u32 = 0x0000_0010;

// Resolve a Windows system tool by its real System32 path, never through the
// elevated process's path search where the executable folder comes first.
#[cfg(windows)]
pub(crate) fn system_directory() -> std::path::PathBuf {
   #[link(name = "kernel32")]
   extern "system" {
      fn GetSystemDirectoryW(buffer: *mut u16, length: u32) -> u32;
   }

   let mut buffer = [0u16; 260];
   let length = unsafe { GetSystemDirectoryW(buffer.as_mut_ptr(), buffer.len() as u32) } as usize;
   if length > 0 && length < buffer.len() {
      return std::path::PathBuf::from(String::from_utf16_lossy(&buffer[..length]));
   }
   std::env::var_os("SystemRoot")
      .or_else(|| std::env::var_os("WINDIR"))
      .map(std::path::PathBuf::from)
      .unwrap_or_else(|| std::path::PathBuf::from(r"C:\Windows"))
      .join("System32")
}

#[cfg(not(windows))]
pub(crate) fn system_directory() -> std::path::PathBuf {
   std::path::PathBuf::from(r"C:\Windows\System32")
}

pub(crate) fn system_tool(name: &str) -> std::path::PathBuf {
   system_directory().join(name)
}

#[cfg(windows)]
pub(crate) fn hide_console(command: &mut Command) {
   use std::os::windows::process::CommandExt;
   command.creation_flags(0x0800_0000);
}

#[cfg(not(windows))]
pub(crate) fn hide_console(_command: &mut Command) {}

// The kit's watcher keeps its live console open, as it does when it is double-clicked.
// Depth is armed by the launcher's own supervisor for every session, so the watcher
// no longer carries a switch for it: a session without depth is not a session this
// launcher starts.
pub fn start_watcher(kit_dir: &Path, close_roblox: bool) -> Result<(), String> {
   let injector = kit_dir.join("injector.exe");

   if !injector.is_file() {
      return Err("injector.exe is not in the kit folder".to_string());
   }

   let mut command = Command::new(&injector);

   command.current_dir(kit_dir);
   // The controller decides whether ending it ends the game: 1 kills the adopted
   // client with the job, 0 leaves it running.
   command.env("PRISMSHADE_CLOSE_ROBLOX", if close_roblox { "1" } else { "0" });

   #[cfg(windows)]
   {
      use std::os::windows::process::CommandExt;

      command.creation_flags(CREATE_NEW_CONSOLE);
   }

   command
      .spawn()
      .map(|_| ())
      .map_err(|error| format!("could not start injector.exe: {error}"))
}

const DLSS_RUNTIME_FILES: [&str; 7] = [
   "sl.interposer.dll",
   "sl.common.dll",
   "sl.dlss_g.dll",
   "sl.dlss.dll",
   "sl.pcl.dll",
   "sl.reflex.dll",
   "nvngx_dlssg.dll",
];
const FSR_RUNTIME_FILES: [&str; 3] = [
   "amd_fidelityfx_loader_dx12.dll",
   "amd_fidelityfx_framegeneration_dx12.dll",
   "amd_fidelityfx_upscaler_dx12.dll",
];

fn has_files(dir: &Path, names: &[&str]) -> bool {
   names.iter().all(|name| dir.join(name).is_file())
}

// Prefer the bundled kit's runtime when it is complete, so a stale or partial
// per-user folder from an older build cannot shadow the DLLs the kit shipped
// with. Fall back to the per-user folder only when the kit has no complete set.
fn choose_framegen_dir(kit_dir: &Path, persistent: Option<&Path>, backend: &str) -> Option<PathBuf> {
   let kit = kit_dir.join("prismshade-framegen");
   let candidates = [Some(kit), persistent.map(Path::to_path_buf)];
   let complete = |dir: &Path| match backend {
      "dlss" => has_files(dir, &DLSS_RUNTIME_FILES),
      "fsr" => has_files(dir, &FSR_RUNTIME_FILES),
      _ => has_files(dir, &DLSS_RUNTIME_FILES) || has_files(dir, &FSR_RUNTIME_FILES),
   };
   if let Some(dir) = candidates.iter().flatten().find(|dir| complete(dir)) {
      return Some(dir.clone());
   }
   candidates.iter().flatten().find(|dir| {
      dir.join("sl.interposer.dll").is_file() || dir.join("amd_fidelityfx_loader_dx12.dll").is_file()
   }).cloned()
}

pub fn open_overlay(
   kit_dir: &Path,
   output_height: u32,
   frame_generation: bool,
   frame_generation_backend: &str,
   capture_fps: u32,
) -> Result<(), String> {
   let name = kit::overlay_name(kit_dir).ok_or("the kit has no overlay executable")?;

   let mut command = Command::new(kit_dir.join(name));
   command.current_dir(kit_dir);
   if output_height > 0 {
      // The overlay grows its window to this height and scales the captured frame
      // into it; zero removes the variable so a previous session cannot leak in.
      command.env("PRISMSHADE_OUTPUT", output_height.to_string());
   } else {
      command.env_remove("PRISMSHADE_OUTPUT");
   }
   command.env("PRISMSHADE_FRAMEGEN", if frame_generation { "1" } else { "0" });
   // Always set explicitly so the launcher choice overrides any inherited env var.
   command.env(
      "PRISMSHADE_FRAMEGEN_MODE",
      if frame_generation { frame_generation_backend } else { "off" },
   );
   if std::env::var_os("PRISMSHADE_FRAMEGEN_DIR").is_none() {
      let persistent_fg = std::env::var_os("LOCALAPPDATA")
         .map(|base| Path::new(&base).join("PrismShade").join("prismshade-framegen"));
      if let Some(dir) = choose_framegen_dir(kit_dir, persistent_fg.as_deref(),
         if frame_generation { frame_generation_backend } else { "off" }) {
         command.env("PRISMSHADE_FRAMEGEN_DIR", dir);
      }
   }
   // The overlay sets the encoder's timeline from this and writes it into the take.
   command.env("PRISMSHADE_RECORD_FPS", capture_fps.to_string());

   command
      .spawn()
      .map(|_| ())
      .map_err(|error| format!("could not start {name}: {error}"))
}

// Asks the kit's own windows to close, the way its fixtures do. Nothing is killed.
#[cfg(windows)]
pub fn stop_session() -> Result<u32, String> {
   use windows_sys::Win32::UI::WindowsAndMessaging::{FindWindowExW, PostMessageW, WM_CLOSE};

   fn wide(text: &str) -> Vec<u16> {
      text.encode_utf16().chain(std::iter::once(0)).collect()
   }

   let mut posted = 0;

   for class in ["PrismShadeShaderOverlay", "PrismShadeController"] {
      let class = wide(class);
      let mut previous = std::ptr::null_mut();

      loop {
         let window = unsafe { FindWindowExW(std::ptr::null_mut(), previous, class.as_ptr(), std::ptr::null()) };

         if window.is_null() {
            break;
         }

         if unsafe { PostMessageW(window, WM_CLOSE, 0, 0) } != 0 {
            posted += 1;
         }

         previous = window;
      }
   }

   Ok(posted)
}

#[cfg(not(windows))]
pub fn stop_session() -> Result<u32, String> {
   Err("stopping the kit only works on Windows".to_string())
}

pub fn reveal(path: &Path) -> Result<(), String> {
   if !path.exists() {
      return Err(format!("could not open {}: path does not exist", path.display()));
   }

   #[cfg(windows)]
   {
      if path.is_dir() {
         return shell_execute("explore", path, None)
            .map_err(|error| format!("could not open Explorer at {}: {error}", path.display()));
      }

      // Explorer lives in the Windows directory, never in System32.
      let explorer = explorer_path();
      if !explorer.is_file() {
         return Err(format!(
            "could not open Explorer: {} does not exist",
            explorer.display()
         ));
      }
      return shell_execute("open", &explorer, Some(&explorer_select_argument(path)))
         .map_err(|error| format!("could not open Explorer for {}: {error}", path.display()));
   }

   #[cfg(not(windows))]
   {
      let folder = if path.is_dir() { path } else { path.parent().unwrap_or(path) };
      let mut command = Command::new("xdg-open");
      command.arg(folder);
      command
         .spawn()
         .map(|_| ())
         .map_err(|error| format!("could not open {}: {error}", folder.display()))
   }
}

pub fn open_with_default(path: &Path) -> Result<(), String> {
   if !path.exists() {
      return Err(format!("could not open {}: path does not exist", path.display()));
   }

   #[cfg(windows)]
   {
      return shell_execute("open", path, None)
         .map_err(|error| format!("could not open {}: {error}", path.display()));
   }

   #[cfg(not(windows))]
   {
      let mut command = Command::new("xdg-open");
      command.arg(path);
      command
         .spawn()
         .map(|_| ())
         .map_err(|error| format!("could not open {}: {error}", path.display()))
   }
}

// Explorer.exe ships in the Windows directory, not in System32.
#[cfg(windows)]
pub(crate) fn explorer_path() -> std::path::PathBuf {
   std::env::var_os("SystemRoot")
      .or_else(|| std::env::var_os("WINDIR"))
      .map(std::path::PathBuf::from)
      .unwrap_or_else(|| std::path::PathBuf::from(r"C:\Windows"))
      .join("explorer.exe")
}

#[cfg(windows)]
fn explorer_select_argument(path: &Path) -> String {
   format!("/select,\"{}\"", path.display())
}

#[cfg(windows)]
fn shell_execute(verb: &str, target: &Path, parameters: Option<&str>) -> Result<(), String> {
   use std::os::windows::ffi::OsStrExt;
   use windows_sys::Win32::UI::Shell::ShellExecuteW;
   use windows_sys::Win32::UI::WindowsAndMessaging::SW_SHOWNORMAL;

   fn wide(text: &std::ffi::OsStr) -> Vec<u16> {
      text.encode_wide().chain(std::iter::once(0)).collect()
   }

   let verb = wide(std::ffi::OsStr::new(verb));
   let target = wide(target.as_os_str());
   let parameters = parameters.map(|text| wide(std::ffi::OsStr::new(text)));
   let result = unsafe {
      ShellExecuteW(
         std::ptr::null_mut(),
         verb.as_ptr(),
         target.as_ptr(),
         parameters.as_ref().map_or(std::ptr::null(), |value| value.as_ptr()),
         std::ptr::null(),
         SW_SHOWNORMAL,
      )
   };
   let code = result as isize;

   if code > 32 {
      Ok(())
   } else {
      Err(shell_error(code))
   }
}

#[cfg(windows)]
fn shell_error(code: isize) -> String {
   let message = match code {
      0 => "the system is out of memory or resources",
      2 => "the file was not found",
      3 => "the path was not found",
      5 => "access was denied",
      8 => "the system is out of memory",
      26 => "a sharing violation occurred",
      27 => "the file association is incomplete",
      28 => "the DDE transaction timed out",
      29 => "the DDE transaction failed",
      30 => "the DDE transaction is still busy",
      31 => "there is no application associated with the file",
      32 => "the required DLL was not found",
      _ => "the shell reported a failure",
   };
   format!("Windows shell error {code}: {message}")
}

#[cfg(test)]
mod tests {
   use super::*;

   fn fg_scratch(name: &str) -> PathBuf {
      let folder = std::env::temp_dir().join(format!("prismshade-control-{name}-{}", std::process::id()));
      let _ = std::fs::remove_dir_all(&folder);
      std::fs::create_dir_all(&folder).unwrap();
      folder
   }

   fn write_dlls(dir: &Path, names: &[&str]) {
      std::fs::create_dir_all(dir).unwrap();
      for name in names {
         std::fs::write(dir.join(name), b"x").unwrap();
      }
   }

   #[test]
   fn bundled_complete_runtime_beats_a_partial_persistent_folder() {
      let kit = fg_scratch("kit");
      let persistent = fg_scratch("persistent");
      write_dlls(&kit.join("prismshade-framegen"), &DLSS_RUNTIME_FILES);
      write_dlls(&persistent, &["sl.interposer.dll"]);
      let chosen = choose_framegen_dir(&kit, Some(&persistent), "dlss").unwrap();
      assert_eq!(chosen, kit.join("prismshade-framegen"));
      let _ = std::fs::remove_dir_all(&kit);
      let _ = std::fs::remove_dir_all(&persistent);
   }

   #[test]
   fn complete_persistent_runtime_is_used_when_the_kit_has_none() {
      let kit = fg_scratch("kit-empty");
      let persistent = fg_scratch("persistent-complete");
      write_dlls(&persistent, &DLSS_RUNTIME_FILES);
      let chosen = choose_framegen_dir(&kit, Some(&persistent), "dlss").unwrap();
      assert_eq!(chosen, persistent);
      let _ = std::fs::remove_dir_all(&kit);
      let _ = std::fs::remove_dir_all(&persistent);
   }

   #[test]
   fn backend_selection_picks_the_directory_with_a_complete_runtime() {
      let kit = fg_scratch("kit-fsr");
      let persistent = fg_scratch("persistent-dlss");
      write_dlls(&kit.join("prismshade-framegen"), &FSR_RUNTIME_FILES);
      write_dlls(&persistent, &DLSS_RUNTIME_FILES);
      assert_eq!(choose_framegen_dir(&kit, Some(&persistent), "dlss"), Some(persistent.clone()));
      assert_eq!(choose_framegen_dir(&kit, Some(&persistent), "fsr"),
         Some(kit.join("prismshade-framegen")));
      let _ = std::fs::remove_dir_all(&kit);
      let _ = std::fs::remove_dir_all(&persistent);
   }

   #[test]
   fn revealing_a_missing_path_reports_the_path_without_spawning() {
      let missing = std::env::temp_dir().join(format!("prismshade-missing-reveal-{}", std::process::id()));
      let _ = std::fs::remove_dir_all(&missing);
      let error = reveal(&missing).unwrap_err();
      assert!(error.contains(&missing.display().to_string()), "{error}");
      assert!(error.contains("path does not exist"), "{error}");

      let error = open_with_default(&missing).unwrap_err();
      assert!(error.contains(&missing.display().to_string()), "{error}");
      assert!(error.contains("path does not exist"), "{error}");
   }

   #[cfg(windows)]
   #[test]
   fn explorer_path_is_the_windows_directory_not_system32() {
      let explorer = explorer_path();
      assert!(explorer.is_file(), "{} is not a file", explorer.display());
      assert_eq!(
         explorer.file_name().and_then(|name| name.to_str()).map(str::to_ascii_lowercase),
         Some("explorer.exe".to_string())
      );
      let explorer_text = explorer.to_string_lossy().to_ascii_lowercase();
      assert!(!explorer_text.contains("\\system32\\"), "{explorer_text}");

      let root = std::env::var_os("SystemRoot")
         .or_else(|| std::env::var_os("WINDIR"))
         .map(std::path::PathBuf::from)
         .unwrap_or_else(|| std::path::PathBuf::from(r"C:\Windows"));
      assert_eq!(explorer, root.join("explorer.exe"));
   }

   #[cfg(windows)]
   #[test]
   fn select_argument_quotes_paths_with_spaces() {
      assert_eq!(
         explorer_select_argument(Path::new(r"C:\Users\Example\Videos\PrismShade Captures\take-1\color.mp4")),
         r#"/select,"C:\Users\Example\Videos\PrismShade Captures\take-1\color.mp4""#
      );
   }

   #[cfg(windows)]
   #[test]
   fn shell_error_names_the_code() {
      let error = shell_error(5);
      assert!(error.contains("5"), "{error}");
      assert!(error.contains("access was denied"), "{error}");
   }
}
