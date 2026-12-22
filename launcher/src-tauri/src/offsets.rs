// The offsets the kit records for a client build, and whether the cached ones
// still describe the build that is installed.
//
// The cache lives where the injector writes it: %LOCALAPPDATA%\PrismShade\offsets
// \<stamp>-<size>\offsets.json.  A dump is current when it was written in the
// route format (3) and recorded the live OM entry; anything older describes a
// layout that no longer matches, and Roblox replacing its client does the same
// by changing the build key.

use std::fs;
use std::io::{Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};
use std::process::Command;

use serde::Serialize;

#[cfg(windows)]
const CREATE_NO_WINDOW: u32 = 0x0800_0000;

// The dump that records the route; a file from before it has no OM entry.
const ROUTE_FORMAT: u64 = 3;

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct OffsetsStatus {
   /// Build key of the client Roblox has installed, when one was found.
   pub installed: Option<String>,
   /// Build key of the dump the cache holds for that client.
   pub cached: Option<String>,
   /// True when the cached dump is missing, older than the route format, or for
   /// another build - the cases the Update button exists for.
   pub outdated: bool,
   /// True when a client is running, which is when a dump can be taken at all.
   pub can_update: bool,
}

fn build_key(size: u64, stamp: u32) -> String {
   format!("{stamp:08x}-{size:x}")
}

// SizeOfImage and TimeDateStamp from the PE headers, read without loading the
// image: the client executable is tens of megabytes and only 84 bytes matter.
fn pe_identity(path: &Path) -> Option<(u64, u32)> {
   let mut file = fs::File::open(path).ok()?;
   let mut dos = [0u8; 0x40];
   file.read_exact(&mut dos).ok()?;
   if &dos[0..2] != b"MZ" {
      return None;
   }
   let pe = u32::from_le_bytes(dos[0x3c..0x40].try_into().ok()?) as u64;
   file.seek(SeekFrom::Start(pe)).ok()?;
   let mut header = [0u8; 84];
   file.read_exact(&mut header).ok()?;
   if &header[0..4] != b"PE\0\0" {
      return None;
   }
   let stamp = u32::from_le_bytes(header[8..12].try_into().ok()?);
   let magic = u16::from_le_bytes(header[24..26].try_into().ok()?);
   // The depth host is an x64 image and maps only AMD64 clients.  PE32 (0x10b)
   // is a different OptionalHeader layout and cannot be armed; refusing it
   // stops a 32-bit install being reported as a build the host can handle.
   if magic != 0x20b {
      return None;
   }
   let size = u32::from_le_bytes(header[80..84].try_into().ok()?) as u64;
   Some((size, stamp))
}

pub fn cache_root() -> Option<PathBuf> {
   std::env::var_os("LOCALAPPDATA").map(|local| PathBuf::from(local).join("PrismShade").join("offsets"))
}

fn installed_key(local: &Path) -> Option<String> {
   let install = crate::roblox::detect(local);
   install.client.as_deref().and_then(pe_identity).map(|(size, stamp)| build_key(size, stamp))
}

// Format and recorded route of the cached dump for one build, when it reads.
fn cached_route(entry: &Path) -> Option<(u64, String)> {
   let text = fs::read_to_string(entry.join("offsets.json")).ok()?;
   let value: serde_json::Value = serde_json::from_str(&text).ok()?;
   let format = value.get("format").and_then(|value| value.as_u64()).unwrap_or(0);
   let forward = value.get("om_forward_rva").and_then(|value| value.as_str()).unwrap_or("0x0").to_string();
   Some((format, forward))
}

fn describe(local: &Path, client: Option<u32>) -> OffsetsStatus {
   let installed = installed_key(local);
   let route = installed
      .as_deref()
      .and_then(|key| cache_root().map(|root| root.join(key)))
      .as_deref()
      .and_then(cached_route);
   let current = route.as_ref().is_some_and(|(format, forward)| *format >= ROUTE_FORMAT && forward != "0x0");
   let cached = route.map(|_| installed.clone().unwrap_or_default());

   OffsetsStatus {
      outdated: installed.is_some() && !current,
      cached,
      installed,
      can_update: client.is_some(),
   }
}

