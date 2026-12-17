use std::fs;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum Accent {
   Christmas,
   Blue,
   Violet,
   Teal,
   Rose,
   Amber,
}

#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum Animations {
   Full,
   Reduced,
}

#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum Quality {
   High,
   Balanced,
   Low,
}

// What the overlay presents at. Off is the game's own size; the other two grow
// the output and let the draw scale the captured frame.
#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum OutputScale {
   Off,
   P1080,
   P1440,
}

// The timeline a take is written on. Storage follows this directly: a 60 fps take
// is twice the colour video of a 30 fps one and a 120 fps take is four times it,
// which is why the row says so.
#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum CaptureFps {
   Thirty,
   Sixty,
   OneTwenty,
}

impl CaptureFps {
   pub fn value(self) -> u32 {
      match self {
         CaptureFps::Thirty => 30,
         CaptureFps::Sixty => 60,
         CaptureFps::OneTwenty => 120,
      }
   }
}

impl OutputScale {
   pub fn height(self) -> u32 {
      match self {
         OutputScale::Off => 0,
         OutputScale::P1080 => 1080,
         OutputScale::P1440 => 1440,
      }
   }
}

// Bumped whenever a stored default has to change for a kit already on disk.
// 2: the watcher no longer starts with the app by default. Booting the launcher
// must not put a controller in the tray before a session is asked for.
const SETTINGS_REVISION: u32 = 2;

#[derive(Serialize, Deserialize, Clone, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase", default)]
pub struct Settings {
   pub onboarded: bool,
   pub accent: Accent,
   pub animated_background: bool,
   // Falling snow over the launcher and, when the menu reads the session file,
   // over the in-game overlay too.
   pub snow: bool,
   pub animations: Animations,
   pub quality: Quality,
   pub output_scale: OutputScale,
   // 30, 60 or 120. Depth is recorded either way, at the same rate.
   pub capture_fps: CaptureFps,
   // Present an interpolated frame before each real one. Capped at 2x.
   pub frame_generation: bool,
   pub kit_dir: Option<String>,
   pub start_watcher_with_app: bool,
   // Which Roblox to boot when auto-boot is on: a Target id from the list the
   // launcher offers, or None for the default (bootstrapper, then newest client).
   // Re-validated at launch, because a stored path is data, not permission.
   pub roblox_target: Option<String>,
   // Whether stopping PrismShade ends the game with it. Off by default: closing a
   // panel is not a reason to close someone's game.
   pub close_roblox_with_app: bool,
   // Press Start and Roblox boots first - through the bootstrapper when one is
   // installed, so the version and settings the person actually uses come up.
   pub auto_launch_roblox: bool,
   pub settings_revision: u32,
}

impl Default for Settings {
   fn default() -> Self {
      Settings {
         onboarded: false,
         accent: Accent::Christmas,
         animated_background: true,
         snow: true,
         animations: Animations::Full,
         quality: Quality::High,
         output_scale: OutputScale::Off,
         capture_fps: CaptureFps::Thirty,
         frame_generation: false,
         kit_dir: None,
         start_watcher_with_app: false,
         auto_launch_roblox: false,
         close_roblox_with_app: false,
         roblox_target: None,
         settings_revision: SETTINGS_REVISION,
      }
   }
}

impl Settings {
   // A stored kit folder must be an absolute path that is still a folder.
   pub fn sanitized(mut self) -> Settings {
      let usable = self
         .kit_dir
         .as_deref()
         .map(Path::new)
         .is_some_and(|path| path.is_absolute() && path.is_dir());

      if !usable {
         self.kit_dir = None;
      }

      self
   }

   pub fn load(file: &Path) -> Settings {
      let text = fs::read_to_string(file).ok();
      // The struct fills missing fields from Default, which already carries the
      // new revision, so presence has to be checked on the raw document. A file
      // without the key predates the watcher start default and its stored
      // `false` means "never chose", not "opted out".
      let document = text
         .as_deref()
         .and_then(|document| serde_json::from_str::<serde_json::Value>(document).ok());
      let legacy = document
         .as_ref()
         .is_some_and(|document| document.get("settingsRevision").is_none());
      let mut settings = document
         .and_then(|document| serde_json::from_value::<Settings>(document).ok())
         .unwrap_or_default()
         .sanitized();

      if legacy || settings.settings_revision < SETTINGS_REVISION {
         // One-time migration: a file from before revision 2 had the watcher on by
         // default, and the stored true was never a choice. Set it off once; the
         // Settings row is the way back on.
         settings.start_watcher_with_app = false;
         settings.settings_revision = SETTINGS_REVISION;
      }

      settings
   }

