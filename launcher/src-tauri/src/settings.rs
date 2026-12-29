use std::collections::HashSet;
use std::fs;
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;

static ATOMIC_TEMP_COUNTER: AtomicU64 = AtomicU64::new(0);

/// Writes `contents` to a process-and-sequence-unique sibling temp file and
/// atomically replaces `file`, retrying brief Windows sharing violations and
/// removing the temp file on failure so concurrent writers never collide or
/// leave `.tmp` debris behind.
pub(crate) fn write_atomic(file: &Path, contents: &[u8]) -> std::io::Result<()> {
   if let Some(parent) = file.parent() {
      fs::create_dir_all(parent)?;
   }
   let seq = ATOMIC_TEMP_COUNTER.fetch_add(1, Ordering::Relaxed);
   let file_name = file.file_name().and_then(|name| name.to_str()).unwrap_or("file");
   let temporary = file.with_file_name(format!("{file_name}.tmp.{}.{seq}", std::process::id()));

   if let Err(error) = fs::write(&temporary, contents) {
      let _ = fs::remove_file(&temporary);
      return Err(error);
   }

   let mut last_error = None;
   for attempt in 0..5 {
      match fs::rename(&temporary, file) {
         Ok(()) => return Ok(()),
         Err(error) => {
            let retryable = error.kind() == std::io::ErrorKind::PermissionDenied
               || matches!(error.raw_os_error(), Some(5 | 32 | 33));
            last_error = Some(error);
            if !retryable || attempt == 4 {
               break;
            }
            std::thread::sleep(Duration::from_millis(5 * (attempt as u64 + 1)));
         }
      }
   }

   let _ = fs::remove_file(&temporary);
   Err(last_error.unwrap_or_else(|| std::io::Error::new(std::io::ErrorKind::Other, "atomic rename failed")))
}

use serde::{Deserialize, Serialize};

#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum Theme {
   Charcoal,
   Midnight,
   Black,
   Light,
}

impl Theme {
   pub fn tone_value(self) -> u8 {
      match self {
         Theme::Charcoal => 0,
         Theme::Midnight => 1,
         Theme::Black => 2,
         Theme::Light => 3,
      }
   }
}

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

#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum FrameGenBackend {
   Auto,
   Dlss,
   Fsr,
}

impl FrameGenBackend {
   pub fn env_value(self) -> &'static str {
      match self {
         FrameGenBackend::Auto => "auto",
         FrameGenBackend::Dlss => "dlss",
         FrameGenBackend::Fsr => "fsr",
      }
   }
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
#[serde(rename_all = "camelCase")]
pub struct RecentGame {
   pub place_id: u64,
   pub name: String,
}

#[derive(Serialize, Deserialize, Clone, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase", default)]
pub struct Settings {
   pub onboarded: bool,
   pub theme: Theme,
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
   // Present an interpolated frame before each real one.
   pub frame_generation: bool,
   // Which Frame Generation backend to use when frame_generation is enabled.
   pub frame_generation_backend: FrameGenBackend,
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
   // Most recent launches from the hub, newest first.
   pub recent_games: Vec<RecentGame>,
   pub settings_revision: u32,
}

impl Default for Settings {
   fn default() -> Self {
      Settings {
         onboarded: false,
         theme: Theme::Charcoal,
         accent: Accent::Christmas,
         animated_background: true,
         snow: false,
         animations: Animations::Full,
         quality: Quality::High,
         output_scale: OutputScale::Off,
         capture_fps: CaptureFps::Thirty,
         frame_generation: false,
         frame_generation_backend: FrameGenBackend::Auto,
         kit_dir: None,
         start_watcher_with_app: false,
         auto_launch_roblox: false,
         close_roblox_with_app: false,
         roblox_target: None,
         recent_games: Vec::new(),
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

      let mut seen = HashSet::new();
      self.recent_games = self
         .recent_games
         .into_iter()
         .filter(|game| game.place_id != 0 && seen.insert(game.place_id))
         .map(|game| {
            let name: String = game.name.trim().chars().take(80).collect();
            RecentGame {
               place_id: game.place_id,
               name: name.trim().to_string(),
            }
         })
         .take(8)
         .collect();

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

      write_atomic(file, text.as_bytes()).map_err(|error| format!("could not save the settings: {error}"))
   }
}

#[cfg(test)]
mod tests {
   use super::*;
   use std::path::PathBuf;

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

   #[test]
   fn defaults_are_coral_charcoal_without_snow_and_sanitized() {
      let defaults = Settings::default();

      assert_eq!(defaults.theme, Theme::Charcoal);
      assert_eq!(defaults.accent, Accent::Christmas);
      assert!(!defaults.snow);
      assert!(defaults.recent_games.is_empty());
      assert_eq!(defaults.settings_revision, SETTINGS_REVISION);
      assert_eq!(defaults.clone().sanitized(), defaults);
   }

