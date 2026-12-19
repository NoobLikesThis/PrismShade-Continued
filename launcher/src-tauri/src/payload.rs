use std::fs;
use std::io::{Cursor, Read, Write};
use std::path::{Path, PathBuf};
use std::sync::Mutex;

// A single-file build: the kit's files are zipped inside the launcher's own image
// in a read-only `.pskit` PE section (with the older appended-trailer form still
// read as a fallback). Explorer shows one executable, the file still runs as
// itself, and the kit never sits on disk until this code puts it there.
//
// Legacy trailer fallback at the end of the image:
//
//     [zip payload][size as u64 little endian][b"PRISMSHADEKIT001"]
//
// Reading either form needs the path of the running executable, so it survives
// being copied, renamed, or installed by an installer that rewrites the outer file.

const MAGIC: &[u8; 16] = b"PRISMSHADEKIT001";

// The payload is ciphertext: "PSA1" | u16 version length | version | nonce | tag.
// The key is compiled in from the build's own key file, and the version is
// authenticated data, so a payload from another build does not authenticate.
const CONTAINER: [u8; 4] = *b"PSA1";
const NONCE_LEN: usize = 12;
const TAG_LEN: usize = 16;
const TRAILER: usize = 8 + MAGIC.len();
const MARKER: &str = ".payload";

fn own_image() -> Option<Vec<u8>> {
   let exe = std::env::current_exe().ok()?;
   fs::read(exe).ok()
}

// The key, baked in at build time. `None` in a build that shipped a plain zip.
fn payload_key() -> Option<[u8; 32]> {
   let hex = option_env!("PRISMSHADE_PAYLOAD_KEY")?;
   let bytes: Vec<u8> = (0..hex.len() / 2)
      .map(|at| u8::from_str_radix(&hex[at * 2..at * 2 + 2], 16))
      .collect::<Result<_, _>>()
      .ok()?;
   bytes.try_into().ok()
}

// Opens a PSA1 container. A blob that is not one is returned untouched, which keeps
// an unencrypted build working.
fn open_container(blob: Vec<u8>) -> Option<Vec<u8>> {
   if blob.len() < 6 + NONCE_LEN + TAG_LEN || blob[..4] != CONTAINER {
      return Some(blob);
   }

   use aes_gcm::aead::{Aead, KeyInit, Payload};
   use aes_gcm::{Aes256Gcm, Nonce};

   let length = u16::from_be_bytes([blob[4], blob[5]]) as usize;
   let version_end = 6 + length.checked_sub(0)?;
   if length == 0 || version_end + NONCE_LEN + TAG_LEN > blob.len() {
      return None;
   }

   let key = payload_key()?;
   let cipher = Aes256Gcm::new_from_slice(&key).ok()?;
   let aad = &blob[..version_end];
   let nonce = Nonce::from_slice(&blob[version_end..version_end + NONCE_LEN]);
   let body = &blob[version_end + NONCE_LEN..];

   cipher.decrypt(nonce, Payload { msg: body, aad }).ok()
}

// The kit's bytes: first from a `.pskit` section, then from a trailer.
//
// A section is what the shipped build uses. Bytes glued past the end of a PE are
// what droppers do, and several scanners say so; a read-only section named .pskit
// is what a program with a resource looks like. The trailer stays supported so an
// older build still finds its kit.
pub fn payload_bytes() -> Option<Vec<u8>> {
   let image = own_image()?;

   if let Some(bytes) = section_payload(&image) {
      return open_container(bytes);
   }

   trailer_payload(image).and_then(open_container)
}

// The `.pskit` section: virtual address, size, and the file offset the loader would
// map it from. Everything here is read from the image's own section table.
fn section_payload(image: &[u8]) -> Option<Vec<u8>> {
   if image.len() < 0x40 || &image[0..2] != b"MZ" {
      return None;
   }

   let pe = u32(image, 0x3C) as usize;
   if pe + 24 > image.len() || &image[pe..pe + 4] != b"PE\0\0" {
      return None;
   }

   let sections = u16(image, pe + 6) as usize;
   let optional_size = u16(image, pe + 20) as usize;
   let first = pe + 24 + optional_size;

   for index in 0..sections {
      let at = first + index * 40;
      if at + 40 > image.len() {
         return None;
      }
      if &image[at..at + 8] != b".pskit\0\0" {
         continue;
      }

      let virtual_size = u32(image, at + 8) as usize;
      let raw_pointer = u32(image, at + 20) as usize;
      if virtual_size == 0 || raw_pointer + virtual_size > image.len() {
         return None;
      }

      return Some(image[raw_pointer..raw_pointer + virtual_size].to_vec());
   }

   None
}

