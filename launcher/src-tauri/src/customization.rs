// Custom Roblox textures and fonts: cursors, emote wheels and UI fonts.
// Files are stored under %LOCALAPPDATA%\PrismShade\customization and copied over
// the installed Roblox version's content files, with an original backup beside
// the store so "Restore default" puts every touched file back.

use std::fs;
use std::path::{Component, Path, PathBuf};

use serde::{Deserialize, Serialize};

const MAX_IMAGE_BYTES: u64 = 8 * 1024 * 1024;
const MAX_FONT_BYTES: u64 = 16 * 1024 * 1024;
const MAX_PREVIEW_BYTES: u64 = 2 * 1024 * 1024;
const INSTALLS: [&str; 5] = ["Roblox", "Bloxstrap", "Fishstrap", "Froststrap", "Voidstrap"];
const PNG_MAGIC: [u8; 8] = [0x89, b'P', b'N', b'G', 0x0d, 0x0a, 0x1a, 0x0a];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
   Cursor,
   Emote,
   Font,
}

impl Kind {
   pub fn parse(value: &str) -> Option<Self> {
      match value {
         "cursor" => Some(Kind::Cursor),
         "emote" => Some(Kind::Emote),
         "font" => Some(Kind::Font),
         _ => None,
      }
   }

   pub fn name(self) -> &'static str {
      match self {
         Kind::Cursor => "cursor",
         Kind::Emote => "emote",
         Kind::Font => "font",
      }
   }

   fn label(self) -> &'static str {
      match self {
         Kind::Cursor => "custom cursor",
         Kind::Emote => "custom emote wheel",
         Kind::Font => "custom font",
      }
   }

   fn max_bytes(self) -> u64 {
      match self {
         Kind::Font => MAX_FONT_BYTES,
         _ => MAX_IMAGE_BYTES,
      }
   }
}

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct AssetStatus {
   pub file_name: Option<String>,
   pub preview: Option<String>,
   pub active: bool,
   pub applied: bool,
   pub applied_files: usize,
   pub target_files: usize,
   pub versions: usize,
}

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct CustomizationStatus {
   pub cursor: AssetStatus,
   pub emote: AssetStatus,
   pub font: AssetStatus,
   pub versions: usize,
}

#[derive(Serialize, Deserialize, Clone, Debug, Default)]
struct Meta {
   #[serde(default)]
   cursor: Option<String>,
   #[serde(default)]
   emote: Option<String>,
   #[serde(default)]
   font: Option<String>,
}

impl Meta {
   fn slot(&mut self, kind: Kind) -> &mut Option<String> {
      match kind {
         Kind::Cursor => &mut self.cursor,
         Kind::Emote => &mut self.emote,
         Kind::Font => &mut self.font,
      }
   }
}

fn store_root(local: &Path) -> PathBuf {
   local.join("PrismShade").join("customization")
}

fn backup_root(store: &Path) -> PathBuf {
   store.join("backups")
}

fn meta_path(store: &Path) -> PathBuf {
   store.join("meta.json")
}

fn read_meta(store: &Path) -> Meta {
   fs::read(meta_path(store))
      .ok()
      .and_then(|bytes| serde_json::from_slice::<Meta>(&bytes).ok())
      .unwrap_or_default()
}

fn write_meta(store: &Path, meta: &Meta) -> Result<(), String> {
   let text = serde_json::to_string_pretty(meta).map_err(|error| error.to_string())?;
   crate::settings::write_atomic(&meta_path(store), text.as_bytes())
      .map_err(|error| format!("Could not save the customization list: {error}"))
}

fn stored_file(store: &Path, kind: Kind) -> Option<PathBuf> {
   let extensions: &[&str] = match kind {
      Kind::Font => &["ttf", "otf"],
      _ => &["png"],
   };
   extensions
      .iter()
      .map(|extension| store.join(format!("{}.{extension}", kind.name())))
      .find(|path| path.is_file())
}