pub fn status(kit_dir: Option<&Path>) -> OffsetsStatus {
   let local = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_default();
   let overlay = kit_dir.and_then(crate::kit::overlay_name).unwrap_or("overlay.exe");
   let client = crate::processes::snapshot(overlay).roblox.first().copied();

   describe(&local, client)
}

fn dump_route(host: &Path, kit_dir: &Path, pid: u32, entry: &Path) -> Result<bool, String> {
   let mut command = Command::new(host);
   command.current_dir(kit_dir).arg("dump").arg(pid.to_string()).arg(entry);

   #[cfg(windows)]
   {
      use std::os::windows::process::CommandExt;
      command.creation_flags(CREATE_NO_WINDOW);
   }

   let output = command
      .output()
      .map_err(|error| format!("could not start prismshade-injector.exe: {error}"))?;

   Ok(output.status.success())
}

// The mapper writes the bridge handoff for the pid, and the supervisor records the
// pid armed only after slot 33 is written. Until both exist the host's dump has no
// bridge record and falls back to scanning gigabytes of the client's address space,
// so wait for readiness here instead of spawning the dump in a loop. Once ready,
// two attempts cover the first frame that publishes the stub's OM record.
fn collect(
   host: &Path,
   kit_dir: &Path,
   pid: u32,
   entry: &Path,
   progress: &dyn Fn(&str),
) -> Result<(), String> {
   const WAIT: std::time::Duration = std::time::Duration::from_secs(2);
   let mut ready = false;
   for _ in 0..25 {
      if crate::depth::bridge_is_live(pid) && crate::depth::is_armed(pid) {
         ready = true;
         break;
      }
      progress("waiting for the depth host");
      std::thread::sleep(WAIT);
   }

   if !ready {
      if !crate::depth::bridge_is_live(pid) {
         return Err("Roblox started but the depth host never mapped its bridge, so there was no route to collect.".to_string());
      }
      return Err("Roblox started but the depth host never armed, so there was no route to collect.".to_string());
   }

   std::thread::sleep(std::time::Duration::from_millis(500));

   for attempt in 0..2 {
      if dump_route(host, kit_dir, pid, entry)? {
         return Ok(());
      }
      if attempt == 0 {
         progress("waiting for the depth host");
         std::thread::sleep(WAIT);
      }
   }

   Err("Roblox started but the depth host never armed, so there was no route to collect.".to_string())
}

// Starts the client the way the Start menu does: visible, in the user's session.
// The spawned pid is not the client's - Roblox's bootstrap hands the launch to an
// existing instance and exits - so the surviving pid is found by name.
#[cfg(windows)]
fn boot_client(exe: &Path, overlay: &str) -> Result<u32, String> {
   Command::new(exe)
      .spawn()
      .map_err(|error| format!("could not start Roblox: {error}"))?;

   for _ in 0..40 {
      if let Some(pid) = crate::processes::snapshot(overlay).roblox.first().copied() {
         return Ok(pid);
      }
      std::thread::sleep(std::time::Duration::from_millis(250));
   }

   Err("Roblox was started but never appeared as a client process.".to_string())
}

