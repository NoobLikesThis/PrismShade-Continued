use std::fs;
use std::path::{Path, PathBuf};

use serde::Serialize;

// Takes written by the overlay: one folder each, `color.mp4` and `depth.bin`.
// The page only reads them - the overlay owns the writing, and a take the game was
// closed on is still listed, marked unfinished rather than hidden.
const FOLDER: &str = "PrismShade Captures";
const MAGIC: &[u8; 8] = b"PSCAPT01";

#[derive(Serialize, Clone, Debug)]
#[serde(rename_all = "camelCase")]
pub struct CaptureEntry {
   /// The preset this take is set to render with, when one has been chosen.
   pub preset: Option<String>,
   /// The rate the take was written at; 30 for a take that predates the field.
   pub fps: u32,
   pub name: String,
   pub path: String,
   pub bytes: u64,
   pub frames: u64,
   pub has_video: bool,
   pub complete: bool,
   /// Path to `<take>/rendered` when a rendered `color.mp4` exists on disk.
   pub rendered_path: Option<String>,
}

fn root() -> Option<PathBuf> {
   let profile = std::env::var_os("USERPROFILE")?;
   Some(PathBuf::from(profile).join("Videos").join(FOLDER))
}

fn folder_bytes(folder: &Path) -> u64 {
   fs::read_dir(folder)
      .map(|entries| {
         entries
            .filter_map(Result::ok)
            .filter_map(|entry| entry.metadata().ok())
            .filter(|meta| meta.is_file())
            .map(|meta| meta.len())
            .sum()
      })
      .unwrap_or(0)
}

// Counts records rather than reading depth: the header is skipped, then each
// record's fixed part is read and its payload seeked over. A record cut short ends
// the count with complete=false, which is what "unfinished" means.
fn depth_frames(path: &Path) -> (u64, bool) {
   let Ok(mut file) = fs::File::open(path) else {
      return (0, false);
   };
   use std::io::{Read, Seek, SeekFrom};

   let length = file.metadata().map(|meta| meta.len()).unwrap_or(0);
   let mut magic = [0u8; 8];
   if file.read_exact(&mut magic).is_err() || &magic != MAGIC {
      return (0, false);
   }
   let mut header = [0u8; 20];
   if file.read_exact(&mut header).is_err() {
      return (0, false);
   }

   let mut position = (magic.len() + header.len()) as u64;
   let mut frames = 0u64;
   loop {
      let remaining = length.saturating_sub(position);
      if remaining == 0 {
         return (frames, true);
      }
      if remaining < 16 {
         return (frames, false);
      }
      let mut fixed = [0u8; 16];
      if file.read_exact(&mut fixed).is_err() {
         return (frames, false);
      }
      let size = u32::from_le_bytes([fixed[12], fixed[13], fixed[14], fixed[15]]) as u64;
      position += fixed.len() as u64;
      if size > length.saturating_sub(position) {
         return (frames, false);
      }
      if file.seek(SeekFrom::Current(size as i64)).is_err() {
         return (frames, false);
      }
      position += size;
      frames += 1;
   }
}

pub fn list() -> Vec<CaptureEntry> {
   let Some(root) = root() else {
      return Vec::new();
   };
   let Ok(entries) = fs::read_dir(&root) else {
      return Vec::new();
   };

   let mut captures: Vec<CaptureEntry> = entries
      .filter_map(Result::ok)
      .filter(|entry| entry.path().is_dir())
      .map(|entry| {
         let path = entry.path();
         let has_video = path.join("color.mp4").is_file();
         let (frames, complete) = depth_frames(&path.join("depth.bin"));
         let take = take_document(&path);
         let preset = take
            .get("preset")
            .and_then(|name| name.as_str())
            .map(str::to_string);
         let fps = take
            .get("fps")
            .and_then(|rate| rate.as_u64())
            .map(|rate| rate as u32)
            .unwrap_or(30);
         let rendered_dir = path.join("rendered");
         let rendered_path = rendered_dir
            .join("color.mp4")
            .is_file()
            .then(|| plain_path(&rendered_dir).to_string_lossy().to_string());
         CaptureEntry {
            preset,
            fps,
            name: entry.file_name().to_string_lossy().to_string(),
            path: path.to_string_lossy().to_string(),
            bytes: folder_bytes(&path),
            frames,
            has_video,
            complete,
            rendered_path,
         }
      })
      .collect();

   // Newest first: a take is named take-YYYYMMDD-HHMMSS, so the name sorts by time.
   captures.sort_by(|left, right| right.name.cmp(&left.name));
   captures
}

