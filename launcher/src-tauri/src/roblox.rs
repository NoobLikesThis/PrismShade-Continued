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

fn clients_in(folder: &Path) -> Vec<PathBuf> {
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
   found.sort_by_key(|client| {
      std::cmp::Reverse(client.metadata().and_then(|meta| meta.modified()).ok())
   });
   found
}

fn client_in(folder: &Path) -> Option<PathBuf> {
   clients_in(folder).into_iter().next()
}

fn client_modified(client: &Path) -> Option<std::time::SystemTime> {
   client.metadata().and_then(|meta| meta.modified()).ok()
}

// Official Roblox changed its install root to Program Files while older copies
// under %LOCALAPPDATA%\Roblox\Versions were left behind.  Both are scanned so a
// stale leftover cannot keep the launcher on the previous build after an update.
fn program_files_roots() -> Vec<PathBuf> {
   let mut roots = Vec::new();
   for key in ["ProgramFiles", "ProgramFiles(x86)"] {
      let Some(base) = std::env::var_os(key) else {
         continue;
      };
      let root = PathBuf::from(base).join("Roblox");
      if root.is_dir() && !roots.contains(&root) {
         roots.push(root);
      }
   }
   roots
}

fn detect_in(local_app_data: &Path, program_roots: &[PathBuf]) -> Install {
   let launchers = BOOTSTRAPPERS
      .iter()
      .map(|name| Launcher { name: (*name).to_string(), found: local_app_data.join(name).is_dir() })
      .collect();

   let mut candidates = Vec::new();
   if let Some(client) = client_in(&local_app_data.join("Roblox")) {
      candidates.push(client);
   }
   for name in BOOTSTRAPPERS {
      if let Some(client) = client_in(&local_app_data.join(name)) {
         candidates.push(client);
      }
   }
   for root in program_roots {
      if let Some(client) = client_in(root) {
         candidates.push(client);
      }
   }
   let client = candidates
      .into_iter()
      .max_by_key(|client| client_modified(client));

   Install { client, launchers }
}

// Where Roblox lives for this account: the newest official install (LocalAppData
// or Program Files) or a bootstrapper's own copy.
pub fn detect(local_app_data: &Path) -> Install {
   detect_in(local_app_data, &program_files_roots())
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
   clients_in(folder)
}

fn version_label(client: &Path) -> String {
   client
      .parent()
      .and_then(Path::file_name)
      .map(|name| name.to_string_lossy().trim_start_matches("version-").to_string())
      .unwrap_or_else(|| "Roblox".to_string())
}

// Anything under %LOCALAPPDATA% or the official Program Files install that is
// either a RobloxPlayerBeta.exe inside a Versions folder, or a `*strap*.exe`
// inside one of the bootstrapper folders we know by name. The check runs on
// where the file actually is, not on what a stored setting claims about it, so
// neither a hand-edited settings file nor a rename can make the launcher start
// something that is not Roblox.
fn allowed_roots(local_app_data: &Path) -> Vec<PathBuf> {
   let mut roots = vec![local_app_data.join("Roblox")];
   for name in BOOTSTRAPPERS {
      roots.push(local_app_data.join(name));
   }
   roots.extend(program_files_roots());
   roots
}

fn allowed_in(path: &Path, local_app_data: &Path, roots: &[PathBuf]) -> bool {
   let Ok(canonical) = fs::canonicalize(path) else {
      return false;
   };
   if !canonical.is_file() {
      return false;
   }
   let name = canonical
      .file_name()
      .map(|file| file.to_string_lossy().to_ascii_lowercase())
      .unwrap_or_default();

   // Roblox's own layout: <root>/Versions/<version>/RobloxPlayerBeta.exe
   if name == "robloxplayerbeta.exe" {
      return roots.iter().any(|root| {
         let Ok(root) = fs::canonicalize(root) else {
            return false;
         };
         let Ok(relative) = canonical.strip_prefix(&root) else {
            return false;
         };
         let parts: Vec<String> = relative
            .components()
            .map(|part| part.as_os_str().to_string_lossy().to_ascii_lowercase())
            .collect();
         parts.len() == 3
            && parts[0] == "versions"
            && parts[2] == "robloxplayerbeta.exe"
      });
   }

   // A bootstrapper's own executable, directly inside its own folder.
   if !name.ends_with(".exe") || !name.contains("strap") {
      return false;
   }
   let Ok(local) = fs::canonicalize(local_app_data) else {
      return false;
   };
   canonical.starts_with(&local)
      && canonical
         .parent()
         .and_then(Path::file_name)
         .map(|folder| {
            BOOTSTRAPPERS
               .iter()
               .any(|known| folder.to_string_lossy().eq_ignore_ascii_case(known))
         })
         .unwrap_or(false)
}

pub fn allowed(path: &Path, local_app_data: &Path) -> bool {
   allowed_in(path, local_app_data, &allowed_roots(local_app_data))
}

