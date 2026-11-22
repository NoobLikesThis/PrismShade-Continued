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


// One thing that can be booted. Only two shapes are ever offered: a bootstrapper's
// own executable, or a RobloxPlayerBeta.exe inside a version folder. Everything is
// checked again at launch, so a hand-edited settings file cannot make the launcher
// start something that is not Roblox.
#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct Target {
   pub id: String,
   pub label: String,
   /// "bootstrapper" or "client".
   pub kind: String,
   pub detail: String,
}

fn client_versions(folder: &Path) -> Vec<PathBuf> {
   let versions = folder.join("Versions");

   let mut found: Vec<PathBuf> = fs::read_dir(versions)
      .map(|entries| {
         entries
            .filter_map(Result::ok)
            .map(|entry| entry.path().join("RobloxPlayerBeta.exe"))
            .filter(|client| client.is_file())
            .collect()
      })
      .unwrap_or_default();

   found.sort_by_key(|client| std::cmp::Reverse(client.metadata().and_then(|meta| meta.modified()).ok()));
   found
}

fn version_label(client: &Path) -> String {
   client
      .parent()
      .and_then(Path::file_name)
      .map(|name| name.to_string_lossy().trim_start_matches("version-").to_string())
      .unwrap_or_else(|| "Roblox".to_string())
}

// Anything under %LOCALAPPDATA% that is either a RobloxPlayerBeta.exe inside a
// Versions folder, or a `*strap*.exe` inside one of the bootstrapper folders we
// know by name. The check runs on where the file actually is, not on what a stored
// setting claims about it, so neither a hand-edited settings file nor a rename can
// make the launcher start something that is not Roblox.
pub fn allowed(path: &Path, local_app_data: &Path) -> bool {
   let Ok(canonical) = fs::canonicalize(path) else {
      return false;
   };
   let Ok(root) = fs::canonicalize(local_app_data) else {
      return false;
   };
   if !canonical.starts_with(&root) || !canonical.is_file() {
      return false;
   }

   let name = canonical
      .file_name()
      .map(|file| file.to_string_lossy().to_ascii_lowercase())
      .unwrap_or_default();

   // Roblox's own layout: <install>/Versions/<version>/RobloxPlayerBeta.exe
   if name == "robloxplayerbeta.exe" {
      let version_folder = canonical.parent().and_then(Path::parent).and_then(Path::file_name);
      let versions = version_folder
         .map(|folder| folder.to_string_lossy().eq_ignore_ascii_case("Versions"))
         .unwrap_or(false);
      let install = canonical
         .parent()
         .and_then(Path::parent)
         .and_then(Path::parent)
         .and_then(Path::file_name)
         .map(|folder| folder.to_string_lossy().to_ascii_lowercase());

      return versions
         && install.is_some_and(|folder| folder == "roblox" || BOOTSTRAPPERS.iter().any(|known| known.to_ascii_lowercase() == folder));
   }

   // A bootstrapper's own executable, inside its own folder.
   if !name.ends_with(".exe") || !name.contains("strap") {
      return false;
   }

   canonical.ancestors().skip(1).any(|folder| {
      folder
         .file_name()
         .map(|name| BOOTSTRAPPERS.iter().any(|known| name.to_string_lossy().eq_ignore_ascii_case(known)))
         .unwrap_or(false)
   })
}

// Every version a person could mean, newest first, bootstrappers before clients.
pub fn targets(local_app_data: &Path) -> Vec<Target> {
   let mut out = Vec::new();

   for name in BOOTSTRAPPERS {
      let folder = local_app_data.join(name);
      if !folder.is_dir() {
         continue;
      }
      let Some(exe) = bootstrapper_exe(&folder, name) else {
         continue;
      };

      out.push(Target {
         id: exe.to_string_lossy().to_string(),
         label: (*name).to_string(),
         kind: "bootstrapper".to_string(),
         detail: "Boots the version it manages".to_string(),
      });

      for client in client_versions(&folder) {
         if !allowed(&client, local_app_data) {
            continue;
         }
         out.push(Target {
            id: client.to_string_lossy().to_string(),
            label: format!("{name} {}", version_label(&client)),
            kind: "client".to_string(),
            detail: "Its own installed copy".to_string(),
         });
      }
   }

   for client in client_versions(&local_app_data.join("Roblox")) {
      if !allowed(&client, local_app_data) {
         continue;
      }
      out.push(Target {
         id: client.to_string_lossy().to_string(),
         label: format!("Roblox {}", version_label(&client)),
         kind: "client".to_string(),
         detail: "Official install".to_string(),
      });
   }

   out
}