fn remove_stored(store: &Path, kind: Kind) -> Result<(), String> {
   for extension in ["png", "ttf", "otf"] {
      let path = store.join(format!("{}.{extension}", kind.name()));
      if path.is_file() {
         fs::remove_file(&path).map_err(|error| format!("Could not remove {}: {error}", path.display()))?;
      }
   }
   Ok(())
}

// Anything under %LOCALAPPDATA% that has a Roblox Content folder in one of the
// known installs (official or bootstrapper-managed).
pub fn content_dirs(local: &Path) -> Vec<PathBuf> {
   let mut found = Vec::new();
   for install in INSTALLS {
      let versions = local.join(install).join("Versions");
      let Ok(entries) = fs::read_dir(&versions) else { continue };
      for entry in entries.flatten() {
         let Ok(file_type) = entry.file_type() else { continue };
         if !file_type.is_dir() {
            continue;
         }
         let content = entry.path().join("content");
         if content.join("textures").is_dir() || content.join("fonts").is_dir() {
            found.push(content);
         }
      }
   }
   found.sort();
   found.dedup();
   found
}

fn is_fallback_font(name: &str) -> bool {
   let lower = name.to_ascii_lowercase();
   lower.starts_with("noto") || lower.starts_with("robloxemoji") || lower.starts_with("twemoji") || lower == "gamecontrollerdb.txt"
}

fn kind_of_content_rel(rel: &str) -> Option<Kind> {
   let lower = rel.replace('\\', "/").to_ascii_lowercase();
   let name = lower.rsplit('/').next().unwrap_or("");

   if lower.ends_with(".png") {
      if lower.starts_with("textures/cursors/") || lower.starts_with("textures/ui/virtualcursor/") {
         return Some(Kind::Cursor);
      }
      if let Some(rest) = lower.strip_prefix("textures/") {
         if !rest.contains('/') && rest.contains("cursor") {
            return Some(Kind::Cursor);
         }
      }
      if lower.starts_with("textures/ui/emotes/") {
         if name.starts_with("wheel") {
            return Some(Kind::Emote);
         }
         // The in-game radial wheel uses the per-size circle textures, not
         // Editor/Wheel.png. Highlight strips (SelectedGradient/SelectedLine)
         // stay stock: they are non-square overlays, not the wheel background.
         let in_wheel_size = ["textures/ui/emotes/large/", "textures/ui/emotes/small/", "textures/ui/emotes/tenfoot/"]
            .iter()
            .any(|prefix| lower.starts_with(prefix));
         let wheel_background = ["circlebackground", "segmentedcircle"]
            .iter()
            .any(|stem| name.starts_with(&format!("{stem}.")) || name.starts_with(&format!("{stem}@")));
         if in_wheel_size && wheel_background {
            return Some(Kind::Emote);
         }
      }
   }

   if lower.starts_with("fonts/") && (lower.ends_with(".ttf") || lower.ends_with(".otf")) && !is_fallback_font(name) {
      return Some(Kind::Font);
   }

   None
}

fn walk_files(directory: &Path, depth: usize, out: &mut Vec<PathBuf>) {
   if depth > 24 {
      return;
   }
   let Ok(entries) = fs::read_dir(directory) else { return };
   for entry in entries.flatten() {
      let Ok(file_type) = entry.file_type() else { continue };
      if file_type.is_symlink() {
         continue;
      }
      if file_type.is_dir() {
         walk_files(&entry.path(), depth + 1, out);
      } else if file_type.is_file() {
         out.push(entry.path());
      }
   }
}