// Every version a person could mean, newest first, bootstrappers before clients.
pub fn targets(local_app_data: &Path) -> Vec<Target> {
   let program_roots = program_files_roots();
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

   let roots = allowed_roots(local_app_data);
   for client in client_versions(&local_app_data.join("Roblox")) {
      if !allowed_in(&client, local_app_data, &roots) {
         continue;
      }
      out.push(Target {
         id: client.to_string_lossy().to_string(),
         label: format!("Roblox {}", version_label(&client)),
         kind: "client".to_string(),
         detail: "Official install".to_string(),
      });
   }
   for root in program_roots {
      for client in client_versions(&root) {
         if !allowed_in(&client, local_app_data, &roots) {
            continue;
         }
         out.push(Target {
            id: client.to_string_lossy().to_string(),
            label: format!("Roblox {}", version_label(&client)),
            kind: "client".to_string(),
            detail: "Official install".to_string(),
         });
      }
   }

   out
}

// Runs the client, through a bootstrapper when one is installed: the bootstrapper
// is what applies the user's settings and picks the version it manages, so going
// around it would boot a different Roblox than the one they use.
//
// `wanted` is the id from Target, re-checked here: a path that is not a Roblox
// image under one of the allowed roots is ignored and the default is used.  A
// stored client target older than the newest detected build is also ignored so
// a leftover %LOCALAPPDATA% copy cannot keep launching the previous version.
pub fn launch(local_app_data: &Path, wanted: Option<&str>) -> Result<String, String> {
   let roots = allowed_roots(local_app_data);
   if let Some(id) = wanted {
      let path = PathBuf::from(id);
      if allowed_in(&path, local_app_data, &roots) {
         let name = path
            .file_name()
            .map(|name| name.to_string_lossy().to_string())
            .unwrap_or_default();
         let is_client = name.eq_ignore_ascii_case("RobloxPlayerBeta.exe");
         let newest = detect(local_app_data).client;
         let stale = is_client
            && newest.as_ref().is_some_and(|newest| {
               newest != &path
                  && client_modified(&path)
                     .zip(client_modified(newest))
                     .is_some_and(|(wanted_time, newest_time)| newest_time > wanted_time)
            });
         if !stale {
            return std::process::Command::new(&path)
               .current_dir(path.parent().unwrap_or(local_app_data))
               .spawn()
               .map(|_| name.trim_end_matches(".exe").to_string())
               .map_err(|error| format!("could not start {name}: {error}"));
         }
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
      .current_dir(client.parent().unwrap_or(local_app_data))
      .spawn()
      .map(|_| "Roblox".to_string())
      .map_err(|error| format!("could not start Roblox: {error}"))
}

// Opens a place link on the newest installed client directly instead of through
// the roblox:// protocol handler, whose HKCU command can still point at an older
// leftover copy after Roblox moves to Program Files.
pub fn launch_place(local_app_data: &Path, link: &str) -> Result<String, String> {
   let install = detect(local_app_data);
   let client = install.client.ok_or("Roblox is not installed where this account keeps it")?;
   std::process::Command::new(&client)
      .arg(link)
      .current_dir(client.parent().unwrap_or(local_app_data))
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
      let install = detect_in(&scratch("none"), &[]);

      assert!(install.client.is_none());
      assert!(install.launchers.iter().all(|launcher| !launcher.found));
   }

   #[test]
   fn the_official_client_is_found() {
      let folder = scratch("official");
      let version = folder.join("Roblox").join("Versions").join("version-abc");

      fs::create_dir_all(&version).unwrap();
      fs::write(version.join("RobloxPlayerBeta.exe"), b"x").unwrap();

      assert_eq!(detect_in(&folder, &[]).client, Some(version.join("RobloxPlayerBeta.exe")));
   }

   #[test]
   fn a_bootstrapper_copy_is_found_and_listed() {      let folder = scratch("fishstrap");
      let version = folder.join("Fishstrap").join("Versions").join("version-1");

      fs::create_dir_all(&version).unwrap();
      fs::write(version.join("RobloxPlayerBeta.exe"), b"x").unwrap();

      let install = detect_in(&folder, &[]);

      assert!(install.client.is_some());
      assert!(install.launchers.iter().any(|launcher| launcher.name == "Fishstrap" && launcher.found));
      assert!(install.launchers.iter().any(|launcher| launcher.name == "Voidstrap" && !launcher.found));
   }

   #[test]
   fn a_newer_program_files_install_wins_over_a_local_leftover() {
      let local = scratch("local-leftover");
      let program = scratch("program-files");
      let old = local.join("Roblox").join("Versions").join("version-old");
      let new = program.join("Versions").join("version-new");
      fs::create_dir_all(&old).unwrap();
      fs::create_dir_all(&new).unwrap();
      fs::write(old.join("RobloxPlayerBeta.exe"), b"old").unwrap();
      std::thread::sleep(std::time::Duration::from_millis(20));
      fs::write(new.join("RobloxPlayerBeta.exe"), b"new").unwrap();

      let install = detect_in(&local, std::slice::from_ref(&program));
      assert_eq!(install.client, Some(new.join("RobloxPlayerBeta.exe")));
      let roots = vec![local.join("Roblox"), program.clone()];
      assert!(allowed_in(&new.join("RobloxPlayerBeta.exe"), &local, &roots));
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
