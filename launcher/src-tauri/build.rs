fn main() {
   // No UAC level here on purpose: elevation.rs re-launches through the shell's
   // runas verb at startup, and a link-time manifest would only duplicate that
   // with a second prompt path.
   tauri_build::build()
}