fn collect_targets(kind: Kind, content: &Path) -> Vec<PathBuf> {
   let mut candidates = Vec::new();
   match kind {
      Kind::Cursor => {
         walk_files(&content.join("textures").join("Cursors"), 0, &mut candidates);
         walk_files(&content.join("textures").join("ui").join("VirtualCursor"), 0, &mut candidates);
         if let Ok(entries) = fs::read_dir(content.join("textures")) {
            for entry in entries.flatten() {
               let path = entry.path();
               if path.is_file() {
                  candidates.push(path);
               }
            }
         }
      }
      Kind::Emote => walk_files(&content.join("textures").join("ui").join("Emotes"), 0, &mut candidates),
      Kind::Font => {
         if let Ok(entries) = fs::read_dir(content.join("fonts")) {
            for entry in entries.flatten() {
               let path = entry.path();
               if path.is_file() {
                  candidates.push(path);
               }
            }
         }
      }
   }

   let mut targets: Vec<PathBuf> = candidates
      .into_iter()
      .filter(|path| {
         path.strip_prefix(content)
            .ok()
            .map(|rel| rel.to_string_lossy())
            .is_some_and(|rel| kind_of_content_rel(&rel) == Some(kind))
      })
      .collect();
   targets.sort();
   targets.dedup();
   targets
}

fn validate_asset(kind: Kind, source: &Path) -> Result<(Vec<u8>, &'static str), String> {
   let metadata = fs::metadata(source).map_err(|error| format!("Could not read {}: {error}", source.display()))?;
   if !metadata.is_file() {
      return Err("Choose a file, not a folder.".to_string());
   }
   if metadata.len() == 0 {
      return Err("That file is empty.".to_string());
   }
   if metadata.len() > kind.max_bytes() {
      let limit = kind.max_bytes() / (1024 * 1024);
      return Err(format!("That file is larger than the {limit} MB limit for a {}", kind.label()));
   }

   let extension = source
      .extension()
      .map(|value| value.to_string_lossy().to_ascii_lowercase())
      .unwrap_or_default();
   let bytes = fs::read(source).map_err(|error| format!("Could not read {}: {error}", source.display()))?;

   match kind {
      Kind::Cursor | Kind::Emote => {
         if extension != "png" {
            return Err("Choose a PNG image. Roblox loads cursor and emote textures from PNG files.".to_string());
         }
         if !bytes.starts_with(&PNG_MAGIC) {
            return Err("That file is not a valid PNG image.".to_string());
         }
         Ok((bytes, "png"))
      }
      Kind::Font => {
         if extension != "ttf" && extension != "otf" {
            return Err("Choose a .ttf or .otf font file.".to_string());
         }
         let ts = bytes.len() >= 4 && &bytes[0..4] == b"true";
         let otto = bytes.len() >= 4 && &bytes[0..4] == b"OTTO";
         let ttf = bytes.len() >= 4 && bytes[0..4] == [0x00, 0x01, 0x00, 0x00];
         if !ttf && !otto && !ts {
            return Err("That file is not a valid TrueType or OpenType font.".to_string());
         }
         Ok((bytes, if otto || extension == "otf" { "otf" } else { "ttf" }))
      }
   }
}

fn backup_for(local: &Path, store: &Path, target: &Path) -> Option<PathBuf> {
   let rel = target.strip_prefix(local).ok()?;
   if rel.components().any(|component| !matches!(component, Component::Normal(_))) {
      return None;
   }
   Some(backup_root(store).join(rel))
}

fn write_target(local: &Path, store: &Path, target: &Path, bytes: &[u8]) -> Result<(), String> {
   if fs::metadata(target).is_ok_and(|metadata| metadata.len() == bytes.len() as u64)
      && fs::read(target).is_ok_and(|existing| existing == bytes)
   {
      return Ok(());
   }

   let backup = backup_for(local, store, target).ok_or_else(|| format!("{} is outside this account's Roblox folder.", target.display()))?;
   if !backup.is_file() {
      if let Some(parent) = backup.parent() {
         fs::create_dir_all(parent).map_err(|error| format!("Could not prepare the backup folder: {error}"))?;
      }
      fs::copy(target, &backup).map_err(|error| format!("Could not back up {}: {error}", target.display()))?;
   }

   fs::write(target, bytes).map_err(|error| format!("Could not replace {} (close Roblox and try again): {error}", target.display()))
}

