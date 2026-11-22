use std::fs;
use std::path::{Path, PathBuf};

use serde::Serialize;

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct Launcher {
   pub name: String,
   pub found: bool,
}

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct Install {
   pub client: Option<PathBuf>,
   pub launchers: Vec<Launcher>,
}

const BOOTSTRAPPERS: [&str; 4] = ["Bloxstrap", "Fishstrap", "Froststrap", "Voidstrap"];

fn client_in(folder: &Path) -> Option<PathBuf> {
   let versions = folder.join("Versions");

   fs::read_dir(versions)
      .ok()?
      .filter_map(Result::ok)
      .map(|entry| entry.path().join("RobloxPlayerBeta.exe"))
      .filter(|client| client.is_file())
      .max_by_key(|client| client.metadata().and_then(|meta| meta.modified()).ok())
}

// Where Roblox lives under %LOCALAPPDATA%: the official install, or a bootstrapper's own copy.
pub fn detect(local_app_data: &Path) -> Install {
   let launchers = BOOTSTRAPPERS
      .iter()
      .map(|name| Launcher { name: (*name).to_string(), found: local_app_data.join(name).is_dir() })
      .collect();

   let client = client_in(&local_app_data.join("Roblox"))
      .or_else(|| BOOTSTRAPPERS.iter().find_map(|name| client_in(&local_app_data.join(name))));

   Install { client, launchers }
}

// The bootstrapper's own executable, which does not always carry the folder's
// name: the exact match is tried first, then any `*strap*.exe` in the folder, so a
// rename does not turn auto-boot off.
fn bootstrapper_exe(folder: &Path, name: &str) -> Option<PathBuf> {
   let exact = folder.join(format!("{name}.exe"));
   if exact.is_file() {
      return Some(exact);
   }

   let mut candidates: Vec<PathBuf> = fs::read_dir(folder)
      .ok()?
      .filter_map(Result::ok)
      .map(|entry| entry.path())
      .filter(|path| path.is_file())
      .filter(|path| {
         path.extension()
            .is_some_and(|extension| extension.eq_ignore_ascii_case("exe"))
      })
      .collect();
   candidates.sort();

   candidates.into_iter().find(|path| {
      path.file_stem()
         .map(|stem| stem.to_string_lossy().to_ascii_lowercase())
         .is_some_and(|stem| stem.contains("strap"))
   })
}

// Runs the client, through a bootstrapper when one is installed: the bootstrapper
// is what applies the user's settings and picks the version it manages, so going
// around it would boot a different Roblox than the one they use.
pub fn launch(local_app_data: &Path) -> Result<String, String> {
   for name in BOOTSTRAPPERS {
      let folder = local_app_data.join(name);
      if !folder.is_dir() {
         continue;
      }
      let Some(own) = bootstrapper_exe(&folder, name) else {
         continue;
      };
      return std::process::Command::new(&own)
         .current_dir(&folder)
         .spawn()
         .map(|_| (*name).to_string())
         .map_err(|error| format!("could not start {name}: {error}"));
   }

   let install = detect(local_app_data);
   let client = install.client.ok_or("Roblox is not installed where this account keeps it")?;
   std::process::Command::new(&client)
      .spawn()
      .map(|_| "Roblox".to_string())
      .map_err(|error| format!("could not start Roblox: {error}"))
}

#[cfg(test)]
mod tests {
   use super::*;

   fn scratch(name: &str) -> PathBuf {
      let folder = std::env::temp_dir().join(format!("prismshade-roblox-test-{name}-{}", std::process::id()));

      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();

      folder
   }

   #[test]
   fn nothing_installed_finds_nothing() {
      let install = detect(&scratch("none"));

      assert!(install.client.is_none());
      assert!(install.launchers.iter().all(|launcher| !launcher.found));
   }

   #[test]
   fn the_official_client_is_found() {
      let folder = scratch("official");
      let version = folder.join("Roblox").join("Versions").join("version-abc");

      fs::create_dir_all(&version).unwrap();
      fs::write(version.join("RobloxPlayerBeta.exe"), b"x").unwrap();

      assert_eq!(detect(&folder).client, Some(version.join("RobloxPlayerBeta.exe")));
   }

   #[test]
   fn a_bootstrapper_copy_is_found_and_listed() {      let folder = scratch("fishstrap");
      let version = folder.join("Fishstrap").join("Versions").join("version-1");

      fs::create_dir_all(&version).unwrap();
      fs::write(version.join("RobloxPlayerBeta.exe"), b"x").unwrap();

      let install = detect(&folder);

      assert!(install.client.is_some());
      assert!(install.launchers.iter().any(|launcher| launcher.name == "Fishstrap" && launcher.found));
      assert!(install.launchers.iter().any(|launcher| launcher.name == "Voidstrap" && !launcher.found));
   }

   #[test]
   fn a_bootstrapper_with_a_renamed_executable_is_still_found() {
      let folder = scratch("renamed");
      let own = folder.join("Bloxstrap");

      fs::create_dir_all(&own).unwrap();
      fs::write(own.join("Bloxstrap-Settings.json"), b"{}").unwrap();
      fs::write(own.join("Bloxstrap-Custom.exe"), b"x").unwrap();

      assert_eq!(bootstrapper_exe(&own, "Bloxstrap"), Some(own.join("Bloxstrap-Custom.exe")));
   }

   #[test]
   fn a_bootstrapper_folder_without_an_executable_is_skipped() {
      let folder = scratch("no-exe");
      let own = folder.join("Fishstrap");

      fs::create_dir_all(&own).unwrap();
      fs::write(own.join("Fishstrap.dll"), b"x").unwrap();

      assert_eq!(bootstrapper_exe(&own, "Fishstrap"), None);
   }
}
