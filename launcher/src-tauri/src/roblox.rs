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
   fn a_bootstrapper_copy_is_found_and_listed() {
      let folder = scratch("fishstrap");
      let version = folder.join("Fishstrap").join("Versions").join("version-1");

      fs::create_dir_all(&version).unwrap();
      fs::write(version.join("RobloxPlayerBeta.exe"), b"x").unwrap();

      let install = detect(&folder);

      assert!(install.client.is_some());
      assert!(install.launchers.iter().any(|launcher| launcher.name == "Fishstrap" && launcher.found));
      assert!(install.launchers.iter().any(|launcher| launcher.name == "Voidstrap" && !launcher.found));
   }
}
