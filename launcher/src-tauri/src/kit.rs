use std::fs;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::time::SystemTime;

use serde::Serialize;

#[derive(Serialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum AddonState {
   // PrismShade has not run the kit's overlay yet, so there is no log to read.
   Unknown,
   Loaded,
   // The regular PrismShade build is installed; add-ons are skipped.
   LimitedBuild,
   NotLoaded,
}

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct KitStatus {
   pub dir: Option<PathBuf>,
   pub overlay_name: Option<String>,
   pub nvidia: bool,
   pub injector: bool,
   pub overlay: bool,
   pub addon_file: bool,
   pub engine: bool,
   pub addon: AddonState,
   pub logs_dir: Option<PathBuf>,
}

const OVERLAY: &str = "overlay.exe";
const NVIDIA_OVERLAY: &str = "eurotrucks2.exe";

pub fn overlay_name(dir: &Path) -> Option<&'static str> {
   if dir.join(OVERLAY).is_file() {
      Some(OVERLAY)
   } else if dir.join(NVIDIA_OVERLAY).is_file() {
      Some(NVIDIA_OVERLAY)
   } else {
      None
   }
}

// What PrismShade's own log says about the kit's add-on, from the text of PrismShade.log.
pub fn addon_state(log: &str) -> AddonState {
   let mut state = AddonState::NotLoaded;

   for line in log.lines() {
      let names_addon = line.contains("PrismShade.addon");

      if line.contains("PrismShade menu registered") {
         state = AddonState::Loaded;
      } else if names_addon && line.contains("limited add-on functionality") {
         state = AddonState::LimitedBuild;
      } else if names_addon && (line.contains("Loading add-on") || line.contains("Failed to load add-on")) {
         // PrismShade logs this before LoadLibraryEx and AddonInit. The menu's
         // own completion marker is the evidence that initialization worked.
         state = AddonState::NotLoaded;
      }
   }

   state
}

struct LogCache {
   path: PathBuf,
   len: u64,
   modified: SystemTime,
   addon: AddonState,
}

// The inspect timer runs every four seconds; PrismShade.log's add-on lines are written
// at start-up, so an unchanged (size, mtime) reuses the last answer instead of
// re-reading the tail.
fn addon_for_log(cache: &mut Option<LogCache>, log: &Path) -> AddonState {
   let Ok(meta) = fs::metadata(log) else { return AddonState::Unknown };
   if !meta.is_file() {
      return AddonState::Unknown;
   }
   let len = meta.len();
   let modified = meta.modified().unwrap_or(SystemTime::UNIX_EPOCH);
   if let Some(entry) = cache.as_ref() {
      if entry.path == log && entry.len == len && entry.modified == modified {
         return entry.addon;
      }
   }
   let addon = addon_state(&crate::logs::tail_text(log));
   *cache = Some(LogCache { path: log.to_path_buf(), len, modified, addon });
   addon
}

static LOG_CACHE: Mutex<Option<LogCache>> = Mutex::new(None);

pub fn inspect(dir: Option<&Path>) -> KitStatus {
   let Some(dir) = dir.filter(|dir| dir.is_dir()) else {
      return KitStatus {
         dir: None,
         overlay_name: None,
         nvidia: false,
         injector: false,
         overlay: false,
         addon_file: false,
         engine: false,
         addon: AddonState::Unknown,
         logs_dir: None,
      };
   };

   let overlay = overlay_name(dir);
   let engine = dir.join("dxgi.dll").is_file() || dir.join("d3d11.dll").is_file();
   // The tail, not the file: PrismShade.log grows for the life of an install and this
   // runs on a four-second timer. The lines this reads are written at start-up.
   let log = dir.join("PrismShade.log");
   let addon = {
      let mut cache = LOG_CACHE.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
      addon_for_log(&mut cache, &log)
   };
   let logs = dir.join("logs");

   KitStatus {
      dir: Some(dir.to_path_buf()),
      overlay_name: overlay.map(str::to_string),
      nvidia: overlay == Some(NVIDIA_OVERLAY),
      injector: dir.join("injector.exe").is_file(),
      overlay: overlay.is_some(),
      addon_file: dir.join("PrismShade.addon").is_file(),
      engine,
      addon,
      logs_dir: logs.is_dir().then_some(logs),
   }
}