fn u16(bytes: &[u8], at: usize) -> u16 {
   u16::from_le_bytes([bytes[at], bytes[at + 1]])
}

fn u32(bytes: &[u8], at: usize) -> u32 {
   u32::from_le_bytes([bytes[at], bytes[at + 1], bytes[at + 2], bytes[at + 3]])
}

fn trailer_payload(image: Vec<u8>) -> Option<Vec<u8>> {
   if image.len() <= TRAILER {
      return None;
   }
   if &image[image.len() - MAGIC.len()..] != MAGIC {
      return None;
   }

   let size_at = image.len() - TRAILER;
   let size = u64::from_le_bytes(image[size_at..size_at + 8].try_into().ok()?) as usize;
   if size == 0 || size > size_at {
      return None;
   }

   Some(image[size_at - size..size_at].to_vec())
}

pub(crate) fn target_folder() -> Option<PathBuf> {
   let base = std::env::var_os("LOCALAPPDATA").map(PathBuf::from)?;
   Some(base.join("PrismShade").join("kit"))
}

// Presets and the engine ini live in the kit, and the kit is deleted on exit. The
// look is the one thing in there a person made, so it is copied out first and put
// back after the next extraction.
fn preset_store() -> Option<PathBuf> {
   let base = std::env::var_os("LOCALAPPDATA").map(PathBuf::from)?;
   Some(base.join("PrismShade").join("presets"))
}

// These are written by the payload and the launcher for each build and session.
// Keeping or restoring an old copy would override the new build's settings (for
// example, an old SkipLoadingDisabledEffects=0 coming back).
fn is_generated_config(name: &str) -> bool {
   ["prismshadeengine.ini", "prismshadeengine2.ini", "session.ini"]
      .iter()
      .any(|generated| name.eq_ignore_ascii_case(generated))
}

fn key_value<'a>(line: &'a str, key: &str) -> Option<&'a str> {
   let bytes = line.as_bytes();
   let key = key.as_bytes();
   if bytes.len() >= key.len() && bytes[..key.len()].eq_ignore_ascii_case(key) {
      Some(&line[key.len()..])
   } else {
      None
   }
}

fn preset_path_value(text: &str) -> Option<String> {
   for line in text.lines() {
      let trimmed = line.trim();
      if let Some(rest) = key_value(trimmed, "presetpath=") {
         let value = rest.trim().trim_matches('"').replace('/', "\\");
         let name = value.rsplit('\\').next().unwrap_or("").trim();
         if !name.is_empty() && name.to_ascii_lowercase().ends_with(".ini") {
            return Some(name.to_string());
         }
      }
   }
   None
}

fn preferred_preset(store: &Path) -> Option<String> {
   if let Ok(text) = fs::read_to_string(store.join("preset-path.txt")) {
      let value = text.trim().replace('/', "\\");
      let name = value.rsplit('\\').next().unwrap_or("").trim();
      if !name.is_empty() && name.to_ascii_lowercase().ends_with(".ini") {
         return Some(name.to_string());
      }
   }
   // Stores written before preset-path.txt still carry the last PrismShadeEngine.ini;
   // read only its PresetPath value, never the rest of the file.
   fs::read_to_string(store.join("PrismShadeEngine.ini")).ok().and_then(|text| preset_path_value(&text))
}

fn preset_effect_files(path: &Path) -> Vec<String> {
   let Ok(text) = fs::read_to_string(path) else { return Vec::new(); };
   for line in text.lines() {
      let trimmed = line.trim();
      if let Some(rest) = key_value(trimmed, "techniques=") {
         return rest.split(',')
            .filter_map(|entry| entry.rsplit_once('@').map(|(_, file)| file.trim().to_string()))
            .filter(|file| !file.is_empty())
            .collect();
      }
   }
   Vec::new()
}

fn kit_effect_files(folder: &Path) -> std::collections::HashSet<String> {
   fn walk(dir: &Path, out: &mut std::collections::HashSet<String>) {
      let Ok(entries) = fs::read_dir(dir) else { return; };
      for entry in entries.flatten() {
         let path = entry.path();
         if path.is_dir() {
            walk(&path, out);
         } else if let Some(name) = path.file_name().and_then(|value| value.to_str()) {
            if name.to_ascii_lowercase().ends_with(".fx") {
               out.insert(name.to_ascii_lowercase());
            }
         }
      }
   }
   let mut out = std::collections::HashSet::new();
   walk(&folder.join("prismshade-shaders").join("Shaders"), &mut out);
   out
}