   pub fn save(&self, file: &Path) -> Result<(), String> {
      let folder = file.parent().ok_or("the settings file has no folder")?;

      fs::create_dir_all(folder).map_err(|error| format!("could not create {}: {error}", folder.display()))?;

      let stamped = Settings { settings_revision: self.settings_revision.max(SETTINGS_REVISION), ..self.clone() };
      let text = serde_json::to_string_pretty(&stamped).map_err(|error| error.to_string())?;
      let temporary: PathBuf = file.with_extension("json.tmp");

      fs::write(&temporary, text).map_err(|error| format!("could not write the settings: {error}"))?;
      fs::rename(&temporary, file).map_err(|error| format!("could not replace the settings: {error}"))
   }
}

#[cfg(test)]
mod tests {
   use super::*;

   fn scratch(name: &str) -> PathBuf {
      let folder = std::env::temp_dir().join(format!("prismshade-launcher-test-{name}-{}", std::process::id()));

      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();

      folder
   }

   #[test]
   fn missing_file_gives_defaults() {
      let folder = scratch("missing");

      assert_eq!(Settings::load(&folder.join("Settings.json")), Settings::default());
   }

   #[test]
   fn partial_file_keeps_defaults_for_the_rest() {
      let folder = scratch("partial");
      let file = folder.join("Settings.json");

      fs::write(&file, r#"{"accent":"rose","onboarded":true}"#).unwrap();

      let loaded = Settings::load(&file);

      assert_eq!(loaded.accent, Accent::Rose);
      assert!(loaded.onboarded);
      assert!(loaded.animated_background);
   }

   #[test]
   fn damaged_file_gives_defaults() {
      let folder = scratch("damaged");
      let file = folder.join("Settings.json");

      fs::write(&file, "{not json").unwrap();

      assert_eq!(Settings::load(&file), Settings::default());
   }

   #[test]
   fn kit_folder_that_is_gone_or_relative_is_dropped() {
      let folder = scratch("kit");

      let gone = Settings { kit_dir: Some(folder.join("nope").to_string_lossy().to_string()), ..Settings::default() };
      let relative = Settings { kit_dir: Some("kit".to_string()), ..Settings::default() };
      let real = Settings { kit_dir: Some(folder.to_string_lossy().to_string()), ..Settings::default() };

      assert_eq!(gone.sanitized().kit_dir, None);
      assert_eq!(relative.sanitized().kit_dir, None);
      assert!(real.sanitized().kit_dir.is_some());
   }

   #[test]
   fn an_old_file_does_not_start_the_watcher() {
      let folder = scratch("old-watcher");
      let file = folder.join("Settings.json");

      fs::write(&file, r#"{"onboarded":true,"startWatcherWithApp":true}"#).unwrap();

      let loaded = Settings::load(&file);

      // Revision 2 turned the default off: a stored true from before it was never a
      // choice, so it is cleared once and the row is the way back on.
      assert!(!loaded.start_watcher_with_app);
      assert_eq!(loaded.settings_revision, SETTINGS_REVISION);
   }

   #[test]
   fn a_deliberate_opt_out_survives() {
      let folder = scratch("opt-out");
      let file = folder.join("Settings.json");
      let chosen = Settings { onboarded: true, start_watcher_with_app: false, ..Settings::default() };

      chosen.save(&file).unwrap();

      assert!(!Settings::load(&file).start_watcher_with_app);
   }

   #[test]
   fn save_then_load_round_trips() {
      let folder = scratch("round-trip");
      let file = folder.join("sub").join("Settings.json");
      let settings = Settings { accent: Accent::Teal, quality: Quality::Low, ..Settings::default() };

      settings.save(&file).unwrap();

      assert_eq!(Settings::load(&file), settings);
   }
}