// The kit is a folder holding injector.exe; look beside the launcher, then in its parent.
pub fn find_beside(launcher: &Path) -> Option<PathBuf> {
   let start = launcher.parent()?;

   [start.to_path_buf(), start.join("kit"), start.parent()?.to_path_buf()]
      .into_iter()
      .find(|candidate| candidate.join("injector.exe").is_file())
}

#[cfg(test)]
mod tests {
   use super::*;

   fn scratch(name: &str) -> PathBuf {
      let folder = std::env::temp_dir().join(format!("prismshade-kit-test-{name}-{}", std::process::id()));

      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();

      folder
   }

   #[test]
   fn no_folder_is_an_empty_status() {
      let status = inspect(None);

      assert!(status.dir.is_none());
      assert!(!status.injector);
      assert_eq!(status.addon, AddonState::Unknown);
   }

   #[test]
   fn a_full_kit_is_recognised() {
      let folder = scratch("full");

      for name in ["injector.exe", "overlay.exe", "PrismShade.addon", "dxgi.dll"] {
         fs::write(folder.join(name), b"x").unwrap();
      }

      let status = inspect(Some(&folder));

      assert!(status.injector && status.overlay && status.addon_file && status.engine);
      assert_eq!(status.overlay_name.as_deref(), Some("overlay.exe"));
      assert!(!status.nvidia);
   }

   #[test]
   fn the_nvidia_kit_uses_its_own_overlay_name() {
      let folder = scratch("nvidia");

      for name in ["injector.exe", "eurotrucks2.exe"] {
         fs::write(folder.join(name), b"x").unwrap();
      }

      let status = inspect(Some(&folder));

      assert!(status.nvidia);
      assert_eq!(status.overlay_name.as_deref(), Some("eurotrucks2.exe"));
      assert!(!status.engine);
   }

   #[test]
   fn engine_log_lines_decide_the_addon_state() {
      assert_eq!(addon_state(""), AddonState::NotLoaded);
      assert_eq!(
         addon_state("Loading add-on from 'C:\\kit\\PrismShade.addon' ...\nPrismShade menu registered"),
         AddonState::Loaded
      );
      assert_eq!(
         addon_state("Skipped loading add-on 'C:\\kit\\PrismShade.addon' because of limited add-on functionality"),
         AddonState::LimitedBuild
      );
      assert_eq!(addon_state("Loading add-on from 'C:\\other\\Thing.addon'"), AddonState::NotLoaded);
      assert_eq!(addon_state("Loading add-on from 'C:\\kit\\PrismShade.addon' ..."), AddonState::NotLoaded);
      assert_eq!(
         addon_state("Loading add-on from 'C:\\kit\\PrismShade.addon' ...\nFailed to load add-on from 'C:\\kit\\PrismShade.addon' with error code 126!"),
         AddonState::NotLoaded
      );
      assert_eq!(
         addon_state("PrismShade menu registered\nLoading add-on from 'C:\\kit\\PrismShade.addon' ..."),
         AddonState::NotLoaded
      );
   }

   #[test]
   fn the_kit_is_found_beside_the_launcher() {
      let folder = scratch("beside");

      fs::create_dir_all(folder.join("app")).unwrap();
      fs::write(folder.join("injector.exe"), b"x").unwrap();

      assert_eq!(find_beside(&folder.join("app").join("launcher.exe")), Some(folder.clone()));
      assert_eq!(find_beside(&scratch("empty").join("app").join("launcher.exe")), None);
   }

   #[test]
   fn an_unchanged_engine_log_uses_the_cached_addon_state() {
      let folder = scratch("log-cache");
      let log = folder.join("PrismShade.log");
      fs::write(&log, "PrismShade menu registered\n").unwrap();

      let mut cache = None;
      assert_eq!(addon_for_log(&mut cache, &log), AddonState::Loaded);

      // Same path, size and mtime: the cached state is returned without a read.
      let meta = fs::metadata(&log).unwrap();
      cache = Some(LogCache {
         path: log.clone(),
         len: meta.len(),
         modified: meta.modified().unwrap(),
         addon: AddonState::LimitedBuild,
      });
      assert_eq!(addon_for_log(&mut cache, &log), AddonState::LimitedBuild);

      // A changed log is re-read and replaces the cache.
      fs::write(&log, "Loading add-on from 'C:\\kit\\PrismShade.addon' ...\n").unwrap();
      assert_eq!(addon_for_log(&mut cache, &log), AddonState::NotLoaded);
      assert_eq!(addon_for_log(&mut cache, &folder.join("missing.log")), AddonState::Unknown);
      let _ = fs::remove_dir_all(&folder);
   }
}