fn preset_usable(folder: &Path, available: &std::collections::HashSet<String>, name: &str) -> bool {
   let path = folder.join(name);
   if !path.is_file() {
      return false;
   }
   let required = preset_effect_files(&path);
   required.is_empty() || required.iter().all(|file| {
      let normalized = file.replace('\\', "/");
      let base = normalized.rsplit('/').next().unwrap_or("").to_ascii_lowercase();
      available.contains(&base)
   })
}

fn keep_presets_in(folder: &Path, store: &Path) {
   let Ok(entries) = fs::read_dir(folder) else { return };
   for entry in entries.flatten() {
      let path = entry.path();
      if path.extension().and_then(|value| value.to_str()) != Some("ini") {
         continue;
      }
      let Some(name) = path.file_name().and_then(|value| value.to_str()) else { continue };
      if let Ok(text) = fs::read_to_string(&path) {
         if name.eq_ignore_ascii_case("PrismShadeEngine.ini") {
            if let Some(preset) = preset_path_value(&text) {
               let _ = fs::write(store.join("preset-path.txt"), format!("{preset}\n"));
            }
         }
      }
      if is_generated_config(name) {
         continue;
      }
      let _ = fs::copy(&path, store.join(name));
   }
}

fn restore_presets_in(store: &Path, folder: &Path) {
   let Ok(entries) = fs::read_dir(store) else { return };
   for entry in entries.flatten() {
      let path = entry.path();
      let Some(name) = path.file_name().and_then(|value| value.to_str()) else { continue };
      if is_generated_config(name) {
         continue;
      }
      let _ = fs::copy(&path, folder.join(name));
   }
}

fn keep_presets(folder: &Path) {
   let Some(store) = preset_store() else { return };
   let _ = fs::create_dir_all(&store);
   keep_presets_in(folder, &store);
}

fn restore_presets(folder: &Path) {
   let Some(store) = preset_store() else { return };
   restore_presets_in(&store, folder);
}

// The kit only exists while the app runs. Called on the way out, after the
// controller and overlay have stopped, so the binaries are not left in a folder
// for anyone to open; the encrypted payload inside the executable is the only
// at-rest copy.
pub fn discard() -> bool {
   let Some(folder) = target_folder() else { return false };
   if !folder.is_dir() {
      return true;
   }
   keep_presets(&folder);
   let _ = fs::remove_dir_all(&folder);
   if !folder.exists() {
      return true;
   }
   // The overlay's process can hold a file for a moment after the stop is sent;
   // one bounded retry removes the rest rather than leaving binaries behind.
   std::thread::sleep(std::time::Duration::from_millis(250));
   let _ = fs::remove_dir_all(&folder);
   !folder.exists()
}

// Zip entries are data: a name with a drive, an absolute path or a `..` in it is a
// refused order, not a file to write outside the folder we own.
fn safe_relative(name: &Path) -> Option<PathBuf> {
   let mut out = PathBuf::new();

   for part in name.components() {
      match part {
         std::path::Component::Normal(segment) => out.push(segment),
         std::path::Component::CurDir => {}
         _ => return None,
      }
   }

   (!out.as_os_str().is_empty()).then_some(out)
}

fn kit_files_intact(folder: &Path) -> bool {
   let has_overlay = folder.join("eurotrucks2.exe").is_file() || folder.join("overlay.exe").is_file();
   folder.join("injector.exe").is_file()
      && has_overlay
      && folder.join("PrismShade.addon").is_file()
      && folder.join("PrismShadeEngine.dll").is_file()
      && folder.join("dxgi.dll").is_file()
}

fn log_extract_error(message: &str) {
   if let Some(base) = std::env::var_os("LOCALAPPDATA").map(PathBuf::from) {
      let dir = base.join("PrismShade");
      let _ = fs::create_dir_all(&dir);
      let _ = fs::write(dir.join("extract-error.log"), format!("{message}\n"));
   }
}

