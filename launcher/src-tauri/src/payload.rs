use std::fs;
use std::io::{Cursor, Read, Write};
use std::path::{Path, PathBuf};
use std::sync::Mutex;

use sha2::{Digest, Sha256};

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
   let version_end = 6 + length;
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

// In-game menu preferences (DLSS/FSR upscale mode, FrameGen multiplier/under-UI,
// Ray Tracing toggles, Over-UI, theme, keybinds) live at the PrismShade profile
// root, outside the ephemeral kit and outside the shader presets folder so they
// are never lost on exit or rebuild and never shadowed by a stale presets copy.
fn menu_prefs_store() -> Option<PathBuf> {
   let base = std::env::var_os("LOCALAPPDATA").map(PathBuf::from)?;
   Some(base.join("PrismShade").join("PrismShade.ini"))
}

fn user_effects_store() -> Option<PathBuf> {
   let base = std::env::var_os("LOCALAPPDATA").map(PathBuf::from)?;
   Some(base.join("PrismShade").join("user-effects"))
}

fn is_menu_prefs(name: &str) -> bool {
   name.eq_ignore_ascii_case("prismshade.ini")
}

// These are written by the payload and the launcher for each build and session.
// Keeping or restoring an old copy would override the new build's settings (for
// example, an old SkipLoadingDisabledEffects=0 coming back).
pub(crate) fn is_generated_config(name: &str) -> bool {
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

fn kit_effect_files_with_user(folder: &Path, user_effects: Option<&Path>) -> std::collections::HashSet<String> {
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
   // Community and imported shaders live under %LOCALAPPDATA%\PrismShade\user-effects
   // and are mirrored into kit\prismshade-shaders\Shaders\User by the controller
   // after extraction; include them here so presets using community shaders are
   // recognized as usable right after a fresh extract or rebuild.
   if let Some(user_dir) = user_effects {
      walk(user_dir, &mut out);
   }
   out
}

// Presets carried across an update live in their own folder inside the kit: the
// kit root also holds the executables and libraries, and a person's file is not
// allowed to land on one of those by name.
fn presets_folder(folder: &Path) -> PathBuf {
   folder.join("presets")
}

fn preset_file(folder: &Path, name: &str) -> Option<PathBuf> {
   // The restored copy of a preset from the store is the person's current look;
   // the bundled default of the same name in the kit root must not shadow it.
   [presets_folder(folder).join(name), folder.join(name)]
      .into_iter()
      .find(|path| path.is_file())
}

fn preset_usable(folder: &Path, available: &std::collections::HashSet<String>, name: &str) -> bool {
   let Some(path) = preset_file(folder, name) else {
      return false;
   };
   let required = preset_effect_files(&path);
   // Keep the user's chosen preset whenever it has no required effects or at least
   // one of its enabled effects is installed; only fall back to the bundled
   // default when none of its effects exist at all.
   required.is_empty() || required.iter().any(|file| {
      let normalized = file.replace('\\', "/");
      let base = normalized.rsplit('/').next().unwrap_or("").to_ascii_lowercase();
      available.contains(&base)
   })
}

fn keep_presets_in(folder: &Path, store: &Path) {
   let Ok(entries) = fs::read_dir(folder) else { return };
   for entry in entries.flatten() {
      let path = entry.path();
      let Some(name) = path.file_name().and_then(|value| value.to_str()) else { continue };
      if !path.extension().and_then(|value| value.to_str()).is_some_and(|extension| extension.eq_ignore_ascii_case("ini")) {
         continue;
      }
      if let Ok(text) = fs::read_to_string(&path) {
         if name.eq_ignore_ascii_case("PrismShadeEngine.ini") {
            if let Some(preset) = preset_path_value(&text) {
               let _ = fs::write(store.join("preset-path.txt"), format!("{preset}\n"));
            }
         }
      }
      if is_generated_config(name) || is_menu_prefs(name) {
         continue;
      }
      let _ = fs::copy(&path, store.join(name));
   }
}

fn keep_menu_prefs_in(folder: &Path, menu_prefs: &Path) {
   let source = folder.join("PrismShade.ini");
   let Ok(source_meta) = fs::symlink_metadata(&source) else { return };
   if !source_meta.is_file() {
      return;
   }
   // If the in-game menu already wrote a newer copy directly to the persistent
   // profile path, do not overwrite it with an older kit copy.
   if let Ok(dest_meta) = fs::symlink_metadata(menu_prefs) {
      if dest_meta.is_file() {
         if let (Ok(src_time), Ok(dst_time)) = (source_meta.modified(), dest_meta.modified()) {
            if src_time <= dst_time {
               return;
            }
         }
      }
   }
   if let Some(parent) = menu_prefs.parent() {
      let _ = fs::create_dir_all(parent);
   }
   let _ = fs::copy(&source, menu_prefs);
}

fn restore_menu_prefs_in(menu_prefs: &Path, legacy_store: &Path, folder: &Path, fallback_bytes: Option<&[u8]>) {
   let dest = folder.join("PrismShade.ini");
   if let Ok(meta) = fs::symlink_metadata(menu_prefs) {
      if meta.is_file() {
         let _ = fs::copy(menu_prefs, &dest);
         return;
      }
   }
   if let Some(bytes) = fallback_bytes {
      if let Some(parent) = menu_prefs.parent() {
         let _ = fs::create_dir_all(parent);
      }
      let _ = fs::write(menu_prefs, bytes);
      let _ = fs::write(&dest, bytes);
      return;
   }
   let legacy = legacy_store.join("PrismShade.ini");
   if let Ok(meta) = fs::symlink_metadata(&legacy) {
      if meta.is_file() {
         if let Some(parent) = menu_prefs.parent() {
            let _ = fs::create_dir_all(parent);
         }
         let _ = fs::copy(&legacy, menu_prefs);
         let _ = fs::copy(&legacy, &dest);
      }
   }
}

// Only presets come back, and only into their own folder: the store is a
// user-writable directory, so an entry named dxgi.dll or injector.exe must never
// be copied over a kit binary that the elevated launcher loads next.
fn restore_presets_in(store: &Path, folder: &Path) {
   let Ok(entries) = fs::read_dir(store) else { return };
   for entry in entries.flatten() {
      let path = entry.path();
      let Some(name) = path.file_name().and_then(|value| value.to_str()) else { continue };
      if !name.to_ascii_lowercase().ends_with(".ini") || is_generated_config(name) || is_menu_prefs(name) {
         continue;
      }
      // symlink_metadata, not is_file(): a link in the store would be followed
      // to whatever it points at and copied into the kit.
      let Ok(kind) = fs::symlink_metadata(&path) else { continue };
      if !kind.is_file() {
         continue;
      }
      let presets = presets_folder(folder);
      if fs::create_dir_all(&presets).is_err() {
         continue;
      }
      let _ = fs::copy(&path, presets.join(name));
   }
}

fn keep_presets(folder: &Path) {
   if let Some(menu_prefs) = menu_prefs_store() {
      keep_menu_prefs_in(folder, &menu_prefs);
   }
   let Some(store) = preset_store() else { return };
   let _ = fs::create_dir_all(&store);
   keep_presets_in(folder, &store);
   // A preset restored last session and edited in place lives in the presets
   // folder now, so it is read back from there too or the edit is lost.
   keep_presets_in(&presets_folder(folder), &store);
}

fn restore_presets(folder: &Path) {
   let Some(store) = preset_store() else { return };
   restore_presets_in(&store, folder);
   if let Some(menu_prefs) = menu_prefs_store() {
      restore_menu_prefs_in(&menu_prefs, &store, folder, None);
   }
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
   // The overlay's process can hold a file for a moment after the stop is sent;
   // a short bounded retry removes the rest rather than leaving binaries behind.
   for attempt in 0..5u8 {
      if attempt > 0 {
         std::thread::sleep(std::time::Duration::from_millis(200));
      }
      let _ = fs::remove_dir_all(&folder);
      if !folder.exists() {
         return true;
      }
   }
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
      && folder.join("prismshade-injector.exe").is_file()
      && folder.join("prismshade-render.exe").is_file()
      && folder.join("graphics_cache.dll").is_file()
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

   // Identity of the payload: its length plus its whole SHA-256. The stamp only
   // says which payload was unpacked; the file hashes below decide whether the
   // folder still holds it.
   let wanted = format!("{}-{}", bytes.len(), hex(Sha256::digest(&*bytes).as_slice()));
   if kit_files_intact(&folder)
      && fs::read_to_string(&stamp).map(|mark| mark.trim() == wanted).unwrap_or(false)
      && kit_matches_payload(&bytes, &folder)
   {
      if !folder.join("PrismShade.ini").is_file() {
         if let (Some(store), Some(menu_prefs)) = (preset_store(), menu_prefs_store()) {
            restore_menu_prefs_in(&menu_prefs, &store, &folder, None);
         }
      }
      protect_kit_folder(&folder);
      // Idempotent, and it rewrites the search paths and preset path even when
      // the folder was kept: the engine ini is the one payload file skipped by
      // the hash check, so its dangerous keys are the launcher's, not a file's.
      configure_engine_config(&folder);
      *guard = Some(folder.clone());
      return Some(folder);
   }

   // Preserve any preset edits, PresetPath, and menu preferences from a
   // previously un-discarded kit (e.g. rebuild or crash recovery) before wiping.
   let saved_menu_ini = fs::read(folder.join("PrismShade.ini")).ok();
   if folder.is_dir() {
      keep_presets(&folder);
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
            if !kit_matches_payload(&bytes, &folder) {
               last_error = "extraction wrote files that do not match the payload".to_string();
               continue;
            }
            if let (Some(store), Some(menu_prefs)) = (preset_store(), menu_prefs_store()) {
               restore_menu_prefs_in(&menu_prefs, &store, &folder, saved_menu_ini.as_deref());
            } else if let Some(ref ini) = saved_menu_ini {
               let _ = fs::write(folder.join("PrismShade.ini"), ini);
            }
            protect_kit_folder(&folder);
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

fn configure_preset_path(text: &str, folder: &Path, store: &Path, user_effects: Option<&Path>) -> String {
   let mut lines: Vec<String> = text.lines().map(str::to_string).collect();
   let current = preset_path_value(text);
   let available = kit_effect_files_with_user(folder, user_effects);
   // An upgraded install can still point at a preset from the old shader set;
   // its enabled effects are not in this kit, so loading it shows no effects.
   // Keep such presets on disk, but start on the bundled working preset instead.
   let chosen = preferred_preset(store)
      .filter(|name| preset_usable(folder, &available, name))
      .or_else(|| current.filter(|name| preset_usable(folder, &available, name)))
      .unwrap_or_else(|| "PrismShadePreset.ini".to_string());
   // A preset carried over from the store lives in the presets folder and is
   // the current copy when both exist; the bundled default sits in the kit root.
   let location = if presets_folder(folder).join(&chosen).is_file() {
      format!("presets\\{chosen}")
   } else if folder.join(&chosen).is_file() {
      chosen.clone()
   } else {
      chosen.clone()
   };
   let replacement = format!("PresetPath=.\\{location}");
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
   let user_effects = user_effects_store();
   let updated = configure_preset_path(
      &configure_engine_ini(&text, &cache),
      folder,
      &store,
      user_effects.as_deref(),
   );
   if updated != text {
      let _ = fs::write(&ini, updated);
   }
}

// Writes the payload's files into a folder of the caller's choosing. The window
// never uses this; it is the escape hatch for a person who wants the kit loose, and
// the build's own smoke test.
pub fn extract_to(folder: &Path) -> Result<(), String> {
   let bytes = Wiped(payload_bytes().ok_or("this build carries no kit")?);
   fs::create_dir_all(folder).map_err(|error| error.to_string())?;
   extract(&bytes, folder)
}

fn hex(digest: &[u8]) -> String {
   digest.iter().map(|byte| format!("{byte:02x}")).collect()
}

// The kit on disk is trusted only when it is the payload's own bytes. The stamp
// is a text file in the same writable folder as the binaries, and existence
// proves nothing: a process running as the same person can replace injector.exe
// with the stamp untouched. Every payload file is compared byte-for-byte
// against the authenticated payload (strictly stronger than double-SHA256 while
// eliminating ~300 MB of redundant SHA-256 hashing on every launcher startup).
//
// The engine ini and the presets at the kit root are skipped because the
// launcher itself rewrites them after extraction; they are config, not code.
fn kit_matches_payload(bytes: &[u8], folder: &Path) -> bool {
   let Ok(mut archive) = zip::ZipArchive::new(Cursor::new(bytes)) else {
      return false;
   };

   let mut zip_buf = vec![0u8; 64 * 1024];
   let mut disk_buf = vec![0u8; 64 * 1024];

   for index in 0..archive.len() {
      let Ok(mut entry) = archive.by_index(index) else {
         return false;
      };
      if entry.is_dir() {
         continue;
      }
      let Some(relative) = entry.enclosed_name().and_then(|name| safe_relative(&name)) else {
         continue;
      };
      let at_root = relative.components().count() == 1;
      if at_root && relative.extension().and_then(|value| value.to_str()).is_some_and(|value| value.eq_ignore_ascii_case("ini")) {
         continue;
      }
      // The presets folder is written by this launcher from the store; a
      // restored preset is not a tampered file.
      if matches!(
         relative.components().next(),
         Some(std::path::Component::Normal(part)) if part.eq_ignore_ascii_case("presets")
      ) {
         continue;
      }

      let disk_path = folder.join(&relative);
      let Ok(meta) = fs::metadata(&disk_path) else {
         return false;
      };
      if !meta.is_file() || meta.len() != entry.size() {
         return false;
      }
      let Ok(mut disk_file) = fs::File::open(&disk_path) else {
         return false;
      };

      loop {
         let read = match entry.read(&mut zip_buf) {
            Ok(read) => read,
            Err(_) => return false,
         };
         if read == 0 {
            break;
         }
         if disk_file.read_exact(&mut disk_buf[..read]).is_err() {
            return false;
         }
         if zip_buf[..read] != disk_buf[..read] {
            return false;
         }
      }
      let mut trailing = [0u8; 1];
      if !matches!(disk_file.read(&mut trailing), Ok(0)) {
         return false;
      }
   }

   true
}

// The kit folder lives under the person's own profile, so the same person's
// medium-integrity processes can write the binaries that this elevated process
// is about to run. After extraction the folder belongs to Administrators and
// SYSTEM, with read-only access for everyone else: the kit's children inherit
// the elevated token and keep full access, and a medium process can neither
// replace a file nor take the folder back by changing its DACL.
#[cfg(windows)]
fn protect_kit_folder(folder: &Path) {
   if !crate::elevation::is_elevated() {
      return;
   }

   // icacls by its real path, never by PATH: this process is elevated and a
   // user-writable PATH entry would be an image plant.
   let icacls_exe = crate::control::system_tool("icacls.exe");

   let icacls = |arguments: &[&std::ffi::OsStr]| -> bool {
      let mut command = std::process::Command::new(&icacls_exe);
      command.args(arguments);
      crate::control::hide_console(&mut command);
      command.status().map(|status| status.success()).unwrap_or(false)
   };

   use std::ffi::OsStr;
   // The owner first: an owner can always rewrite a DACL, so a DACL alone does
   // not stop the person's own medium process. Administrators is the elevated
   // token's owner, so the privilege to set it is already there. /T because an
   // inherited ACE on a child that is still owned by the user is just as good
   // as one on the folder; /C so one open file does not end the walk.
   let owned = icacls(&[
      folder.as_os_str(),
      OsStr::new("/setowner"),
      OsStr::new("*S-1-5-32-544"),
      OsStr::new("/T"),
      OsStr::new("/C"),
   ]);
   // Inheritance flags only take effect on the folder; applying them with /T
   // directly to files strips inheritance and leaves an empty DACL, which is
   // what made every kit binary fail with Access denied. Set the folder once,
   // then reset the children so they inherit these ACEs.
   let restricted = icacls(&[
      folder.as_os_str(),
      OsStr::new("/inheritance:r"),
      OsStr::new("/grant:r"),
      OsStr::new("*S-1-5-18:(OI)(CI)F"),
      OsStr::new("*S-1-5-32-544:(OI)(CI)F"),
      OsStr::new("*S-1-5-32-545:(OI)(CI)RX"),
   ]);
   let children = folder.join("*");
   let propagated = icacls(&[
      children.as_os_str(),
      OsStr::new("/reset"),
      OsStr::new("/T"),
      OsStr::new("/C"),
   ]);
   if !owned || !restricted || !propagated {
      eprintln!("kit folder could not be restricted (owner={owned}, dacl={restricted}, children={propagated})");
   }
}

#[cfg(not(windows))]
fn protect_kit_folder(_folder: &Path) {}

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

   // Compare paths under the library root, not bare file names: a person's own
   // Common.fxh in a community folder is theirs even if the payload ships one.
   let mut shipped: std::collections::HashSet<String> = std::collections::HashSet::new();
   for index in 0..archive.len() {
      let Ok(entry) = archive.by_index(index) else {
         continue;
      };
      if let Some(name) = entry.enclosed_name() {
         let layout = normalized_layout(&name);
         if let Some(relative) = layout.strip_prefix("prismshade-shaders/") {
            shipped.insert(relative.to_string());
         }
      }
   }

   let Some(profile) = std::env::var_os("LOCALAPPDATA").map(std::path::PathBuf::from) else {
      return;
   };
   let keep = profile.join("PrismShade").join("user-effects");
   let pending = profile.join("PrismShade").join("pending-effects");

   let _ = harvest(&shipped, &kit.join("prismshade-shaders"), &keep);
   let pending_harvested = harvest(&shipped, &pending, &keep);

   // Whatever was staged successfully has been adopted; keep a failed staging
   // copy so the next launch can retry instead of losing the person's files.
   if pending_harvested {
      let _ = fs::remove_dir_all(&pending);
   }

   discard_mirror_copies(&keep);
}

fn normalized_layout(path: &Path) -> String {
   path.components()
      .filter_map(|component| match component {
         std::path::Component::Normal(part) => Some(part.to_string_lossy().to_ascii_lowercase()),
         _ => None,
      })
      .collect::<Vec<_>>()
      .join("/")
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
   let Some(bytes) = payload_bytes().map(Wiped) else {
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
// Returns false when an entry could not be adopted, so the caller keeps its source.
fn harvest(shipped: &std::collections::HashSet<String>, root: &Path, keep: &Path) -> bool {
   let mut stack = vec![root.to_path_buf()];
   let mut complete = true;
   while let Some(directory) = stack.pop() {
      let entries = match fs::read_dir(&directory) {
         Ok(entries) => entries,
         Err(_) if directory == root => continue,
         Err(_) => {
            complete = false;
            continue;
         }
      };
      for entry in entries {
         let Ok(entry) = entry else {
            complete = false;
            continue;
         };
         let path = entry.path();
         let Ok(kind) = entry.file_type() else {
            complete = false;
            continue;
         };
         if kind.is_dir() {
            stack.push(path);
            continue;
         }
         if !kind.is_file() {
            continue;
         }

         let Ok(relative) = path.strip_prefix(root) else {
            continue;
         };
         let layout = normalized_layout(relative);
         if shipped.contains(&layout) {
            continue;
         }

         // The controller's own mirror lives inside the kit. It is not someone's work:
         // adopting it doubled the library on every upgrade, and the next session
         // mirrored it again, one folder deeper each time.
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
               complete = false;
               continue;
            }
         }
         if fs::rename(&path, &target).is_err() {
            complete = false;
         }
      }
   }
   complete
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
         ["shaders/prismshadecolor.fx".to_string()].into_iter().collect();
      assert!(harvest(&shipped, &from, &keep));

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
   fn harvest_compares_paths_not_just_file_names() {
      let base = std::env::temp_dir().join(format!("prismshade-harvest-paths-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let from = base.join("pending-effects");
      let keep = base.join("user-effects");
      fs::create_dir_all(from.join("Shaders/Community/example")).unwrap();
      fs::write(from.join("Shaders/Common.fxh"), "shipped header").unwrap();
      fs::write(from.join("Shaders/Community/example/Common.fxh"), "the person's own header").unwrap();

      let shipped: std::collections::HashSet<String> =
         ["shaders/common.fxh".to_string()].into_iter().collect();
      assert!(harvest(&shipped, &from, &keep));

      assert!(!keep.join("Shaders/Common.fxh").exists());
      assert!(keep.join("Shaders/Community/example/Common.fxh").is_file());
      assert!(!from.join("Shaders/Community/example/Common.fxh").exists());
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn harvest_reports_a_file_it_could_not_move() {
      let base = std::env::temp_dir().join(format!("prismshade-harvest-blocked-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let from = base.join("pending-effects");
      let keep = base.join("user-effects");
      fs::create_dir_all(from.join("Shaders/Community")).unwrap();
      fs::write(from.join("Shaders/Community/blocked.fx"), "the person's own").unwrap();
      // A file where the destination directory has to be makes the move fail.
      fs::create_dir_all(keep.join("Shaders")).unwrap();
      fs::write(keep.join("Shaders/Community"), "blocking file").unwrap();

      let empty = std::collections::HashSet::new();
      assert!(!harvest(&empty, &from, &keep));
      assert!(from.join("Shaders/Community/blocked.fx").is_file());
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

      for name in ["PrismShadeEngine.ini", "PrismShadeEngine2.ini", "Session.ini", "PrismShadePreset.ini", "PrismShade.ini", "reference-1.ini", "mine.ini", "UPPER.INI"] {
         fs::write(kit.join(name), format!("kit {name}")).unwrap();
      }
      fs::write(kit.join("Shaders.fx"), "not a preset").unwrap();
      keep_presets_in(&kit, &store);

      assert!(!store.join("PrismShadeEngine.ini").exists());
      assert!(!store.join("PrismShadeEngine2.ini").exists());
      assert!(!store.join("Session.ini").exists());
      assert!(!store.join("PrismShade.ini").exists());
      assert!(!store.join("Shaders.fx").exists());
      for name in ["PrismShadePreset.ini", "reference-1.ini", "mine.ini", "UPPER.INI"] {
         assert!(store.join(name).is_file(), "{name}");
      }

      // A store left by an older build can still hold the generated configs or
      // menu preferences; restore ignores them and leaves the fresh kit clean.
      fs::write(store.join("PrismShadeEngine.ini"), "old config").unwrap();
      fs::write(store.join("session.ini"), "old session").unwrap();
      fs::write(store.join("PRISMSHADEENGINE2.INI"), "old config 2").unwrap();
      fs::write(store.join("PrismShade.ini"), "legacy menu prefs").unwrap();
      // Not a preset: a store is user-writable, so anything can be in it.
      fs::write(store.join("dxgi.dll"), "not a preset").unwrap();
      fs::write(store.join("injector.exe"), "not a preset").unwrap();
      let fresh = base.join("fresh");
      fs::create_dir_all(&fresh).unwrap();
      fs::write(fresh.join("PrismShadeEngine.ini"), "new config").unwrap();
      fs::write(fresh.join("Session.ini"), "new session").unwrap();
      fs::write(fresh.join("dxgi.dll"), "shipped binary").unwrap();
      restore_presets_in(&store, &fresh);

      assert_eq!(fs::read_to_string(fresh.join("PrismShadeEngine.ini")).unwrap(), "new config");
      assert_eq!(fs::read_to_string(fresh.join("Session.ini")).unwrap(), "new session");
      assert!(!fresh.join("PrismShadeEngine2.ini").exists());
      assert!(!fresh.join("PRISMSHADEENGINE2.INI").exists());
      // Restored presets go to their own folder, never over a kit file.
      assert_eq!(fs::read_to_string(fresh.join("dxgi.dll")).unwrap(), "shipped binary");
      assert!(!fresh.join("injector.exe").exists());
      assert_eq!(fs::read_to_string(fresh.join("presets/PrismShadePreset.ini")).unwrap(), "kit PrismShadePreset.ini");
      assert!(!fresh.join("presets/PrismShade.ini").exists());
      assert!(!fresh.join("presets/dxgi.dll").exists());
      assert!(!fresh.join("presets/injector.exe").exists());
      assert!(!fresh.join("PrismShadePreset.ini").exists());
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn keeping_presets_saves_the_engine_preset_path_and_uppercase_ini() {
      let base = std::env::temp_dir().join(format!("prismshade-presets-path-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let kit = base.join("kit");
      let store = base.join("store");
      fs::create_dir_all(&kit).unwrap();
      fs::create_dir_all(&store).unwrap();
      fs::write(kit.join("PrismShadeEngine.ini"), "[GENERAL]\nPresetPath=.\\presets\\Look.ini\n").unwrap();
      fs::write(kit.join("Look.INI"), "preset").unwrap();

      keep_presets_in(&kit, &store);

      assert_eq!(fs::read_to_string(store.join("preset-path.txt")).unwrap().trim(), "Look.ini");
      assert!(store.join("Look.INI").is_file());
      assert!(!store.join("PrismShadeEngine.ini").exists());
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn restored_store_preset_beats_the_bundled_default_of_the_same_name() {
      let base = std::env::temp_dir().join(format!("prismshade-preset-shadow-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let folder = base.join("kit");
      let store = base.join("store");
      fs::create_dir_all(folder.join("presets")).unwrap();
      fs::create_dir_all(folder.join("prismshade-shaders").join("Shaders")).unwrap();
      fs::create_dir_all(&store).unwrap();
      fs::write(folder.join("prismshade-shaders").join("Shaders").join("PrismShadeColor.fx"), "fx").unwrap();
      // Bundled default ships with an empty Techniques list; the restored look enables effects.
      fs::write(folder.join("PrismShadePreset.ini"), "Techniques=\nTechniqueSorting=\n").unwrap();
      fs::write(
         folder.join("presets").join("PrismShadePreset.ini"),
         "Techniques=PrismShade_Color@PrismShadeColor.fx\nTechniqueSorting=\n",
      )
      .unwrap();
      fs::write(store.join("preset-path.txt"), "PrismShadePreset.ini\n").unwrap();

      let text = "[GENERAL]\nPresetPath=.\\PrismShadePreset.ini\n";
      let updated = configure_preset_path(text, &folder, &store, None);
      let lines: Vec<&str> = updated.lines().collect();
      assert!(lines.contains(&r"PresetPath=.\presets\PrismShadePreset.ini"), "{updated}");
      assert_eq!(configure_preset_path(&updated, &folder, &store, None), updated);

      // A fresh install with no restored copy keeps pointing at the bundled preset.
      fs::remove_file(folder.join("presets").join("PrismShadePreset.ini")).unwrap();
      let fresh = configure_preset_path(text, &folder, &store, None);
      assert!(fresh.lines().any(|line| line == r"PresetPath=.\PrismShadePreset.ini"), "{fresh}");
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn chosen_preset_using_community_shaders_in_user_effects_survives_rebuild() {
      let base = std::env::temp_dir().join(format!("prismshade-preset-userfx-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let folder = base.join("kit");
      let store = base.join("store");
      let user_effects = base.join("user-effects");
      fs::create_dir_all(folder.join("presets")).unwrap();
      fs::create_dir_all(folder.join("prismshade-shaders").join("Shaders")).unwrap();
      fs::create_dir_all(user_effects.join("Shaders").join("Community").join("qUINT")).unwrap();
      fs::create_dir_all(&store).unwrap();

      // Fresh extracted kit has only shipped shaders; community/imported shaders
      // live in user-effects until the controller mirrors them.
      fs::write(folder.join("prismshade-shaders").join("Shaders").join("PrismShadeColor.fx"), "fx").unwrap();
      fs::write(user_effects.join("Shaders").join("Community").join("qUINT").join("qUINT_ssr.fx"), "fx").unwrap();
      fs::write(user_effects.join("Zeal_RimLight.fx"), "fx").unwrap();
      fs::write(folder.join("PrismShadePreset.ini"), "Techniques=\n").unwrap();
      fs::write(
         folder.join("presets").join("MyLook.ini"),
         "Techniques=SSR@qUINT_ssr.fx,RimLight@Zeal_RimLight.fx,OptionalMissing@Missing.fx\n",
      )
      .unwrap();
      fs::write(store.join("preset-path.txt"), "MyLook.ini\n").unwrap();

      let text = "[GENERAL]\nPresetPath=.\\PrismShadePreset.ini\n";
      let updated = configure_preset_path(text, &folder, &store, Some(&user_effects));
      assert!(
         updated.lines().any(|line| line == r"PresetPath=.\presets\MyLook.ini"),
         "expected chosen community preset to survive rebuild, got:\n{updated}"
      );

      // A preset whose effects are completely absent still falls back cleanly.
      fs::write(folder.join("presets").join("Orphan.ini"), "Techniques=Gone@Deleted.fx\n").unwrap();
      fs::write(store.join("preset-path.txt"), "Orphan.ini\n").unwrap();
      let fallback = configure_preset_path(text, &folder, &store, Some(&user_effects));
      assert!(
         fallback.lines().any(|line| line == r"PresetPath=.\PrismShadePreset.ini"),
         "expected completely missing preset to fall back, got:\n{fallback}"
      );
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn menu_prefs_survive_kit_discard_and_reextract_without_landing_in_presets() {
      let base = std::env::temp_dir().join(format!("prismshade-menu-prefs-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let kit = base.join("kit");
      let store = base.join("presets");
      let menu_prefs = base.join("PrismShade.ini");
      fs::create_dir_all(kit.join("presets")).unwrap();
      fs::create_dir_all(&store).unwrap();

      let latest = "[Interface]\nupscale_mode=2\nframegen_enabled=1\nframegen_multiplier=3\nraytracing_enabled=1\nraytracing_world_cache=1\n";
      fs::write(kit.join("PrismShade.ini"), latest).unwrap();
      // A stale copy sitting in kit\presets or store must never overwrite the live prefs.
      fs::write(kit.join("presets").join("PrismShade.ini"), "[Interface]\nraytracing_enabled=0\n").unwrap();
      fs::write(store.join("PrismShade.ini"), "[Interface]\nraytracing_enabled=0\n").unwrap();

      keep_menu_prefs_in(&kit, &menu_prefs);
      keep_presets_in(&kit, &store);
      keep_presets_in(&kit.join("presets"), &store);
      fs::remove_dir_all(&kit).unwrap();

      let fresh = base.join("fresh");
      fs::create_dir_all(&fresh).unwrap();
      restore_presets_in(&store, &fresh);
      restore_menu_prefs_in(&menu_prefs, &store, &fresh, None);

      assert_eq!(fs::read_to_string(fresh.join("PrismShade.ini")).unwrap(), latest);
      assert!(!fresh.join("presets").join("PrismShade.ini").exists());

      // Legacy migration: when profile root PrismShade.ini is missing, migrate from presets\PrismShade.ini.
      fs::remove_file(&menu_prefs).unwrap();
      fs::remove_file(fresh.join("PrismShade.ini")).unwrap();
      restore_menu_prefs_in(&menu_prefs, &store, &fresh, None);
      assert_eq!(fs::read_to_string(&menu_prefs).unwrap(), "[Interface]\nraytracing_enabled=0\n");
      assert_eq!(fs::read_to_string(fresh.join("PrismShade.ini")).unwrap(), "[Interface]\nraytracing_enabled=0\n");
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn the_kit_on_disk_has_to_hash_to_the_payload() {
      let base = std::env::temp_dir().join(format!("prismshade-hashes-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let folder = base.join("kit");
      fs::create_dir_all(&folder).unwrap();

      let mut zip = zip::ZipWriter::new(Cursor::new(Vec::new()));
      zip.start_file("injector.exe", zip::write::SimpleFileOptions::default()).unwrap();
      zip.write_all(b"the injector").unwrap();
      zip.start_file("PrismShadeEngine.ini", zip::write::SimpleFileOptions::default()).unwrap();
      zip.write_all(b"the engine config").unwrap();
      let bytes = zip.finish().unwrap().into_inner();

      fs::write(folder.join("injector.exe"), b"the injector").unwrap();
      // The launcher rewrites the engine ini, so it is not compared.
      fs::write(folder.join("PrismShadeEngine.ini"), b"rewritten at start").unwrap();
      assert!(kit_matches_payload(&bytes, &folder));

      fs::write(folder.join("injector.exe"), b"someone else's injector").unwrap();
      assert!(!kit_matches_payload(&bytes, &folder));

      fs::remove_file(folder.join("injector.exe")).unwrap();
      assert!(!kit_matches_payload(&bytes, &folder), "a missing file is not a match");
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn a_kit_without_the_renderer_is_not_intact() {
      let base = std::env::temp_dir().join(format!("prismshade-kit-intact-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let folder = base.join("kit");
      fs::create_dir_all(&folder).unwrap();
      for name in [
         "eurotrucks2.exe", "injector.exe", "prismshade-injector.exe", "prismshade-render.exe",
         "graphics_cache.dll", "PrismShade.addon", "PrismShadeEngine.dll", "dxgi.dll",
      ] {
         fs::write(folder.join(name), name).unwrap();
      }
      assert!(kit_files_intact(&folder));

      fs::remove_file(folder.join("prismshade-render.exe")).unwrap();
      assert!(!kit_files_intact(&folder), "a kit without the renderer cannot open Captures");
      let _ = fs::remove_dir_all(&base);
   }
}
