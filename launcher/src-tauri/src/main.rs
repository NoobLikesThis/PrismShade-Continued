#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

fn main() {
   prismshade_windows_launcher_lib::ensure_elevated();
   prismshade_windows_launcher_lib::run();
}