// Unpacks the payload. Returns the folder holding the kit, or None when this image
// has no payload at all (a normal folder install, which is the development shape).
// Unlike a OnceLock, a transient extraction failure is never cached permanently,
// and if any required kit file goes missing later, the next call heals it.
pub fn kit() -> Option<PathBuf> {
   static EXTRACTED: Mutex<Option<PathBuf>> = Mutex::new(None);

   let mut guard = EXTRACTED.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
   if let Some(existing) = guard.as_ref() {
      if kit_files_intact(existing) {
         return Some(existing.clone());
      }
      *guard = None;
   }

   let bytes = Wiped(payload_bytes()?);
   let folder = target_folder()?;
   let stamp = folder.join(MARKER);

   // Identity of the payload: its length plus a hash of the first and last
   // 64 KB. Size alone was enough until two builds came out the same length,
   // and a stale kit is exactly the failure this marker exists to prevent.
   let wanted = format!("{}-{:016x}", bytes.len(), payload_signature(&bytes));
   if kit_files_intact(&folder)
      && fs::read_to_string(&stamp).map(|mark| mark.trim() == wanted).unwrap_or(false)
   {
      *guard = Some(folder.clone());
      return Some(folder);
   }

   let mut last_error = String::new();
   for attempt in 0..4u8 {
      if attempt > 0 {
         std::thread::sleep(std::time::Duration::from_millis(250 * u64::from(attempt)));
      }
      let _ = fs::remove_dir_all(&folder);
      if let Err(error) = fs::create_dir_all(&folder) {
         last_error = format!("create_dir_all failed: {error}");
         continue;
      }

      // Unpacked, and the plaintext buffer is wiped by `Wiped` however this
      // returns. The extracted files are the only copy that outlives the call,
      // because the engine loads them from disk.
      match extract(&bytes, &folder) {
         Ok(()) if kit_files_intact(&folder) => {
            let _ = fs::write(&stamp, &wanted);
            adopt_user_effects(&bytes, &folder);
            configure_engine_config(&folder);
            *guard = Some(folder.clone());
            return Some(folder);
         }
         Ok(()) => {
            last_error = "extraction completed but required kit files are missing".to_string();
         }
         Err(error) => {
            last_error = error;
         }
      }
   }

   log_extract_error(&last_error);
   None
}

// The engine keeps its preprocessed shader cache and its log inside the kit, and the
// kit is temporary now. The cache is pointed at the profile so a launch does not
// redo it, and effects the preset does not use are not compiled at all - the
// library is hundreds of files, the look is a handful.
//
// The search paths stay inside the kit: user effects are visible through the
// controller's hard-link mirror at `prismshade-shaders\Shaders\User` and
// `prismshade-shaders\Textures\User`. One unquoted path per key - the engine
// rejects a quoted semicolon-separated two-entry value with error 123.
fn configure_engine_ini(text: &str, cache: &Path) -> String {
   let mut lines: Vec<String> = text.lines().map(str::to_string).collect();
   let insert_after_general = |lines: &mut Vec<String>, value: String| {
      if let Some(at) = lines.iter().position(|line| line.trim().eq_ignore_ascii_case("[GENERAL]")) {
         lines.insert(at + 1, value);
      } else {
         lines.insert(0, "[GENERAL]".to_string());
         lines.insert(1, value);
      }
   };

   for (key, replacement) in [
      ("intermediatecachepath=", format!("IntermediateCachePath={}", cache.display())),
      ("skiploadingdisabledeffects=", "SkipLoadingDisabledEffects=1".to_string()),
      ("effectsearchpaths=", "EffectSearchPaths=.\\prismshade-shaders\\Shaders\\**".to_string()),
      ("texturesearchpaths=", "TextureSearchPaths=.\\prismshade-shaders\\Textures\\**".to_string()),
   ] {
      let mut found = false;
      for line in &mut lines {
         if line.trim_start().to_ascii_lowercase().starts_with(key) {
            *line = replacement.clone();
            found = true;
         }
      }
      if !found {
         insert_after_general(&mut lines, replacement);
      }
   }

   lines.join("\r\n")
}

