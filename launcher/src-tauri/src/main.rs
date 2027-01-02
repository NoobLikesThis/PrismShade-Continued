#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

fn main() {
   let arguments: Vec<std::ffi::OsString> = std::env::args_os().skip(1).collect();

   // A payload build can be asked to unpack itself and stop, which needs no window,
   // no elevation and no session: `Dazed.exe --extract-kit <folder>`.
   if let Some(result) = dazed_windows_launcher_lib::extract_kit_argument(&arguments) {
      if let Err(error) = result {
         eprintln!("{error}");
         std::process::exit(2);
      }
      return;
   }

   dazed_windows_launcher_lib::start_guard();
   dazed_windows_launcher_lib::ensure_elevated();
   dazed_windows_launcher_lib::run();
}
