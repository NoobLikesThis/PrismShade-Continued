#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

fn main() {
   let arguments: Vec<String> = std::env::args().skip(1).collect();

   // A payload build can be asked to unpack itself and stop, which needs no window,
   // no elevation and no session: `PrismShade.exe --extract-kit <folder>`.
   if let Some(result) = prismshade_windows_launcher_lib::extract_kit_argument(&arguments) {
      if let Err(error) = result {
         eprintln!("{error}");
         std::process::exit(2);
      }
      return;
   }

   // `PrismShade.exe --ps-run <file>`: run one of the kit's own exes straight
   // from the payload, in memory, so it never lands on disk.
   if arguments.first().map(String::as_str) == Some("--ps-run") {
      let name = arguments.get(1).cloned().unwrap_or_default();
      let forwarded: Vec<String> = arguments.iter().skip(2).cloned().collect();
      if let Err(error) = prismshade_windows_launcher_lib::run_from_payload(&name, &forwarded) {
         eprintln!("{error}");
         std::process::exit(2);
      }
      return;
   }

   prismshade_windows_launcher_lib::start_guard();
   prismshade_windows_launcher_lib::ensure_elevated();
   prismshade_windows_launcher_lib::run();
}