fn apply_kind(local: &Path, kind: Kind) -> Result<(), String> {
   let store = store_root(local);
   let Some(stored) = stored_file(&store, kind) else {
      return Ok(());
   };
   let bytes = fs::read(&stored).map_err(|error| format!("Could not read the saved {}: {error}", kind.label()))?;

   let mut failures = Vec::new();
   for content in content_dirs(local) {
      for target in collect_targets(kind, &content) {
         if let Err(error) = write_target(local, &store, &target, &bytes) {
            failures.push(error);
         }
      }
   }

   if failures.is_empty() {
      Ok(())
   } else {
      Err(failures[0].clone())
   }
}

fn backup_kind(rel: &Path) -> Option<Kind> {
   let text = rel.to_string_lossy().replace('\\', "/");
   let lower = text.to_ascii_lowercase();
   let marker = "/content/";
   let start = lower.find(marker)? + marker.len();
   kind_of_content_rel(&text[start..])
}

fn prune_empty_dirs(directory: &Path) {
   let Ok(entries) = fs::read_dir(directory) else { return };
   let mut any = false;
   for entry in entries.flatten() {
      let path = entry.path();
      if path.is_dir() {
         prune_empty_dirs(&path);
         if fs::remove_dir(&path).is_ok() {
            continue;
         }
         any = true;
      } else {
         any = true;
      }
   }
   if !any {
      let _ = fs::remove_dir(directory);
   }
}

fn restore_kind(local: &Path, kind: Kind) -> Result<(), String> {
   let backups = backup_root(&store_root(local));
   let mut files = Vec::new();
   walk_files(&backups, 0, &mut files);

   for backup in files {
      let Ok(rel) = backup.strip_prefix(&backups) else { continue };
      if backup_kind(rel) != Some(kind) {
         continue;
      }
      let target = local.join(rel);
      if let Some(parent) = target.parent() {
         fs::create_dir_all(parent).map_err(|error| format!("Could not prepare {}: {error}", parent.display()))?;
      }
      fs::copy(&backup, &target).map_err(|error| format!("Could not restore {}: {error}", target.display()))?;
      fs::remove_file(&backup).ok();
   }

   prune_empty_dirs(&backups);
   Ok(())
}

fn status_for(store: &Path, kind: Kind, contents: &[PathBuf], meta: &Meta) -> AssetStatus {
   let stored = stored_file(store, kind);
   let bytes = stored.as_ref().and_then(|path| fs::read(path).ok());
   let file_name = stored.as_ref().map(|path| {
      meta_slot(meta, kind)
         .clone()
         .unwrap_or_else(|| path.file_name().map(|name| name.to_string_lossy().into_owned()).unwrap_or_default())
   });

   let mut target_files = 0;
   let mut applied_files = 0;
   for content in contents {
      for target in collect_targets(kind, content) {
         target_files += 1;
         if let Some(bytes) = &bytes {
            let same_length = fs::metadata(&target).is_ok_and(|metadata| metadata.len() == bytes.len() as u64);
            if same_length && fs::read(&target).ok().as_deref() == Some(bytes.as_slice()) {
               applied_files += 1;
            }
         }
      }
   }

   let preview = stored.as_ref().and_then(|path| preview_data_url(path, kind));
   let active = bytes.is_some();

   AssetStatus {
      file_name,
      preview,
      active,
      applied: active && target_files > 0 && applied_files == target_files,
      applied_files,
      target_files,
      versions: contents.len(),
   }
}

fn meta_slot(meta: &Meta, kind: Kind) -> &Option<String> {
   match kind {
      Kind::Cursor => &meta.cursor,
      Kind::Emote => &meta.emote,
      Kind::Font => &meta.font,
   }
}

