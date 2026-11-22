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
   pub name: String,
   pub path: String,
   pub bytes: u64,
   pub frames: u64,
   pub has_video: bool,
   pub complete: bool,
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
// the count, which is exactly what "unfinished" means.
fn depth_frames(path: &Path) -> (u64, bool) {
   let Ok(mut file) = fs::File::open(path) else {
      return (0, false);
   };
   use std::io::{Read, Seek, SeekFrom};

   let mut magic = [0u8; 8];
   if file.read_exact(&mut magic).is_err() || &magic != MAGIC {
      return (0, false);
   }
   let mut header = [0u8; 20];
   if file.read_exact(&mut header).is_err() {
      return (0, false);
   }

   let mut frames = 0u64;
   loop {
      let mut fixed = [0u8; 16];
      match file.read_exact(&mut fixed) {
         Ok(()) => {}
         Err(_) => return (frames, true),
      }
      let size = u32::from_le_bytes([fixed[12], fixed[13], fixed[14], fixed[15]]) as u64;
      if file.seek(SeekFrom::Current(size as i64)).is_err() {
         return (frames, false);
      }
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
         let preset = fs::read_to_string(path.join("take.json"))
            .ok()
            .and_then(|text| serde_json::from_str::<serde_json::Value>(&text).ok())
            .and_then(|value| value.get("preset").and_then(|name| name.as_str()).map(str::to_string));
         CaptureEntry {
            preset,
            name: entry.file_name().to_string_lossy().to_string(),
            path: path.to_string_lossy().to_string(),
            bytes: folder_bytes(&path),
            frames,
            has_video,
            complete,
         }
      })
      .collect();

   // Newest first: a take is named take-YYYYMMDD-HHMMSS, so the name sorts by time.
   captures.sort_by(|left, right| right.name.cmp(&left.name));
   captures
}

// The presets a take can be set to render with: the `.ini` files beside the
// overlay, which is where ReShade keeps them.
pub fn presets(kit_dir: &Path) -> Vec<String> {
   let Ok(entries) = fs::read_dir(kit_dir) else {
      return Vec::new();
   };
   let mut names: Vec<String> = entries
      .filter_map(Result::ok)
      .filter(|entry| entry.path().is_file())
      .filter(|entry| {
         entry
            .path()
            .extension()
            .is_some_and(|extension| extension.eq_ignore_ascii_case("ini"))
      })
      .map(|entry| entry.file_name().to_string_lossy().to_string())
      .collect();
   names.sort();
   names
}

// Records the choice on the take itself, so the association survives a restart and
// a later renderer has something to read.
pub fn set_preset(path: &str, preset: &str) -> Result<(), String> {
   let folder = PathBuf::from(path);
   if !folder.is_dir() {
      return Err("that take is no longer on disk".into());
   }
   let document = serde_json::json!({ "preset": preset });
   fs::write(folder.join("take.json"), serde_json::to_string_pretty(&document).unwrap_or_default())
      .map_err(|error| format!("could not save the take's preset: {error}"))
}

pub fn open(path: &str) -> Result<(), String> {   let folder = PathBuf::from(path);
   if !folder.is_dir() {
      return Err("that take is no longer on disk".into());
   }
   let video = folder.join("color.mp4");
   let target = if video.is_file() { video } else { folder };
   std::process::Command::new("explorer.exe")
      .arg(target)
      .spawn()
      .map(|_| ())
      .map_err(|error| format!("could not open the take: {error}"))
}

pub fn reveal(path: &str) -> Result<(), String> {
   let folder = PathBuf::from(path);
   if !folder.is_dir() {
      return Err("that take is no longer on disk".into());
   }
   std::process::Command::new("explorer.exe")
      .arg(folder)
      .spawn()
      .map(|_| ())
      .map_err(|error| format!("could not open the folder: {error}"))
}

// Only inside the captures folder: a path from the page is data, and a delete is
// the one action here that cannot be undone.
pub fn delete(path: &str) -> Result<(), String> {
   let folder = PathBuf::from(path);
   let Some(root) = root() else {
      return Err("no captures folder".into());
   };
   let canonical_root = fs::canonicalize(&root).map_err(|error| error.to_string())?;
   let canonical = fs::canonicalize(&folder).map_err(|error| error.to_string())?;
   if !canonical.starts_with(&canonical_root) || canonical == canonical_root {
      return Err("that is not a take folder".into());
   }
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

      assert_eq!(depth_frames(&folder.join("depth.bin")), (1, true));
      let _ = fs::remove_dir_all(&folder);
   }
}