// What the take says about itself: the overlay writes the rate it was recorded at,
// the page writes the preset, and neither may drop the other's keys.
fn take_document(folder: &Path) -> serde_json::Value {
   fs::read_to_string(folder.join("take.json"))
      .ok()
      .and_then(|text| serde_json::from_str::<serde_json::Value>(&text).ok())
      .filter(|value| value.is_object())
      .unwrap_or_else(|| serde_json::json!({}))
}

// The presets a take can be set to render with: the `.ini` files beside the
// overlay and in the presets folder, which is where the engine keeps them. The
// generated configs are not looks and are left out.
pub fn presets(kit_dir: &Path) -> Vec<String> {
   let mut names = Vec::new();
   for folder in [kit_dir.to_path_buf(), kit_dir.join("presets")] {
      let Ok(entries) = fs::read_dir(&folder) else {
         continue;
      };
      names.extend(
         entries
            .filter_map(Result::ok)
            .filter(|entry| entry.path().is_file())
            .filter(|entry| {
               entry
                  .path()
                  .extension()
                  .is_some_and(|extension| extension.eq_ignore_ascii_case("ini"))
            })
            .filter_map(|entry| entry.file_name().to_str().map(str::to_string))
            .filter(|name| {
               !crate::payload::is_generated_config(name) && !name.eq_ignore_ascii_case("PrismShade.ini")
            }),
      );
   }
   names.sort();
   names.dedup();
   names
}

// Records the choice on the take itself, so the association survives a restart and
// a later renderer has something to read.
pub fn set_preset(path: &str, preset: &str) -> Result<(), String> {
   let folder = PathBuf::from(path);
   if !folder.is_dir() {
      return Err("that take is no longer on disk".into());
   }
   let folder = take_folder(path)?;
   let mut document = take_document(&folder);
   document["preset"] = serde_json::Value::String(preset.to_string());
   fs::write(folder.join("take.json"), serde_json::to_string_pretty(&document).unwrap_or_default())
      .map_err(|error| format!("could not save the take's preset: {error}"))
}

// Only inside the captures folder: a path from the page is data.
fn contained_take(root: &Path, path: &str) -> Result<PathBuf, String> {
   let canonical_root = fs::canonicalize(root).map_err(|error| error.to_string())?;
   let canonical = fs::canonicalize(path).map_err(|error| error.to_string())?;
   if !canonical.starts_with(&canonical_root) || canonical == canonical_root {
      return Err("that is not a take folder".into());
   }
   Ok(canonical)
}

fn take_folder(path: &str) -> Result<PathBuf, String> {
   let root = root().ok_or("no captures folder")?;
   contained_take(&root, path)
}