fn configure_preset_path(text: &str, folder: &Path, store: &Path) -> String {
   let mut lines: Vec<String> = text.lines().map(str::to_string).collect();
   let current = preset_path_value(text);
   let available = kit_effect_files(folder);
   // An upgraded install can still point at a preset from the old shader set;
   // its enabled effects are not in this kit, so loading it shows no effects.
   // Keep such presets on disk, but start on the bundled working preset instead.
   let chosen = preferred_preset(store)
      .filter(|name| preset_usable(folder, &available, name))
      .or_else(|| current.filter(|name| preset_usable(folder, &available, name)))
      .unwrap_or_else(|| "PrismShadePreset.ini".to_string());
   let replacement = format!("PresetPath=.\\{chosen}");
   let mut found = false;
   for line in &mut lines {
      let trimmed = line.trim();
      if key_value(trimmed, "presetpath=").is_some() {
         *line = replacement.clone();
         found = true;
      }
   }
   if !found {
      if let Some(at) = lines.iter().position(|line| line.trim().eq_ignore_ascii_case("[GENERAL]")) {
         lines.insert(at + 1, replacement);
      } else {
         lines.insert(0, "[GENERAL]".to_string());
         lines.insert(1, replacement);
      }
   }
   lines.join("\r\n")
}

fn configure_engine_config(folder: &Path) {
   let Some(base) = std::env::var_os("LOCALAPPDATA").map(PathBuf::from) else { return };
   let cache = base.join("PrismShade").join("prismshade-cache");
   let _ = fs::create_dir_all(&cache);
   let ini = folder.join("PrismShadeEngine.ini");
   let Ok(text) = fs::read_to_string(&ini) else { return };
   let store = base.join("PrismShade").join("presets");
   let updated = configure_preset_path(&configure_engine_ini(&text, &cache), folder, &store);
   if updated != text {
      let _ = fs::write(&ini, updated);
   }
}

// Writes the payload's files into a folder of the caller's choosing. The window
// never uses this; it is the escape hatch for a person who wants the kit loose, and
// the build's own smoke test.
pub fn extract_to(folder: &Path) -> Result<(), String> {
   let bytes = payload_bytes().ok_or("this build carries no kit")?;
   fs::create_dir_all(folder).map_err(|error| error.to_string())?;
   extract(&bytes, folder)
}

// FNV-1a over the head and tail of the payload, plus its length. Cheap enough to
// run on every start, and a different build changes it.
fn payload_signature(bytes: &[u8]) -> u64 {
   const WINDOW: usize = 64 * 1024;
   let mut hash: u64 = 0xcbf2_9ce4_8422_2325;

   let mut eat = |slice: &[u8]| {
      for byte in slice {
         hash ^= u64::from(*byte);
         hash = hash.wrapping_mul(0x0100_0000_01b3);
      }
   };

   eat(&bytes[..bytes.len().min(WINDOW)]);
   let tail = bytes.len().saturating_sub(WINDOW);
   eat(&bytes[tail..]);

   hash
}

// A buffer that wipes itself. The decrypted kit exists for the length of the
// extraction call and is overwritten on every path out of it, including an error.
struct Wiped(Vec<u8>);

impl Drop for Wiped {
   fn drop(&mut self) {
      for byte in self.0.iter_mut() {
         *byte = 0;
      }
   }
}

impl std::ops::Deref for Wiped {
   type Target = [u8];

   fn deref(&self) -> &Self::Target {
      &self.0
   }
}

// Anything in an old kit's library that the payload did not put there is someone's own
// effect: it is moved out to `%LOCALAPPDATA%\PrismShade\user-effects`, which no update,
// uninstall or reinstall touches.
//
// Two places are read. The kit itself, for the development shape where the library is a
// folder. And `pending-effects`, where the installer stages the old kit's library before
// it deletes the kit: on an upgrade that wipe runs before this process exists, so the
// staged copy is the only way the person's files survive it.
fn adopt_user_effects(bytes: &[u8], kit: &Path) {
   let Ok(mut archive) = zip::ZipArchive::new(Cursor::new(bytes)) else {
      return;
   };

   let mut shipped: std::collections::HashSet<String> = std::collections::HashSet::new();
   for index in 0..archive.len() {
      let Ok(entry) = archive.by_index(index) else {
         continue;
      };
      if let Some(name) = entry.enclosed_name() {
         if let Some(file) = name.file_name() {
            shipped.insert(file.to_string_lossy().to_ascii_lowercase());
         }
      }
   }

   let Some(profile) = std::env::var_os("LOCALAPPDATA").map(std::path::PathBuf::from) else {
      return;
   };
   let keep = profile.join("PrismShade").join("user-effects");
   let pending = profile.join("PrismShade").join("pending-effects");

   for root in [kit.join("prismshade-shaders"), pending.clone()] {
      harvest(&shipped, &root, &keep);
   }

   // Whatever was staged has been adopted; a copy left behind would be re-read forever.
   let _ = fs::remove_dir_all(&pending);

   discard_mirror_copies(&keep);
}

