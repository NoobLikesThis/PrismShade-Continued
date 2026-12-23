use std::path::Path;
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

pub fn open_overlay(
   kit_dir: &Path,
   output_height: u32,
   frame_generation: bool,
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
   #[cfg(windows)]
   let opener = system_tool("explorer.exe");
   #[cfg(not(windows))]
   let opener = std::path::PathBuf::from("open");

   let mut command = Command::new(opener);
   command.arg(path);
   hide_console(&mut command);
   command
      .spawn()
      .map(|_| ())
      .map_err(|error| format!("could not open {}: {error}", path.display()))
}
