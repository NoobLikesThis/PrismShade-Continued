use std::fs;
use std::io::{Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};

use serde::Serialize;

#[derive(Serialize, Clone, Copy, PartialEq, Eq, Debug)]
#[serde(rename_all = "camelCase")]
pub enum Stage {
   Idle,
   WaitingForRoblox,
   Preparing,
   ReadyForOverlay,
   Connecting,
   WaitingForColor,
   Hidden,
   Rendering,
   NeedsFocus,
   Stopping,
   Failed,
}

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct Reading {
   pub stage: Stage,
   // The controller's own words for this state, without the STATUS prefix.
   pub message: Option<String>,
}

// The last STATUS line of the controller's log decides what the launcher shows.
pub fn reading_from(text: &str) -> Reading {
   let last = text.lines().rev().find_map(|line| line.trim().strip_prefix("STATUS "));

   let Some(message) = last else {
      return Reading { stage: Stage::Idle, message: None };
   };

   let stage = if message.starts_with("Failed") {
      Stage::Failed
   } else if message.starts_with("Waiting for Roblox") {
      Stage::WaitingForRoblox
   } else if message.starts_with("Preparing") {
      Stage::Preparing
   } else if message.starts_with("Open ") {
      Stage::ReadyForOverlay
   } else if message.starts_with("Connecting") {
      Stage::Connecting
   } else if message.starts_with("Waiting for fresh color") {
      Stage::WaitingForColor
   } else if message.starts_with("Hidden") || message.starts_with("Bypass") {
      Stage::Hidden
   } else if message.starts_with("Rendering") {
      Stage::Rendering
   } else if message.starts_with("Focus") {
      Stage::NeedsFocus
   } else if message.starts_with("Stopping") {
      Stage::Stopping
   } else {
      Stage::Idle
   };

   Reading { stage, message: Some(message.to_string()) }
}

// The newest plaintext .log file in a folder whose name starts with the prefix,
// such as "injector-".  Sealed .plog / .plog.1 companions share the prefix and
// are written right after the .log, so ignoring non-.log extensions keeps the
// launcher from reading encrypted bytes as plaintext.
pub fn newest(folder: &Path, prefix: &str) -> Option<PathBuf> {
   fs::read_dir(folder)
      .ok()?
      .filter_map(Result::ok)
      .filter(|entry| {
         let name = entry.file_name().to_string_lossy().to_string();
         name.starts_with(prefix) && name.to_ascii_lowercase().ends_with(".log")
      })
      .filter_map(|entry| {
         let modified = entry.metadata().ok()?.modified().ok()?;

         Some((modified, entry.path()))
      })
      .max_by_key(|(modified, _)| *modified)
      .map(|(_, path)| path)
}

const TAIL_BYTES: u64 = 64 * 1024;

// The end of a file, never more than 64 KB, starting at a whole line.
pub fn tail_text(file: &Path) -> String {
   let Ok(mut handle) = fs::File::open(file) else {
      return String::new();
   };
   let length = handle.metadata().map(|meta| meta.len()).unwrap_or(0);
   let start = length.saturating_sub(TAIL_BYTES);

   if handle.seek(SeekFrom::Start(start)).is_err() {
      return String::new();
   }

   let mut bytes = Vec::new();

   if handle.read_to_end(&mut bytes).is_err() {
      return String::new();
   }

   let text = String::from_utf8_lossy(&bytes).to_string();

   if start == 0 {
      return text;
   }

   match text.find('\n') {
      Some(index) => text[index + 1..].to_string(),
      None => String::new(),
   }
}

pub fn last_lines(text: &str, count: usize) -> Vec<String> {
   let lines: Vec<&str> = text.lines().collect();
   let skip = lines.len().saturating_sub(count);

   lines[skip..].iter().map(|line| line.to_string()).collect()
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn the_last_status_line_wins() {
      let text = "LOAD stage=x\nSTATUS Waiting for Roblox\nTARGET selected pid=5\nSTATUS Preparing window capture target=5\n";

      assert_eq!(reading_from(text).stage, Stage::Preparing);
   }

   #[test]
   fn each_controller_state_maps_to_a_stage() {
      let cases = [
         ("STATUS Waiting for Roblox", Stage::WaitingForRoblox),
         ("STATUS Open overlay.exe target=77", Stage::ReadyForOverlay),
         ("STATUS Connecting target=1 renderer=2 code=0", Stage::Connecting),
         ("STATUS Rendering target=1 renderer=2 code=0", Stage::Rendering),
         ("STATUS Hidden: game inactive or minimized target=1", Stage::Hidden),
         ("STATUS Bypass: depth unavailable or stale target=1", Stage::Hidden),
         ("STATUS Failed: PrismShade engine DLL missing.", Stage::Failed),
         ("STATUS Focus the intended Roblox window, then open the overlay.", Stage::NeedsFocus),
         ("STATUS Stopping capture and overlays", Stage::Stopping),
      ];

      for (line, stage) in cases {
         assert_eq!(reading_from(line).stage, stage, "{line}");
      }
   }

   #[test]
   fn no_status_line_is_idle() {
      assert_eq!(reading_from("LOAD stage=open-target\n").stage, Stage::Idle);
      assert_eq!(reading_from("").message, None);
   }

   #[test]
   fn the_tail_starts_at_a_whole_line() {
      let folder = std::env::temp_dir().join(format!("prismshade-log-test-{}", std::process::id()));

      fs::create_dir_all(&folder).unwrap();

      let file = folder.join("injector-1.log");
      let big = "x".repeat(70_000);

      fs::write(&file, format!("{big}\nSTATUS Rendering target=1\n")).unwrap();

      assert_eq!(tail_text(&file), "STATUS Rendering target=1\n");
      assert_eq!(newest(&folder, "injector-"), Some(file));
      assert_eq!(newest(&folder, "overlay-"), None);
   }

   #[test]
   fn newest_ignores_sealed_plog_companions() {
      let folder = std::env::temp_dir().join(format!("prismshade-plog-test-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();

      let plain = folder.join("depth-supervisor.log");
      fs::write(&plain, "supervisor: started\n").unwrap();
      // Sealed companion written after the plaintext log (same prefix, newer mtime).
      let sealed = folder.join("depth-supervisor.plog");
      fs::write(&sealed, b"PSL2\x00\x01\x02encrypted-bytes").unwrap();
      let rotated = folder.join("depth-supervisor.plog.1");
      fs::write(&rotated, b"PSL2\x00\x01\x02rotated-bytes").unwrap();

      assert_eq!(newest(&folder, "depth-supervisor"), Some(plain));
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn last_lines_keeps_the_end() {
      assert_eq!(last_lines("a\nb\nc\nd", 2), vec!["c", "d"]);
      assert_eq!(last_lines("a", 5), vec!["a"]);
   }
}