// One build shipped with the mirror inside the kit, and the upgrade adopted it as if
// it were the person's own: `Shaders/User` and `Textures/User` became a second copy of
// the whole library. A mirror folder is removed only when every file under it already
// exists beside it; a unique file is left where it is.
fn discard_mirror_copies(keep: &Path) {
   for (mirror, original) in [
      (keep.join("Shaders").join("User"), keep.join("Shaders")),
      (keep.join("Textures").join("User"), keep.join("Textures")),
   ] {
      if !mirror.is_dir() {
         continue;
      }

      let mut unique = false;
      let mut stack = vec![mirror.clone()];
      while let Some(directory) = stack.pop() {
         let Ok(entries) = fs::read_dir(&directory) else {
            unique = true;
            break;
         };
         for entry in entries.filter_map(Result::ok) {
            let path = entry.path();
            let Ok(kind) = entry.file_type() else {
               unique = true;
               break;
            };
            if kind.is_dir() {
               stack.push(path);
               continue;
            }
            if !kind.is_file() {
               continue;
            }
            let Ok(relative) = path.strip_prefix(&mirror) else {
               unique = true;
               break;
            };
            if !original.join(relative).is_file() {
               unique = true;
               break;
            }
         }
         if unique {
            break;
         }
      }

      if !unique {
         let _ = fs::remove_dir_all(&mirror);
      }
   }
}

// The same carry-across, for a caller that extracted the kit itself. The pending
// folder is what the installer stages before it deletes an old kit, and reading it here
// means an upgrade can be completed without starting the window first.
pub fn adopt_pending() -> Result<(), String> {
   let Some(bytes) = payload_bytes() else {
      return Ok(());
   };
   let Some(folder) = target_folder() else {
      return Ok(());
   };
   adopt_user_effects(&bytes, &folder);
   Ok(())
}