// Runs the kit's renderer over a take: decode the video, resample to the height
// asked for, encode beside the take. The renderer is its own process because the
// overlay's chain lives inside a live Present hook.
pub fn render(kit_dir: &Path, path: &str, height: u32, interp: u32) -> Result<String, String> {
   let exe = kit_dir.join("prismshade-render.exe");
   if !exe.is_file() {
      return Err("prismshade-render.exe is not in the kit folder. Re-extract the kit.".into());
   }

   let canonical = take_folder(path)?;
   if !canonical.join("color.mp4").is_file() {
      return Err("this take has no color.mp4 to render".into());
   }

   let mut command = std::process::Command::new(&exe);
   command.current_dir(kit_dir).arg(plain_path(&canonical));
   if height != 0 {
      command.arg("--height").arg(height.to_string());
   }
   let interp = interp.clamp(1, 4);
   if interp > 1 {
      command.arg("--interp").arg(interp.to_string());
   }
   crate::control::hide_console(&mut command);

   let output = command
      .output()
      .map_err(|error| format!("could not start the renderer: {error}"))?;

   if !output.status.success() {
      let said = String::from_utf8_lossy(&output.stdout).trim().to_string();
      return Err(if said.is_empty() {
         format!("the renderer stopped with {}", output.status)
      } else {
         said
      });
   }

   Ok(plain_path(&canonical.join("rendered")).to_string_lossy().to_string())
}

// Explorer and the renderer's Media Foundation URL reader do not accept the
// verbatim `\\?\` prefix canonicalize returns.
fn plain_path(path: &Path) -> PathBuf {
   #[cfg(windows)]
   if let Some(text) = path.to_str() {
      if let Some(rest) = text.strip_prefix(r"\\?\UNC\") {
         return PathBuf::from(format!(r"\\{rest}"));
      }
      if let Some(rest) = text.strip_prefix(r"\\?\") {
         return PathBuf::from(rest);
      }
   }
   path.to_path_buf()
}

pub fn open(path: &str) -> Result<(), String> {
   let folder = PathBuf::from(path);
   if !folder.is_dir() {
      return Err("that take is no longer on disk".into());
   }
   let folder = take_folder(path)?;
   let video = folder.join("color.mp4");
   if video.is_file() {
      crate::control::open_with_default(&plain_path(&video))
   } else {
      crate::control::reveal(&plain_path(&folder))
   }
}

pub fn reveal(path: &str) -> Result<(), String> {
   let folder = PathBuf::from(path);
   if !folder.is_dir() {
      return Err("that take is no longer on disk".into());
   }
   let folder = take_folder(path)?;
   crate::control::reveal(&plain_path(&folder))
}

