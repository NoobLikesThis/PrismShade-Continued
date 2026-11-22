fn main() {
   // The payload key is generated per build by tools/build-spoofed.ps1 and handed in
   // through the environment; it is compiled into the launcher and never written to
   // the tree.
   if let Ok(key) = std::env::var("PRISMSHADE_PAYLOAD_KEY") {
      println!("cargo:rustc-env=PRISMSHADE_PAYLOAD_KEY={key}");
   }

   // No UAC level here on purpose: elevation.rs re-launches through the shell's
   // runas verb at startup, and a link-time manifest would only duplicate that
   // with a second prompt path.
   tauri_build::build()
}