// Walks one library root and moves every file the payload did not ship into the
// person's folder, keeping its relative place: `Shaders/Community/x.fx` arrives as
// `user-effects/Shaders/Community/x.fx`, which is the layout the installer writes.
fn harvest(shipped: &std::collections::HashSet<String>, root: &Path, keep: &Path) {
   let mut stack = vec![root.to_path_buf()];
   while let Some(directory) = stack.pop() {
      let Ok(entries) = fs::read_dir(&directory) else {
         continue;
      };
      for entry in entries.filter_map(Result::ok) {
         let path = entry.path();
         let Ok(kind) = entry.file_type() else {
            continue;
         };
         if kind.is_dir() {
            stack.push(path);
            continue;
         }
         if !kind.is_file() {
            continue;
         }

         let name = path.file_name().map(|value| value.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();
         if shipped.contains(&name) {
            continue;
         }

         let Ok(relative) = path.strip_prefix(root) else {
            continue;
         };

         // The controller's own mirror lives inside the kit. It is not someone's work:
         // adopting it doubled the library on every upgrade, and the next session
         // mirrored it again, one folder deeper each time.
         let layout = relative.to_string_lossy().replace('\\', "/").to_ascii_lowercase();
         if layout.starts_with("shaders/user/") || layout.starts_with("shaders/imported/")
            || layout.starts_with("textures/user/") {
            continue;
         }

         let target = keep.join(relative);
         if target.exists() {
            continue;
         }
         if let Some(parent) = target.parent() {
            if fs::create_dir_all(parent).is_err() {
               continue;
            }
         }
         let _ = fs::rename(&path, &target);
      }
   }
}

fn extract(bytes: &[u8], folder: &Path) -> Result<(), String> {
   let mut archive = zip::ZipArchive::new(Cursor::new(bytes)).map_err(|error| error.to_string())?;

   for index in 0..archive.len() {
      let mut entry = archive.by_index(index).map_err(|error| error.to_string())?;
      let Some(relative) = entry.enclosed_name().and_then(|name| safe_relative(&name)) else {
         continue;
      };
      let destination = folder.join(relative);

      if entry.is_dir() {
         fs::create_dir_all(&destination).map_err(|error| error.to_string())?;
         continue;
      }

      if let Some(parent) = destination.parent() {
         fs::create_dir_all(parent).map_err(|error| error.to_string())?;
      }

      let mut file = fs::File::create(&destination).map_err(|error| error.to_string())?;
      let mut buffer = [0u8; 64 * 1024];
      loop {
         let read = entry.read(&mut buffer).map_err(|error| error.to_string())?;
         if read == 0 {
            break;
         }
         file.write_all(&buffer[..read]).map_err(|error| error.to_string())?;
      }
   }

   // The person's look comes back over the shipped defaults; the kit itself does
   // not outlive the session that extracted it.
   restore_presets(folder);
   Ok(())
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn tar_names_cannot_escape_the_folder() {
      assert_eq!(safe_relative(Path::new("injector.exe")), Some(PathBuf::from("injector.exe")));
      assert_eq!(safe_relative(Path::new("shaders/x.fx")), Some(PathBuf::from("shaders/x.fx")));
      assert_eq!(safe_relative(Path::new("../escape.exe")), None);
      assert_eq!(safe_relative(Path::new("C:/windows/system32/x.dll")), None);
      assert_eq!(safe_relative(Path::new("/rooted")), None);
      assert_eq!(safe_relative(Path::new("")), None);
   }

   #[test]
   fn harvest_moves_only_what_the_payload_did_not_ship_and_keeps_the_layout() {
      let base = std::env::temp_dir().join(format!("prismshade-harvest-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let from = base.join("pending-effects");
      let keep = base.join("user-effects");
      fs::create_dir_all(from.join("Shaders/Community/example")).unwrap();
      fs::create_dir_all(from.join("Textures/example")).unwrap();
      fs::write(from.join("Shaders/PrismShadeColor.fx"), "shipped effect").unwrap();
      fs::write(from.join("Shaders/Community/example/Custom.fx"), "the person's own").unwrap();
      fs::write(from.join("Textures/example/lut.png"), "texture").unwrap();
      fs::write(from.join("licence.txt"), "not an effect, still theirs").unwrap();
      // The controller's mirror is not someone's work and must stay out of the
      // person's folder; adopting it doubled the library on every upgrade.
      fs::create_dir_all(from.join("Shaders/User/Community/example")).unwrap();
      fs::create_dir_all(from.join("Shaders/Imported")).unwrap();
      fs::create_dir_all(from.join("Textures/User/example")).unwrap();
      fs::write(from.join("Shaders/User/Community/example/Custom.fx"), "mirror").unwrap();
      fs::write(from.join("Shaders/Imported/Loose.fx"), "mirror").unwrap();
      fs::write(from.join("Textures/User/example/lut.png"), "mirror").unwrap();

      let shipped: std::collections::HashSet<String> =
         ["prismshadecolor.fx".to_string()].into_iter().collect();
      harvest(&shipped, &from, &keep);

      assert!(keep.join("Shaders/Community/example/Custom.fx").is_file());
      assert!(keep.join("Textures/example/lut.png").is_file());
      assert!(keep.join("licence.txt").is_file());
      assert!(!keep.join("Shaders/PrismShadeColor.fx").exists());
      assert!(!from.join("Shaders/Community/example/Custom.fx").exists());
      assert!(!keep.join("Shaders/User").exists());
      assert!(!keep.join("Shaders/Imported").exists());
      assert!(!keep.join("Textures/User").exists());
      assert!(from.join("Shaders/User/Community/example/Custom.fx").is_file());
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn a_mirror_copy_is_discarded_but_a_unique_file_in_it_is_kept() {
      let base = std::env::temp_dir().join(format!("prismshade-mirror-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let keep = base.join("user-effects");

      // A mirror: every file has an original beside it.
      fs::create_dir_all(keep.join("Shaders/Community/example")).unwrap();
      fs::create_dir_all(keep.join("Shaders/User/Community/example")).unwrap();
      fs::write(keep.join("Shaders/Community/example/Custom.fx"), "original").unwrap();
      fs::write(keep.join("Shaders/User/Community/example/Custom.fx"), "original").unwrap();

      // A folder with one file that exists nowhere else: not a mirror.
      fs::create_dir_all(keep.join("Textures/User/example")).unwrap();
      fs::write(keep.join("Textures/User/example/only-here.png"), "unique").unwrap();

      discard_mirror_copies(&keep);

      assert!(!keep.join("Shaders/User").exists());
      assert!(keep.join("Textures/User/example/only-here.png").is_file());
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn an_image_without_a_payload_says_so() {
      // The test binary itself is a normal PE: no trailer, so no kit.
      assert!(payload_bytes().is_none());
   }

   #[test]
   fn engine_ini_gets_single_unquoted_search_paths() {
      let cache = Path::new(r"C:\Users\test\AppData\Local\PrismShade\prismshade-cache");
      let text = "[GENERAL]\nEffectSearchPaths=\".\\prismshade-shaders\\Shaders\\**\";\"C:\\old\\user-effects\\Shaders\\**\"\nTextureSearchPaths=\".\\prismshade-shaders\\Textures\\**\";\"C:\\old\\user-effects\\Textures\\**\"\nIntermediateCachePath=C:\\old\\cache\nSkipLoadingDisabledEffects=0\n";
      let updated = configure_engine_ini(text, cache);
      let lines: Vec<&str> = updated.lines().collect();

      assert!(lines.contains(&r"EffectSearchPaths=.\prismshade-shaders\Shaders\**"));
      assert!(lines.contains(&r"TextureSearchPaths=.\prismshade-shaders\Textures\**"));
      assert!(lines.contains(&r"IntermediateCachePath=C:\Users\test\AppData\Local\PrismShade\prismshade-cache"));
      assert!(lines.contains(&"SkipLoadingDisabledEffects=1"));
      for line in lines.iter().filter(|line| line.starts_with("EffectSearchPaths=") || line.starts_with("TextureSearchPaths=")) {
         assert!(!line.contains('"'), "{line}");
         assert!(!line.contains(';'), "{line}");
      }
      assert_eq!(configure_engine_ini(&updated, cache), updated);
   }

   #[test]
   fn engine_ini_adds_missing_keys_after_general() {
      let cache = Path::new(r"C:\cache");
      let updated = configure_engine_ini("[GENERAL]\nOther=1\n", cache);
      let lines: Vec<&str> = updated.lines().collect();

      assert!(lines.contains(&r"EffectSearchPaths=.\prismshade-shaders\Shaders\**"));
      assert!(lines.contains(&r"TextureSearchPaths=.\prismshade-shaders\Textures\**"));
      assert!(lines.contains(&"IntermediateCachePath=C:\\cache"));
      assert!(lines.contains(&"SkipLoadingDisabledEffects=1"));
      assert_eq!(lines.iter().filter(|line| line.starts_with("EffectSearchPaths=")).count(), 1);
      assert_eq!(configure_engine_ini(&updated, cache), updated);
   }

   #[test]
   fn generated_configs_are_never_kept_or_restored() {
      let base = std::env::temp_dir().join(format!("prismshade-presets-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let kit = base.join("kit");
      let store = base.join("store");
      fs::create_dir_all(&kit).unwrap();
      fs::create_dir_all(&store).unwrap();

      for name in ["PrismShadeEngine.ini", "PrismShadeEngine2.ini", "Session.ini", "PrismShadePreset.ini", "PrismShade.ini", "reference-1.ini", "mine.ini"] {
         fs::write(kit.join(name), format!("kit {name}")).unwrap();
      }
      fs::write(kit.join("Shaders.fx"), "not a preset").unwrap();
      keep_presets_in(&kit, &store);

      assert!(!store.join("PrismShadeEngine.ini").exists());
      assert!(!store.join("PrismShadeEngine2.ini").exists());
      assert!(!store.join("Session.ini").exists());
      assert!(!store.join("Shaders.fx").exists());
      for name in ["PrismShadePreset.ini", "PrismShade.ini", "reference-1.ini", "mine.ini"] {
         assert!(store.join(name).is_file(), "{name}");
      }

      // A store left by an older build can still hold the generated configs;
      // restore ignores them and leaves the fresh payload files alone.
      fs::write(store.join("PrismShadeEngine.ini"), "old config").unwrap();
      fs::write(store.join("session.ini"), "old session").unwrap();
      fs::write(store.join("PRISMSHADEENGINE2.INI"), "old config 2").unwrap();
      let fresh = base.join("fresh");
      fs::create_dir_all(&fresh).unwrap();
      fs::write(fresh.join("PrismShadeEngine.ini"), "new config").unwrap();
      fs::write(fresh.join("Session.ini"), "new session").unwrap();
      restore_presets_in(&store, &fresh);

      assert_eq!(fs::read_to_string(fresh.join("PrismShadeEngine.ini")).unwrap(), "new config");
      assert_eq!(fs::read_to_string(fresh.join("Session.ini")).unwrap(), "new session");
      assert!(!fresh.join("PrismShadeEngine2.ini").exists());
      assert!(!fresh.join("PRISMSHADEENGINE2.INI").exists());
      assert_eq!(fs::read_to_string(fresh.join("PrismShadePreset.ini")).unwrap(), "kit PrismShadePreset.ini");
      let _ = fs::remove_dir_all(&base);
   }
}