fn preview_data_url(path: &Path, kind: Kind) -> Option<String> {
   if fs::metadata(path).ok()?.len() > MAX_PREVIEW_BYTES {
      return None;
   }
   let bytes = fs::read(path).ok()?;
   let mime = match kind {
      Kind::Cursor | Kind::Emote => "image/png",
      Kind::Font => match path.extension().map(|value| value.to_string_lossy().to_ascii_lowercase()).as_deref() {
         Some("otf") => "font/otf",
         _ => "font/ttf",
      },
   };
   Some(format!("data:{mime};base64,{}", crate::games::base64_encode(&bytes)))
}

pub fn status(local: &Path) -> CustomizationStatus {
   let store = store_root(local);
   let contents = content_dirs(local);
   let meta = read_meta(&store);
   CustomizationStatus {
      cursor: status_for(&store, Kind::Cursor, &contents, &meta),
      emote: status_for(&store, Kind::Emote, &contents, &meta),
      font: status_for(&store, Kind::Font, &contents, &meta),
      versions: contents.len(),
   }
}

pub fn set_asset(local: &Path, kind: Kind, source: &Path) -> Result<(), String> {
   let (bytes, extension) = validate_asset(kind, source)?;
   let store = store_root(local);
   fs::create_dir_all(&store).map_err(|error| format!("Could not create the customization folder: {error}"))?;

   let destination = store.join(format!("{}.{extension}", kind.name()));
   fs::write(&destination, bytes).map_err(|error| format!("Could not save the {}: {error}", kind.label()))?;
   // Remove the other saved extension only after the new file is in place, so a
   // failed write leaves the previously working asset untouched.
   for stale in ["png", "ttf", "otf"] {
      if stale == extension {
         continue;
      }
      let path = store.join(format!("{}.{stale}", kind.name()));
      if path.is_file() {
         fs::remove_file(&path).map_err(|error| format!("Could not remove {}: {error}", path.display()))?;
      }
   }

   let mut meta = read_meta(&store);
   *meta.slot(kind) = source
      .file_name()
      .map(|name| name.to_string_lossy().chars().take(120).collect::<String>());
   write_meta(&store, &meta)?;

   apply_kind(local, kind)
}

pub fn clear_asset(local: &Path, kind: Kind) -> Result<(), String> {
   let store = store_root(local);
   restore_kind(local, kind)?;
   remove_stored(&store, kind)?;
   let mut meta = read_meta(&store);
   *meta.slot(kind) = None;
   if store.is_dir() {
      write_meta(&store, &meta)?;
   }
   Ok(())
}

// Re-applies stored custom files to every installed Roblox version. Called on
// launcher start and before a session so a Roblox update gets the custom look
// back without the person having to pick the files again.
pub fn apply_all(local: &Path) -> CustomizationStatus {
   for kind in [Kind::Cursor, Kind::Emote, Kind::Font] {
      if stored_file(&store_root(local), kind).is_some() {
         if let Err(error) = apply_kind(local, kind) {
            eprintln!("customization: {}: {error}", kind.name());
         }
      }
   }
   status(local)
}

#[cfg(test)]
mod tests {
   use super::*;