// Runs the client, through a bootstrapper when one is installed: the bootstrapper
// is what applies the user's settings and picks the version it manages, so going
// around it would boot a different Roblox than the one they use.
//
// `wanted` is the id from Target, re-checked here: a path that is not a Roblox
// image under this account's LocalAppData is ignored and the default is used.
pub fn launch(local_app_data: &Path, wanted: Option<&str>) -> Result<String, String> {
   if let Some(id) = wanted {
      let path = PathBuf::from(id);
      if allowed(&path, local_app_data) {
         let label = path
            .file_name()
            .map(|name| name.to_string_lossy().to_string())
            .unwrap_or_else(|| "Roblox".to_string());
         return std::process::Command::new(&path)
            .current_dir(path.parent().unwrap_or(local_app_data))
            .spawn()
            .map(|_| label.trim_end_matches(".exe").to_string())
            .map_err(|error| format!("could not start {label}: {error}"));
      }
   }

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
   fn only_roblox_shaped_paths_are_allowed() {
      let folder = scratch("allowed");
      let local = &folder;

      // A real client, in Roblox's own layout.
      let version = local.join("Roblox").join("Versions").join("version-abc");
      fs::create_dir_all(&version).unwrap();
      fs::write(version.join("RobloxPlayerBeta.exe"), b"x").unwrap();
      assert!(allowed(&version.join("RobloxPlayerBeta.exe"), local));

      // A bootstrapper's own executable, in its own folder.
      let strap = local.join("Fishstrap");
      fs::create_dir_all(&strap).unwrap();
      fs::write(strap.join("Fishstrap.exe"), b"x").unwrap();
      assert!(allowed(&strap.join("Fishstrap.exe"), local));

      // Anything else, including a strap-shaped name in the wrong place.
      let elsewhere = local.join("Downloads");
      fs::create_dir_all(&elsewhere).unwrap();
      fs::write(elsewhere.join("evilstrap.exe"), b"x").unwrap();
      assert!(!allowed(&elsewhere.join("evilstrap.exe"), local));

      fs::write(local.join("RobloxPlayerBeta.exe"), b"x").unwrap();
      assert!(!allowed(&local.join("RobloxPlayerBeta.exe"), local), "not inside a Versions folder");

      fs::write(strap.join("notes.exe"), b"x").unwrap();
      assert!(!allowed(&strap.join("notes.exe"), local), "not a bootstrapper executable");

      // Outside LocalAppData entirely.
      let outside = std::env::temp_dir().join(format!("prismshade-outside-{}.exe", std::process::id()));
      fs::write(&outside, b"x").unwrap();
      assert!(!allowed(&outside, local));
      let _ = fs::remove_file(outside);
   }

   #[test]
   fn the_target_list_offers_bootstrappers_and_their_versions() {
      let folder = scratch("targets");

      let official = folder.join("Roblox").join("Versions").join("version-111");
      fs::create_dir_all(&official).unwrap();
      fs::write(official.join("RobloxPlayerBeta.exe"), b"x").unwrap();

      let strap = folder.join("Bloxstrap");
      fs::create_dir_all(&strap).unwrap();
      fs::write(strap.join("Bloxstrap.exe"), b"x").unwrap();
      let managed = strap.join("Versions").join("version-222");
      fs::create_dir_all(&managed).unwrap();
      fs::write(managed.join("RobloxPlayerBeta.exe"), b"x").unwrap();

      let list = targets(&folder);

      assert!(list.iter().any(|target| target.kind == "bootstrapper" && target.label == "Bloxstrap"));
      assert!(list.iter().any(|target| target.kind == "client" && target.label.contains("Bloxstrap")));
      assert!(list.iter().any(|target| target.kind == "client" && target.label.starts_with("Roblox ")));
      assert!(list.iter().all(|target| Path::new(&target.id).is_file()));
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
