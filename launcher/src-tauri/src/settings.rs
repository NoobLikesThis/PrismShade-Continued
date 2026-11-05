use std::fs;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum Accent {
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

#[derive(Serialize, Deserialize, Clone, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase", default)]
pub struct Settings {
   pub onboarded: bool,
   pub accent: Accent,
   pub animated_background: bool,
   pub animations: Animations,
   pub quality: Quality,
   pub kit_dir: Option<String>,
   pub start_watcher_with_app: bool,
}

impl Default for Settings {
   fn default() -> Self {
      Settings {
         onboarded: false,
         accent: Accent::Blue,
         animated_background: true,
         animations: Animations::Full,
         quality: Quality::High,
         kit_dir: None,
         start_watcher_with_app: false,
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
      fs::read_to_string(file)
         .ok()
         .and_then(|text| serde_json::from_str::<Settings>(&text).ok())
         .unwrap_or_default()
         .sanitized()
   }

   pub fn save(&self, file: &Path) -> Result<(), String> {
      let folder = file.parent().ok_or("the settings file has no folder")?;

      fs::create_dir_all(folder).map_err(|error| format!("could not create {}: {error}", folder.display()))?;

      let text = serde_json::to_string_pretty(self).map_err(|error| error.to_string())?;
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
   fn save_then_load_round_trips() {
      let folder = scratch("round-trip");
      let file = folder.join("sub").join("Settings.json");
      let settings = Settings { accent: Accent::Teal, quality: Quality::Low, ..Settings::default() };

      settings.save(&file).unwrap();

      assert_eq!(Settings::load(&file), settings);
   }
}