   #[test]
   fn theme_round_trips_and_defaults_to_charcoal() {
      let folder = scratch("theme-round-trip");
      let file = folder.join("Settings.json");
      let chosen = Settings { theme: Theme::Midnight, accent: Accent::Rose, ..Settings::default() };

      chosen.save(&file).unwrap();
      let loaded = Settings::load(&file);
      assert_eq!(loaded.theme, Theme::Midnight);
      assert_eq!(loaded.accent, Accent::Rose);
      assert_eq!(Theme::Charcoal.tone_value(), 0);
      assert_eq!(Theme::Midnight.tone_value(), 1);
      assert_eq!(Theme::Black.tone_value(), 2);
      assert_eq!(Theme::Light.tone_value(), 3);
   }

   #[test]
   fn old_files_without_recent_games_load_an_empty_list() {
      let folder = scratch("recent-legacy");
      let file = folder.join("Settings.json");

      fs::write(&file, r#"{"onboarded":true,"settingsRevision":2}"#).unwrap();

      assert!(Settings::load(&file).recent_games.is_empty());
   }

   #[test]
   fn recent_games_round_trip() {
      let folder = scratch("recent-round-trip");
      let file = folder.join("Settings.json");
      let settings = Settings {
         recent_games: vec![
            RecentGame { place_id: 4924922222, name: "Brookhaven RP".to_string() },
            RecentGame { place_id: 142823291, name: "Murder Mystery 2".to_string() },
         ],
         ..Settings::default()
      };

      settings.save(&file).unwrap();
      let loaded = Settings::load(&file);

      assert_eq!(loaded.recent_games, settings.recent_games);
      let text = fs::read_to_string(&file).unwrap();
      assert!(text.contains("\"recentGames\""));
      assert!(text.contains("\"placeId\""));
   }

   #[test]
   fn recent_games_are_trimmed_deduped_and_capped() {
      let long = "  ".to_string() + &"a".repeat(120);
      let mut recent = vec![
         RecentGame { place_id: 0, name: "Dropped".to_string() },
         RecentGame { place_id: 1, name: "  First  ".to_string() },
         RecentGame { place_id: 2, name: long },
         RecentGame { place_id: 1, name: "Duplicate".to_string() },
      ];
      for place_id in 3..=12 {
         recent.push(RecentGame { place_id, name: format!(" Game {place_id} ") });
      }
      let cleaned = Settings { recent_games: recent, ..Settings::default() }.sanitized();

      assert_eq!(cleaned.recent_games.len(), 8);
      assert_eq!(cleaned.recent_games[0], RecentGame { place_id: 1, name: "First".to_string() });
      assert_eq!(cleaned.recent_games[1], RecentGame { place_id: 2, name: "a".repeat(80) });
      assert_eq!(cleaned.recent_games[2], RecentGame { place_id: 3, name: "Game 3".to_string() });
      assert_eq!(cleaned.recent_games[7], RecentGame { place_id: 8, name: "Game 8".to_string() });
      assert!(cleaned.recent_games.iter().all(|game| game.place_id != 0));
      assert_eq!(
         cleaned.recent_games.iter().map(|game| game.place_id).collect::<HashSet<_>>().len(),
         8
      );
   }

   #[test]
   fn concurrent_saves_never_collide_or_corrupt_or_leak_tmp() {
      let folder = scratch("concurrent-saves");
      let file = folder.join("Settings.json");
      let mut handles = Vec::new();
      for worker in 0..8u64 {
         let target = file.clone();
         handles.push(std::thread::spawn(move || {
            for iter in 0..15u64 {
               let settings = Settings {
                  onboarded: true,
                  recent_games: vec![RecentGame {
                     place_id: worker * 100 + iter + 1,
                     name: format!("Game {worker}-{iter}"),
                  }],
                  ..Settings::default()
               };
               settings.save(&target).unwrap();
            }
         }));
      }
      for handle in handles {
         handle.join().unwrap();
      }
      let loaded = Settings::load(&file);
      assert!(loaded.onboarded);
      assert_eq!(loaded.recent_games.len(), 1);
      let leftovers: Vec<_> = fs::read_dir(&folder)
         .unwrap()
         .filter_map(Result::ok)
         .filter(|entry| entry.file_name().to_string_lossy().contains(".tmp"))
         .collect();
      assert!(leftovers.is_empty(), "leftover temp files: {leftovers:?}");
   }
}