// Reads the route off a running client, or boots one when none is open, and
// writes it into the cache entry for the installed build.  The client is left
// running: it is the user's game, not a disposable harvest.
pub fn update(kit_dir: &Path, progress: &dyn Fn(&str)) -> Result<OffsetsStatus, String> {
   let local = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_default();
   let installed = installed_key(&local)
      .ok_or("The Roblox client could not be found, so the dump has no build to record.")?;
   let root = cache_root().ok_or("There is no per-user folder to keep offsets in.")?;
   let entry = root.join(&installed);

   fs::create_dir_all(&entry).map_err(|error| format!("could not create {}: {error}", entry.display()))?;

   let host = kit_dir.join("prismshade-injector.exe");
   if !host.is_file() {
      return Err("prismshade-injector.exe is missing from the kit folder.".to_string());
   }

   // The stub is only mapped while the depth supervisor runs, and the launcher
   // may be opened just for this button.
   let overlay = crate::kit::overlay_name(kit_dir).unwrap_or("overlay.exe");
   crate::depth::start(kit_dir.to_path_buf());

   let existing = crate::processes::snapshot(overlay).roblox.first().copied();

   #[cfg(windows)]
   {
      if let Some(pid) = existing {
         progress("collecting offsets from Roblox");
         collect(&host, kit_dir, pid, &entry, progress)?;
         progress("collected offsets");
         return Ok(describe(&local, Some(pid)));
      }

      let exe = crate::roblox::detect(&local)
         .client
         .ok_or("Roblox is not installed for this account, so there is nothing to boot.")?;

      progress("starting Roblox");
      let pid = boot_client(&exe, overlay)?;
      progress("Roblox started, collecting offsets");
      collect(&host, kit_dir, pid, &entry, progress)?;
      progress("collected offsets");
      return Ok(describe(&local, Some(pid)));
   }

   #[cfg(not(windows))]
   {
      let _ = (existing, progress);
      Err("collecting offsets only works on Windows".to_string())
   }
}

#[cfg(test)]
mod tests {
   use super::*;

   fn scratch(name: &str) -> PathBuf {
      let folder = std::env::temp_dir().join(format!("prismshade-offsets-test-{name}-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();
      folder
   }

   #[test]
   fn the_build_key_matches_the_injectors() {
      assert_eq!(build_key(0x9368000, 0x4f25c703), "4f25c703-9368000");
   }

   #[test]
   fn a_format_one_dump_is_outdated() {
      let folder = scratch("old");
      fs::write(folder.join("offsets.json"), r#"{"format":1,"client_size":"0x9368000"}"#).unwrap();
      assert_eq!(cached_route(&folder), Some((1, "0x0".to_string())));
      assert!(!(cached_route(&folder).is_some_and(|(format, forward)| format >= ROUTE_FORMAT && forward != "0x0")));
   }

   #[test]
   fn a_route_dump_is_current() {
      let folder = scratch("route");
      fs::write(
         folder.join("offsets.json"),
         r#"{"format":3,"om_forward_rva":"0x158950"}"#,
      )
      .unwrap();
      assert!(cached_route(&folder).is_some_and(|(format, forward)| format >= ROUTE_FORMAT && forward != "0x0"));
   }

   #[test]
   fn a_missing_entry_is_not_current() {
      let folder = scratch("missing");
      assert_eq!(cached_route(&folder), None);
   }

   fn write_pe(path: &Path, magic: u16, size: u32) {
      let mut bytes = vec![0u8; 0x40 + 84];
      bytes[0..2].copy_from_slice(b"MZ");
      bytes[0x3c..0x40].copy_from_slice(&0x40u32.to_le_bytes());
      bytes[0x40..0x44].copy_from_slice(b"PE\0\0");
      bytes[0x48..0x4c].copy_from_slice(&0x1234_5678u32.to_le_bytes());
      bytes[0x58..0x5a].copy_from_slice(&magic.to_le_bytes());
      bytes[0x90..0x94].copy_from_slice(&size.to_le_bytes());
      fs::write(path, bytes).unwrap();
   }

   #[test]
   fn only_a_64_bit_client_is_identified() {
      let folder = scratch("bits");
      let x64 = folder.join("x64.exe");
      write_pe(&x64, 0x20b, 0x9368000);
      assert_eq!(pe_identity(&x64), Some((0x9368000, 0x1234_5678)));
      let x86 = folder.join("x86.exe");
      write_pe(&x86, 0x10b, 0x1000);
      assert_eq!(pe_identity(&x86), None);
      let _ = fs::remove_dir_all(&folder);
   }
}