   fn scratch(name: &str) -> PathBuf {
      let folder = std::env::temp_dir().join(format!("prismshade-custom-{name}-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();
      folder
   }

   fn write(path: &Path, bytes: &[u8]) {
      fs::create_dir_all(path.parent().unwrap()).unwrap();
      fs::write(path, bytes).unwrap();
   }

   fn png(tag: u8) -> Vec<u8> {
      let mut bytes = PNG_MAGIC.to_vec();
      bytes.extend_from_slice(&[tag, tag, tag, tag]);
      bytes
   }

   fn font(tag: u8) -> Vec<u8> {
      let mut bytes = vec![0x00, 0x01, 0x00, 0x00];
      bytes.extend_from_slice(&[tag, tag, tag, tag]);
      bytes
   }

   fn fixture(local: &Path) -> PathBuf {
      let content = local.join("Roblox/Versions/version-test/content");
      write(&content.join("textures/Cursors/KeyboardMouse/ArrowCursor.png"), b"orig-arrow");
      write(&content.join("textures/Cursors/Gamepad/Pointer.png"), b"orig-pointer");
      write(&content.join("textures/ui/VirtualCursor/cursorDefault.png"), b"orig-virtual");
      write(&content.join("textures/ArrowCursor.png"), b"orig-top");
      write(&content.join("textures/ui/Emotes/Editor/Large/Wheel.png"), b"orig-wheel");
      write(&content.join("textures/ui/Emotes/Editor/Small/Wheel@2x.png"), b"orig-wheel2");
      write(&content.join("textures/ui/Emotes/EmotesIcon.png"), b"orig-emote-icon");
      write(&content.join("textures/ui/Emotes/Large/CircleBackground.png"), b"orig-circle");
      write(&content.join("textures/ui/Emotes/Large/SelectedLine.png"), b"orig-line");
      write(&content.join("textures/ui/Emotes/Small/SegmentedCircle@2x.png"), b"orig-segmented2");
      write(&content.join("textures/ui/Emotes/TenFoot/SelectedGradient@3x.png"), b"orig-gradient3");
      write(&content.join("fonts/BuilderSans-Regular.otf"), b"orig-builder");
      write(&content.join("fonts/Roboto-Regular.ttf"), b"orig-roboto");
      write(&content.join("fonts/RobotoMono-Regular.ttf"), b"orig-mono");
      write(&content.join("fonts/Roboto-Italic.ttf"), b"orig-italic");
      write(&content.join("fonts/NotoSansThaiUI-Regular.ttf"), b"orig-noto");
      write(&content.join("fonts/RobloxEmoji.ttf"), b"orig-emoji");
      write(&content.join("fonts/TwemojiMozilla.ttf"), b"orig-twemoji");
      write(&content.join("fonts/gamecontrollerdb.txt"), b"orig-pad");
      content
   }

   #[test]
   fn cursor_replaces_cursor_textures_and_restores_them() {
      let local = scratch("cursor");
      let content = fixture(&local);
      let source = local.join("my-cursor.png");
      fs::write(&source, png(7)).unwrap();

      set_asset(&local, Kind::Cursor, &source).unwrap();
      let after_set = super::status(&local);
      assert!(after_set.cursor.active);
      assert!(after_set.cursor.applied);
      assert_eq!(after_set.cursor.file_name.as_deref(), Some("my-cursor.png"));
      assert_eq!(after_set.cursor.target_files, 4);
      assert_eq!(after_set.cursor.applied_files, 4);
      assert_eq!(after_set.cursor.versions, 1);
      assert!(after_set.cursor.preview.as_deref().unwrap().starts_with("data:image/png;base64,"));

      for rel in [
         "textures/Cursors/KeyboardMouse/ArrowCursor.png",
         "textures/Cursors/Gamepad/Pointer.png",
         "textures/ui/VirtualCursor/cursorDefault.png",
         "textures/ArrowCursor.png",
      ] {
         assert_eq!(fs::read(content.join(rel)).unwrap(), png(7));
      }
      assert_eq!(fs::read(content.join("textures/ui/Emotes/Editor/Large/Wheel.png")).unwrap(), b"orig-wheel");
      assert_eq!(fs::read(content.join("fonts/Roboto-Regular.ttf")).unwrap(), b"orig-roboto");

      clear_asset(&local, Kind::Cursor).unwrap();
      let after_clear = super::status(&local);
      assert!(!after_clear.cursor.active && !after_clear.cursor.applied);
      assert_eq!(fs::read(content.join("textures/Cursors/KeyboardMouse/ArrowCursor.png")).unwrap(), b"orig-arrow");
      assert_eq!(fs::read(content.join("textures/ui/VirtualCursor/cursorDefault.png")).unwrap(), b"orig-virtual");
      assert_eq!(fs::read(content.join("textures/ArrowCursor.png")).unwrap(), b"orig-top");

      let _ = fs::remove_dir_all(&local);
   }

   #[test]
   fn changing_a_custom_file_keeps_the_original_backup() {
      let local = scratch("replace");
      let content = fixture(&local);
      let first = local.join("first.png");
      let second = local.join("second.png");
      fs::write(&first, png(1)).unwrap();
      fs::write(&second, png(2)).unwrap();

      set_asset(&local, Kind::Cursor, &first).unwrap();
      set_asset(&local, Kind::Cursor, &second).unwrap();
      assert_eq!(fs::read(content.join("textures/ArrowCursor.png")).unwrap(), png(2));

      clear_asset(&local, Kind::Cursor).unwrap();
      assert_eq!(fs::read(content.join("textures/ArrowCursor.png")).unwrap(), b"orig-top");
      let _ = fs::remove_dir_all(&local);
   }

   #[test]
   fn emote_replaces_in_game_wheel_backgrounds_and_editor_wheels() {
      let local = scratch("emote");
      let content = fixture(&local);
      let source = local.join("wheel.png");
      fs::write(&source, png(9)).unwrap();

      set_asset(&local, Kind::Emote, &source).unwrap();
      let status = status(&local);
      assert!(status.emote.applied);
      assert_eq!(status.emote.target_files, 4);
      for rel in [
         "textures/ui/Emotes/Editor/Large/Wheel.png",
         "textures/ui/Emotes/Editor/Small/Wheel@2x.png",
         "textures/ui/Emotes/Large/CircleBackground.png",
         "textures/ui/Emotes/Small/SegmentedCircle@2x.png",
      ] {
         assert_eq!(fs::read(content.join(rel)).unwrap(), png(9), "{rel}");
      }
      for rel in [
         "textures/ui/Emotes/Large/SelectedLine.png",
         "textures/ui/Emotes/TenFoot/SelectedGradient@3x.png",
         "textures/ui/Emotes/EmotesIcon.png",
      ] {
         assert_ne!(fs::read(content.join(rel)).unwrap(), png(9), "{rel}");
      }

      clear_asset(&local, Kind::Emote).unwrap();
      assert_eq!(fs::read(content.join("textures/ui/Emotes/Editor/Large/Wheel.png")).unwrap(), b"orig-wheel");
      assert_eq!(fs::read(content.join("textures/ui/Emotes/Large/CircleBackground.png")).unwrap(), b"orig-circle");
      assert_eq!(fs::read(content.join("textures/ui/Emotes/Large/SelectedLine.png")).unwrap(), b"orig-line");
      assert_eq!(fs::read(content.join("textures/ui/Emotes/Small/SegmentedCircle@2x.png")).unwrap(), b"orig-segmented2");
      assert_eq!(fs::read(content.join("textures/ui/Emotes/TenFoot/SelectedGradient@3x.png")).unwrap(), b"orig-gradient3");
      assert_eq!(fs::read(content.join("textures/ui/Emotes/EmotesIcon.png")).unwrap(), b"orig-emote-icon");
      let _ = fs::remove_dir_all(&local);
   }

   #[test]
   fn font_replaces_latin_fonts_and_leaves_fallbacks_alone() {
      let local = scratch("font");
      let content = fixture(&local);
      let source = local.join("my-font.otf");
      let mut bytes = b"OTTO".to_vec();
      bytes.extend_from_slice(&[1, 2, 3, 4]);
      fs::write(&source, &bytes).unwrap();

      set_asset(&local, Kind::Font, &source).unwrap();
      let status = status(&local);
      assert!(status.font.applied);
      assert_eq!(status.font.target_files, 4);
      assert_eq!(status.font.applied_files, 4);
      assert!(status.font.preview.as_deref().unwrap().starts_with("data:font/otf;base64,"));
      for rel in [
         "fonts/BuilderSans-Regular.otf",
         "fonts/Roboto-Regular.ttf",
         "fonts/RobotoMono-Regular.ttf",
         "fonts/Roboto-Italic.ttf",
      ] {
         assert_eq!(fs::read(content.join(rel)).unwrap(), bytes);
      }
      assert_eq!(fs::read(content.join("fonts/NotoSansThaiUI-Regular.ttf")).unwrap(), b"orig-noto");
      assert_eq!(fs::read(content.join("fonts/RobloxEmoji.ttf")).unwrap(), b"orig-emoji");
      assert_eq!(fs::read(content.join("fonts/TwemojiMozilla.ttf")).unwrap(), b"orig-twemoji");
      assert_eq!(fs::read(content.join("fonts/gamecontrollerdb.txt")).unwrap(), b"orig-pad");

      clear_asset(&local, Kind::Font).unwrap();
      assert_eq!(fs::read(content.join("fonts/BuilderSans-Regular.otf")).unwrap(), b"orig-builder");
      assert_eq!(fs::read(content.join("fonts/Roboto-Regular.ttf")).unwrap(), b"orig-roboto");
      let _ = fs::remove_dir_all(&local);
   }

   #[test]
   fn apply_all_reaches_new_versions_and_other_installs() {
      let local = scratch("apply");
      fixture(&local);
      let strap = local.join("Bloxstrap/Versions/version-strap/content");
      write(&strap.join("textures/Cursors/KeyboardMouse/ArrowCursor.png"), b"strap-orig");
      let source = local.join("cursor.png");
      fs::write(&source, png(3)).unwrap();
      set_asset(&local, Kind::Cursor, &source).unwrap();

      let new_content = local.join("Roblox/Versions/version-new/content");
      write(&new_content.join("textures/Cursors/KeyboardMouse/ArrowCursor.png"), b"new-orig");
      let status = apply_all(&local);
      assert_eq!(status.cursor.versions, 3);
      assert!(status.cursor.applied);
      assert_eq!(fs::read(new_content.join("textures/Cursors/KeyboardMouse/ArrowCursor.png")).unwrap(), png(3));
      assert_eq!(fs::read(strap.join("textures/Cursors/KeyboardMouse/ArrowCursor.png")).unwrap(), png(3));

      clear_asset(&local, Kind::Cursor).unwrap();
      assert_eq!(fs::read(new_content.join("textures/Cursors/KeyboardMouse/ArrowCursor.png")).unwrap(), b"new-orig");
      assert_eq!(fs::read(strap.join("textures/Cursors/KeyboardMouse/ArrowCursor.png")).unwrap(), b"strap-orig");
      assert_eq!(
         fs::read(local.join("Roblox/Versions/version-test/content/textures/Cursors/KeyboardMouse/ArrowCursor.png")).unwrap(),
         b"orig-arrow"
      );
      let _ = fs::remove_dir_all(&local);
   }

   #[test]
   fn rejects_wrong_file_types() {
      let local = scratch("reject");
      fixture(&local);
      let fake = local.join("fake.png");
      fs::write(&fake, b"not a png").unwrap();
      assert!(set_asset(&local, Kind::Cursor, &fake).is_err());

      let wrong_ext = local.join("cursor.jpg");
      fs::write(&wrong_ext, png(1)).unwrap();
      assert!(set_asset(&local, Kind::Cursor, &wrong_ext).is_err());

      let bad_font = local.join("bad.ttf");
      fs::write(&bad_font, b"nope").unwrap();
      assert!(set_asset(&local, Kind::Font, &bad_font).is_err());

      let wrong_font_ext = local.join("font.png");
      fs::write(&wrong_font_ext, font(1)).unwrap();
      assert!(set_asset(&local, Kind::Font, &wrong_font_ext).is_err());

      let after = status(&local);
      assert!(!after.cursor.active && !after.font.active);
      let _ = fs::remove_dir_all(&local);
   }
}