// Only inside the captures folder: a path from the page is data, and a delete is
// the one action here that cannot be undone.
pub fn delete(path: &str) -> Result<(), String> {
   let canonical = take_folder(path)?;
   fs::remove_dir_all(&canonical).map_err(|error| format!("could not delete the take: {error}"))
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn a_folder_without_a_header_counts_as_no_frames() {
      let folder = std::env::temp_dir().join(format!("prismshade-take-test-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();
      fs::write(folder.join("depth.bin"), b"not a take").unwrap();

      assert_eq!(depth_frames(&folder.join("depth.bin")), (0, false));
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn a_truncated_take_reports_what_it_holds() {
      let folder = std::env::temp_dir().join(format!("prismshade-take-test2-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();
      let mut bytes = Vec::new();
      bytes.extend_from_slice(MAGIC);
      bytes.extend_from_slice(&[0u8; 20]);
      // One whole record with an empty payload, then a cut one.
      bytes.extend_from_slice(&0u32.to_le_bytes());
      bytes.extend_from_slice(&0i64.to_le_bytes());
      bytes.extend_from_slice(&0u32.to_le_bytes());
      bytes.extend_from_slice(&[0u8; 5]);
      fs::write(folder.join("depth.bin"), &bytes).unwrap();

      assert_eq!(depth_frames(&folder.join("depth.bin")), (1, false));
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn a_cut_payload_record_is_unfinished_and_not_counted() {
      let folder = std::env::temp_dir().join(format!("prismshade-take-test3-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();
      let mut bytes = Vec::new();
      bytes.extend_from_slice(MAGIC);
      bytes.extend_from_slice(&[0u8; 20]);
      // A whole frame, then a record header promising four bytes with only two present.
      bytes.extend_from_slice(&0u32.to_le_bytes());
      bytes.extend_from_slice(&0i64.to_le_bytes());
      bytes.extend_from_slice(&4u32.to_le_bytes());
      bytes.extend_from_slice(&[0u8; 4]);
      bytes.extend_from_slice(&1u32.to_le_bytes());
      bytes.extend_from_slice(&0i64.to_le_bytes());
      bytes.extend_from_slice(&4u32.to_le_bytes());
      bytes.extend_from_slice(&[0u8; 2]);
      fs::write(folder.join("depth.bin"), &bytes).unwrap();

      assert_eq!(depth_frames(&folder.join("depth.bin")), (1, false));
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn a_whole_take_is_complete() {
      let folder = std::env::temp_dir().join(format!("prismshade-take-test4-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();
      let mut bytes = Vec::new();
      bytes.extend_from_slice(MAGIC);
      bytes.extend_from_slice(&[0u8; 20]);
      bytes.extend_from_slice(&0u32.to_le_bytes());
      bytes.extend_from_slice(&0i64.to_le_bytes());
      bytes.extend_from_slice(&4u32.to_le_bytes());
      bytes.extend_from_slice(&[0u8; 4]);
      fs::write(folder.join("depth.bin"), &bytes).unwrap();

      assert_eq!(depth_frames(&folder.join("depth.bin")), (1, true));
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn only_folders_below_the_captures_root_are_takes() {
      let base = std::env::temp_dir().join(format!("prismshade-take-root-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let root = base.join("captures");
      let take = root.join("take-1");
      let outside = base.join("outside");
      fs::create_dir_all(&take).unwrap();
      fs::create_dir_all(&outside).unwrap();

      assert_eq!(
         contained_take(&root, &take.to_string_lossy()).unwrap(),
         fs::canonicalize(&take).unwrap()
      );
      assert!(contained_take(&root, &root.to_string_lossy()).is_err());
      assert!(contained_take(&root, &outside.to_string_lossy()).is_err());
      assert!(contained_take(&root, &base.join("missing").to_string_lossy()).is_err());
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn open_and_reveal_refuse_a_take_that_is_gone() {
      let missing = std::env::temp_dir().join(format!("prismshade-take-missing-{}", std::process::id()));
      let _ = fs::remove_dir_all(&missing);
      let path = missing.to_string_lossy();
      assert_eq!(open(&path), Err("that take is no longer on disk".to_string()));
      assert_eq!(reveal(&path), Err("that take is no longer on disk".to_string()));
   }

   #[cfg(windows)]
   #[test]
   fn plain_path_strips_verbatim_prefixes() {
      assert_eq!(
         plain_path(Path::new(r"C:\Users\Example\Videos\PrismShade Captures\take-1")),
         PathBuf::from(r"C:\Users\Example\Videos\PrismShade Captures\take-1")
      );
      assert_eq!(
         plain_path(Path::new(r"\\?\C:\Users\Example\Videos\PrismShade Captures\take-1")),
         PathBuf::from(r"C:\Users\Example\Videos\PrismShade Captures\take-1")
      );
      assert_eq!(
         plain_path(Path::new(r"\\?\UNC\server\share\take-1")),
         PathBuf::from(r"\\server\share\take-1")
      );
   }

   #[test]
   fn render_presets_leave_out_configs_and_menu_preferences() {
      let base = std::env::temp_dir().join(format!("prismshade-take-presets-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let kit = base.join("kit");
      fs::create_dir_all(kit.join("presets")).unwrap();
      for name in ["PrismShadePreset.ini", "PrismShade.ini", "PrismShadeEngine.ini", "Session.ini", "UPPER.INI"] {
         fs::write(kit.join(name), "x").unwrap();
      }
      fs::write(kit.join("presets").join("Custom.ini"), "x").unwrap();

      assert_eq!(presets(&kit), vec!["Custom.ini", "PrismShadePreset.ini", "UPPER.INI"]);
      let _ = fs::remove_dir_all(&base);
   }
}
