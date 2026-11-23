// DLSS 5, as PrismShade can honestly carry it.
//
// The neural pass does not exist in a driver setting: it is an add-on that feeds
// DLSS a frame, depth and motion vectors the game never supplied. PrismShade already
// presents a captured frame through ReShade and already supplies real client depth,
// so the feeder can run in the overlay process and do its work on that frame.
//
// Nothing here is bundled. The pieces are other people's work and NVIDIA's runtime:
//
//   feeder     DLSS5-Feeder (MIT, jlrouzies-fr) - downloaded, SHA-256 pinned
//   effect     DLSS5_Feed.fx, inside the feeder release
//   neural     OptiScaler DLSS-NR (GPL-3.0) - downloaded, digest verified
//   runtime    nvngx_dlss.dll + nvngx_dlssnr.dll - the person supplies both
//
// Every file the install creates or replaces is journalled first, so Remove puts the
// kit back exactly as it was. Same idea as the swapper's per-game backup folder.

use std::fs;
use std::io::{Cursor, Read};
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

const FEEDER_VERSION: &str = "2.0.0";
const FEEDER_URL: &str =
   "https://github.com/jlrouzies-fr/DLSS5-Feeder/releases/download/v2.0.0/DLSS5-Feeder-2.0.0.zip";
const FEEDER_SHA: &str = "fa41fe2c5d3da803688775b802dc373a922daab0e721c8154a17066fcdd62584";
const NEURAL_REPOSITORY: &str = "jlrouzies-fr/OptiScaler-DLSSNR-PreSR-Multipass";
// The technique and the file it lives in, as they appear in a ReShade preset.
const TECHNIQUE: &str = "DLSS5_Feed@DLSS5_Feed.fx";
const MV_DEFINITION: &str = "DLSS5_MV_PROVIDER=5";
const MAX_DOWNLOAD: u64 = 420 * 1024 * 1024;
const RUNTIMES: [&str; 2] = ["nvngx_dlss.dll", "nvngx_dlssnr.dll"];
const STATE_FILE: &str = "state.json";
// DLSS 4.5 Super Resolution (DLAA only) or DLSS 5 with the neural pass.
const MODE_45: &str = "dlss45";
const MODE_5: &str = "dlss5";
// The same two archive URLs the feeder's own installer uses, pinned here by whole-zip
// SHA-256. Downloading at install time, never bundling, is the point: neither file is
// ours to redistribute.
const RUNTIME_SOURCES: [(&str, &str, &str); 2] = [
   (
      "nvngx_dlss.dll",
      "https://github.com/RankFTW/rhi-repo/releases/download/dlss-310.9.1/nvngx_dlss_310.9.1.zip",
      "aaba83b288bd145c3808e8d7a0ba03cc8c8676d18ad984b1bfa6563046a3ba37",
   ),
   (
      "nvngx_dlssnr.dll",
      "https://github.com/RankFTW/rhi-repo/releases/download/dlssnr-310.8.Lecram/nvngx_dlssnr_310.8.Lecram.zip",
      "ddb64e5545ba3f217c32555d2eb8fdfe76b9510d2256f13e8a5ecb1a9650ca54",
   ),
];

#[derive(Serialize, Clone)]
#[serde(rename_all = "camelCase")]
pub struct DlssFile {
   pub name: String,
   pub present: bool,
   pub detail: String,
}

#[derive(Serialize, Clone)]
#[serde(rename_all = "camelCase")]
pub struct DlssStatus {
   pub dir: String,
   pub gpu_name: String,
   pub gpu_vendor: String,
   pub series50: bool,
   /// Set when the card is not the one DLSS 5 was built for. The page shows it; a
   /// 50-series card never sees it.
   pub warning: Option<String>,
   pub feeder_downloaded: bool,
   pub feeder_version: String,
   pub neural_downloaded: bool,
   pub runtimes: Vec<DlssFile>,
   pub installed: bool,
   pub enabled: bool,
   pub mode: String,
   pub missing: Vec<String>,
}

#[derive(Serialize, Deserialize, Clone)]
struct JournalEntry {
   target: String,
   backup: Option<String>,
}

#[derive(Serialize, Deserialize, Default)]
struct Journal {
   entries: Vec<JournalEntry>,
}

// ------------------------------------------------------------------------ paths

fn root() -> Result<PathBuf, String> {
   let base = std::env::var_os("LOCALAPPDATA")
      .map(PathBuf::from)
      .ok_or("LOCALAPPDATA is not set")?;
   Ok(base.join("PrismShade").join("dlss5"))
}

fn feeder_zip(root: &Path) -> PathBuf {
   root.join(format!("DLSS5-Feeder-{FEEDER_VERSION}.zip"))
}

fn feeder_dir(root: &Path) -> PathBuf {
   root.join("feeder")
}

fn neural_zip(root: &Path) -> PathBuf {
   root.join("OptiScaler-NR.zip")
}

fn neural_dir(root: &Path) -> PathBuf {
   root.join("neural")
}

fn files_dir(root: &Path) -> PathBuf {
   root.join("files")
}

fn journal_path(root: &Path) -> PathBuf {
   root.join("journal.json")
}

// ---------------------------------------------------------------------- machine

// The adapter Windows reports for the display. The class key holds one subkey per
// display adapter; the NVIDIA entry is preferred when a laptop also has an iGPU.
fn adapter_name() -> String {
   #[cfg(windows)]
   {
      use winreg::enums::HKEY_LOCAL_MACHINE;
      use winreg::RegKey;

      let Ok(class) = RegKey::predef(HKEY_LOCAL_MACHINE).open_subkey(
         r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}",
      ) else {
         return String::new();
      };

      let mut names = Vec::new();
      for key in class.enum_keys().flatten() {
         if key.len() != 4 || !key.bytes().all(|byte| byte.is_ascii_digit()) {
            continue;
         }
         if let Ok(adapter) = class.open_subkey(&key) {
            if let Ok(name) = adapter.get_value::<String, _>("DriverDesc") {
               if !name.trim().is_empty() {
                  names.push(name);
               }
            }
         }
      }

      for wanted in ["NVIDIA", "GeForce", "Radeon", "AMD", "Intel", "Arc"] {
         if let Some(name) = names.iter().find(|name| name.contains(wanted)) {
            return name.clone();
         }
      }

      names.into_iter().next().unwrap_or_default()
   }

   #[cfg(not(windows))]
   {
      String::new()
   }
}

fn vendor_of(name: &str) -> &'static str {
   let lower = name.to_ascii_lowercase();
   if lower.contains("nvidia") || lower.contains("geforce") || lower.contains("rtx") || lower.contains("quadro") {
      "NVIDIA"
   } else if lower.contains("radeon") || lower.contains("amd") {
      "AMD"
   } else if lower.contains("intel") || lower.contains("arc") {
      "Intel"
   } else {
      "Unknown"
   }
}

// "RTX 50" is the hardware the neural model was built for. Everything else gets the
// warning, including a 40-series card, which is the part people get wrong.
fn is_series50(name: &str) -> bool {
   let upper = name.to_ascii_uppercase();
   upper.contains("RTX 50")
}

// -------------------------------------------------------------------- download

fn fetch(url: &str, limit: u64) -> Result<Vec<u8>, String> {
   let agent = ureq::AgentBuilder::new()
      .timeout(std::time::Duration::from_secs(120))
      .build();
   let response = agent
      .get(url)
      .set("User-Agent", "PrismShade-DLSS5/0.1")
      .call()
      .map_err(|error| format!("download failed: {error}"))?;

   let mut bytes = Vec::new();
   response
      .into_reader()
      .take(limit + 1)
      .read_to_end(&mut bytes)
      .map_err(|error| format!("download interrupted: {error}"))?;
   if bytes.len() as u64 > limit {
      return Err("download is larger than the accepted limit".into());
   }
   Ok(bytes)
}

fn sha256_hex(bytes: &[u8]) -> String {
   let digest = Sha256::digest(bytes);
   digest.iter().map(|byte| format!("{byte:02x}")).collect()
}

fn download_feeder() -> Result<(), String> {
   let root = root()?;
   fs::create_dir_all(&root).map_err(|error| error.to_string())?;
   let zip_path = feeder_zip(&root);

   let bytes = if zip_path.is_file() {
      let existing = fs::read(&zip_path).map_err(|error| error.to_string())?;
      if sha256_hex(&existing) == FEEDER_SHA {
         existing
      } else {
         let downloaded = fetch(FEEDER_URL, MAX_DOWNLOAD)?;
         if sha256_hex(&downloaded) != FEEDER_SHA {
            return Err("the feeder download did not match its published SHA-256".into());
         }
         fs::write(&zip_path, &downloaded).map_err(|error| error.to_string())?;
         downloaded
      }
   } else {
      let downloaded = fetch(FEEDER_URL, MAX_DOWNLOAD)?;
      if sha256_hex(&downloaded) != FEEDER_SHA {
         return Err("the feeder download did not match its published SHA-256".into());
      }
      fs::write(&zip_path, &downloaded).map_err(|error| error.to_string())?;
      downloaded
   };

   let dir = feeder_dir(&root);
   let _ = fs::remove_dir_all(&dir);
   fs::create_dir_all(&dir).map_err(|error| error.to_string())?;

   let mut archive = zip::ZipArchive::new(Cursor::new(bytes)).map_err(|error| error.to_string())?;
   let mut wanted = 0;
   for index in 0..archive.len() {
      let mut entry = archive.by_index(index).map_err(|error| error.to_string())?;
      if entry.is_dir() {
         continue;
      }
      let Some(name) = entry.enclosed_name() else {
         continue;
      };
      let file = name.file_name().map(|value| value.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();
      let target = match file.as_str() {
         "dlss5-feed.addon64" => Some(dir.join("dlss5-feed.addon64")),
         "dlss5_feed.fx" => Some(dir.join("DLSS5_Feed.fx")),
         _ => None,
      };
      let Some(target) = target else {
         continue;
      };
      let mut bytes = Vec::new();
      entry.read_to_end(&mut bytes).map_err(|error| error.to_string())?;
      fs::write(&target, bytes).map_err(|error| error.to_string())?;
      wanted += 1;
   }

   if wanted < 2 {
      return Err("the feeder archive did not contain the add-on and the effect".into());
   }
   Ok(())
}

#[derive(Deserialize)]
struct Release {
   tag_name: String,
   assets: Vec<Asset>,
}

#[derive(Deserialize)]
struct Asset {
   name: String,
   size: u64,
   digest: Option<String>,
   browser_download_url: String,
}

fn fetch_neural() -> Result<(), String> {
   let agent = ureq::AgentBuilder::new()
      .timeout(std::time::Duration::from_secs(60))
      .build();
   let response = agent
      .get(&format!("https://api.github.com/repos/{NEURAL_REPOSITORY}/releases/latest"))
      .set("User-Agent", "PrismShade-DLSS5/0.1")
      .call()
      .map_err(|error| format!("release lookup failed: {error}"))?;
   let release: Release = serde_json::from_reader(response.into_reader())
      .map_err(|error| format!("release data was not JSON: {error}"))?;

   let asset = release
      .assets
      .iter()
      .find(|asset| asset.name.to_ascii_lowercase().ends_with(".zip"))
      .ok_or("the neural release has no zip asset")?;
   if asset.size > MAX_DOWNLOAD {
      return Err("the neural archive is larger than the accepted limit".into());
   }

   let bytes = fetch(&asset.browser_download_url, MAX_DOWNLOAD)?;
   if let Some(digest) = &asset.digest {
      let expected = digest.strip_prefix("sha256:").unwrap_or(digest);
      if !expected.is_empty() && sha256_hex(&bytes) != expected.to_ascii_lowercase() {
         return Err("the neural download did not match the release digest".into());
      }
   }

   let root = root()?;
   fs::create_dir_all(&root).map_err(|error| error.to_string())?;
   fs::write(neural_zip(&root), &bytes).map_err(|error| error.to_string())?;

   let dir = neural_dir(&root);
   let _ = fs::remove_dir_all(&dir);
   fs::create_dir_all(&dir).map_err(|error| error.to_string())?;

   let mut archive = zip::ZipArchive::new(Cursor::new(bytes)).map_err(|error| error.to_string())?;
   let mut found = 0;
   for index in 0..archive.len() {
      let mut entry = archive.by_index(index).map_err(|error| error.to_string())?;
      if entry.is_dir() {
         continue;
      }
      let Some(name) = entry.enclosed_name() else {
         continue;
      };
      let file = name.file_name().map(|value| value.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();
      let target = match file.as_str() {
         "optiscaler.dll" => Some(dir.join("OptiScaler.dll")),
         "optiscaler.ini" => Some(dir.join("OptiScaler.ini")),
         _ => None,
      };
      let Some(target) = target else {
         continue;
      };
      let mut bytes = Vec::new();
      entry.read_to_end(&mut bytes).map_err(|error| error.to_string())?;
      fs::write(&target, bytes).map_err(|error| error.to_string())?;
      found += 1;
   }

   if found == 0 {
      return Err(format!(
         "the archive for {} had no OptiScaler.dll",
         release.tag_name
      ));
   }
   Ok(())
}

// Fetches both NVIDIA runtimes from the RHI release the feeder installer names, and
// checks each archive against the SHA-256 pinned above before a byte is written out.
fn download_runtimes() -> Result<(), String> {
   let root = root()?;
   let keep = files_dir(&root);
   fs::create_dir_all(&keep).map_err(|error| error.to_string())?;

   for (name, url, expected) in RUNTIME_SOURCES {
      let bytes = fetch(url, MAX_DOWNLOAD)?;
      if sha256_hex(&bytes) != expected {
         return Err(format!("{name}: the archive did not match its pinned SHA-256"));
      }

      let mut archive = zip::ZipArchive::new(Cursor::new(bytes)).map_err(|error| error.to_string())?;
      let mut written = false;
      for index in 0..archive.len() {
         let mut entry = archive.by_index(index).map_err(|error| error.to_string())?;
         if entry.is_dir() {
            continue;
         }
         let Some(path) = entry.enclosed_name() else {
            continue;
         };
         let file = path.file_name().map(|value| value.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();
         if file != name {
            continue;
         }
         let mut contents = Vec::new();
         entry.read_to_end(&mut contents).map_err(|error| error.to_string())?;
         fs::write(keep.join(name), contents).map_err(|error| error.to_string())?;
         written = true;
         break;
      }

      if !written {
         return Err(format!("{name} was not inside its archive"));
      }
   }

   Ok(())
}

fn add_runtimes(paths: &[String]) -> Result<(), String> {
   let root = root()?;
   let keep = files_dir(&root);
   fs::create_dir_all(&keep).map_err(|error| error.to_string())?;

   let mut copied = 0;
   for path in paths {
      let source = Path::new(path);
      let Some(name) = source.file_name().map(|value| value.to_string_lossy().to_ascii_lowercase()) else {
         continue;
      };
      if !RUNTIMES.contains(&name.as_str()) || !source.is_file() {
         continue;
      }
      fs::copy(source, keep.join(&name)).map_err(|error| format!("{name}: {error}"))?;
      copied += 1;
   }

   if copied == 0 {
      return Err("none of those files was nvngx_dlss.dll or nvngx_dlssnr.dll".into());
   }
   Ok(())
}

// ---------------------------------------------------------------------- journal

impl Journal {
   fn load(root: &Path) -> Self {
      fs::read_to_string(journal_path(root))
         .ok()
         .and_then(|text| serde_json::from_str(&text).ok())
         .unwrap_or_default()
   }

   fn save(&self, root: &Path) {
      let _ = fs::create_dir_all(root);
      if let Ok(text) = serde_json::to_string_pretty(self) {
         let _ = fs::write(journal_path(root), text);
      }
   }

   fn remember(&mut self, root: &Path, target: &Path) {
      let target_text = target.to_string_lossy().to_string();
      if self.entries.iter().any(|entry| entry.target == target_text) {
         return;
      }

      let backup = if target.exists() {
         let folder = root.join("backup");
         if fs::create_dir_all(&folder).is_err() {
            return;
         }
         let name = format!("{}-{}", self.entries.len(), target.file_name().unwrap_or_default().to_string_lossy());
         let copy = folder.join(name);
         if fs::copy(target, &copy).is_err() {
            return;
         }
         Some(copy.to_string_lossy().to_string())
      } else {
         None
      };

      self.entries.push(JournalEntry { target: target_text, backup });
   }
}

fn copy_journaled(journal: &mut Journal, root: &Path, source: &Path, target: &Path) -> Result<(), String> {
   if !source.is_file() {
      return Ok(());
   }
   if let Some(parent) = target.parent() {
      fs::create_dir_all(parent).map_err(|error| error.to_string())?;
   }
   journal.remember(root, target);
   fs::copy(source, target).map_err(|error| error.to_string())?;
   Ok(())
}

// ----------------------------------------------------------------------- config

fn split_list(line: &str) -> Vec<String> {
   line.split(',').map(|item| item.trim().to_string()).filter(|item| !item.is_empty()).collect()
}

// Rewrites one `Key=a,b,c` line. `token` is added or removed; everything else stays
// in the order it was.
fn edit_list_line(text: &mut String, key: &str, token: &str, present: bool) {
   let prefix = format!("{key}=");
   let mut found = false;

   let mut output = String::new();
   for line in text.split_inclusive('\n') {
      let bare = line.trim_end_matches(['\r', '\n']);
      if let Some(rest) = bare.strip_prefix(&prefix) {
         found = true;
         let mut items = split_list(rest);
         items.retain(|item| item != token);
         if present {
            items.push(token.to_string());
         }
         output.push_str(&prefix);
         output.push_str(&items.join(","));
         output.push_str(&line[bare.len()..]);
      } else {
         output.push_str(line);
      }
   }

   if !found && present {
      if !output.ends_with('\n') && !output.is_empty() {
         output.push('\n');
      }
      output.push_str(&prefix);
      output.push_str(token);
      output.push('\n');
   }

   *text = output;
}

fn patch_ini(journal: &mut Journal, root: &Path, path: &Path, key: &str, token: &str, present: bool) -> Result<(), String> {
   journal.remember(root, path);
   let mut text = fs::read_to_string(path).unwrap_or_default();
   edit_list_line(&mut text, key, token, present);
   fs::write(path, text).map_err(|error| error.to_string())
}

fn kit_preset(kit: &Path) -> PathBuf {
   kit.join("PrismShadePreset.ini")
}

fn kit_reshade_ini(kit: &Path) -> PathBuf {
   kit.join("ReShade.ini")
}

fn set_technique(kit: &Path, enabled: bool) -> Result<(), String> {
   let root = root()?;
   let preset = kit_preset(kit);
   if !preset.is_file() {
      return Err(format!("{} is missing", preset.display()));
   }
   let mut journal = Journal::load(&root);
   patch_ini(&mut journal, &root, &preset, "Techniques", TECHNIQUE, enabled)?;
   journal.save(&root);
   Ok(())
}

// ---------------------------------------------------------------------- install

fn read_mode(root: &Path) -> String {
   let Ok(text) = fs::read_to_string(root.join(STATE_FILE)) else {
      return MODE_5.to_string();
   };
   let Some(at) = text.find("\"mode\"") else {
      return MODE_5.to_string();
   };
   let rest = &text[at + 6..];
   let Some(colon) = rest.find(':') else {
      return MODE_5.to_string();
   };
   let rest = rest[colon + 1..].trim_start();
   let Some(value) = rest.strip_prefix('"') else {
      return MODE_5.to_string();
   };
   let Some(end) = value.find('"') else {
      return MODE_5.to_string();
   };
   match &value[..end] {
      MODE_45 => MODE_45.to_string(),
      _ => MODE_5.to_string(),
   }
}

fn write_state(root: &Path, mode: &str) {
   let _ = fs::write(
      root.join(STATE_FILE),
      format!("{{\"installed\":true,\"mode\":\"{mode}\"}}\n"),
   );
}

// Removes a file this module put there, restoring whatever it replaced. A file
// the person brought themselves is left alone; it was never in the journal.
fn drop_journaled(journal: &mut Journal, target: &Path) {
   let key = target.to_string_lossy().to_string();
   let Some(index) = journal.entries.iter().position(|entry| entry.target == key) else {
      return;
   };
   let entry = journal.entries.remove(index);
   match entry.backup {
      Some(backup) if Path::new(&backup).is_file() => {
         let _ = fs::copy(backup, target);
      }
      _ => {
         let _ = fs::remove_file(target);
      }
   }
}

pub fn install(kit: &Path, mode: &str) -> Result<DlssStatus, String> {
   let mode = if mode == MODE_45 { MODE_45 } else { MODE_5 };
   if !kit.join("prismshade-reshade.dll").is_file() {
      return Err("the kit is not on disk yet. Start PrismShade once, then install.".into());
   }

   let root = root()?;
   let feeder = feeder_dir(&root);
   let addon = feeder.join("dlss5-feed.addon64");
   let effect = feeder.join("DLSS5_Feed.fx");
   if !addon.is_file() || !effect.is_file() {
      return Err("download DLSS 5 first".into());
   }

   let mut journal = Journal::load(&root);
   copy_journaled(&mut journal, &root, &addon, &kit.join("dlss5-feed.addon64"))?;
   copy_journaled(
      &mut journal,
      &root,
      &effect,
      &kit.join("reshade-shaders").join("Shaders").join("DLSS5_Feed.fx"),
   )?;

   let neural = neural_dir(&root).join("OptiScaler.dll");
   let ini = kit.join("OptiScaler.ini");
   if mode == MODE_5 && neural.is_file() {
      // Not winmm.dll: the overlay imports winmm, so a local copy is loaded into
      // its own process, where OptiScaler reported it could not reach the NGX
      // consumer - and the frame it presented on top of ours is what doubled the
      // UI. It ships beside the kit, inert, until a loader that works is found.
      drop_journaled(&mut journal, &kit.join("winmm.dll"));
      copy_journaled(&mut journal, &root, &neural, &kit.join("OptiScaler.dll"))?;
      journal.remember(&root, &ini);
      // A fresh OptiScaler reads what it knows and fills the rest; these are the two
      // keys without which the neural pass is off.
      let _ = fs::write(
         &ini,
         "[DlssNr]\nEnabled=true\n\n[Upscalers]\nDx12Upscaler=dlss\n\n[ProcessFilter]\nTargetProcessName=auto\n",
      );
   } else if mode == MODE_45 {
      // Plain DLAA: the driver answers NGX itself. Drop a neural consumer a
      // previous DLSS 5 install left behind, or the pass would still run.
      drop_journaled(&mut journal, &kit.join("winmm.dll"));
      drop_journaled(&mut journal, &kit.join("nvngx_dlssnr.dll"));
      if ini.is_file() {
         journal.remember(&root, &ini);
         let _ = fs::write(
            &ini,
            "[DlssNr]\nEnabled=false\n\n[Upscalers]\nDx12Upscaler=dlss\n\n[ProcessFilter]\nTargetProcessName=auto\n",
         );
      }
   }

   copy_journaled(&mut journal, &root, &files_dir(&root).join("nvngx_dlss.dll"), &kit.join("nvngx_dlss.dll"))?;
   if mode == MODE_5 {
      copy_journaled(&mut journal, &root, &files_dir(&root).join("nvngx_dlssnr.dll"), &kit.join("nvngx_dlssnr.dll"))?;
   }

   journal.save(&root);

   let exists = kit_reshade_ini(kit).is_file();
   if exists {
      let mut journal = Journal::load(&root);
      patch_ini(&mut journal, &root, &kit_reshade_ini(kit), "PreprocessorDefinitions", MV_DEFINITION, true)?;
      journal.save(&root);
   }

   set_technique(kit, true)?;
   // Remembered so a kit wiped by an update can be put back on the next start
   // without asking: the person already chose to install it and in which mode.
   write_state(&root, mode);
   Ok(status(Some(kit)))
}

pub fn remove(kit: &Path) -> Result<DlssStatus, String> {
   let root = root()?;
   let journal = Journal::load(&root);

   for entry in journal.entries.iter().rev() {
      let target = PathBuf::from(&entry.target);
      match &entry.backup {
         Some(backup) if Path::new(backup).is_file() => {
            let _ = fs::copy(backup, &target);
         }
         _ => {
            let _ = fs::remove_file(&target);
         }
      }
   }

   let _ = fs::remove_file(journal_path(&root));
   let _ = fs::remove_file(root.join(STATE_FILE));
   let _ = fs::remove_dir_all(root.join("backup"));
   Ok(status(Some(kit)))
}

// An update replaces the kit, and the DLSS files lived in it. If the person had
// installed, put the cached pieces back now so the in-game page does not vanish.
pub fn reapply_if_installed(kit: &Path) {
   let Ok(root) = root() else {
      return;
   };
   if !root.join(STATE_FILE).is_file() || !kit.join("prismshade-reshade.dll").is_file() {
      return;
   }
   let _ = install(kit, &read_mode(&root));
}

pub fn set_enabled(kit: &Path, enabled: bool) -> Result<DlssStatus, String> {
   set_technique(kit, enabled)?;
   Ok(status(Some(kit)))
}

// ----------------------------------------------------------------------- status

fn detect() -> String {
   adapter_name()
}

pub fn status(kit: Option<&Path>) -> DlssStatus {
   let root = root().unwrap_or_default();
   let mode = read_mode(&root);
   let neural_mode = mode == MODE_5;
   let gpu_name = detect();
   let gpu_vendor = vendor_of(&gpu_name).to_string();
   let series50 = gpu_vendor == "NVIDIA" && is_series50(&gpu_name);

   let warning = if gpu_name.is_empty() {
      Some("No display adapter was found. The DLSS feeder needs an NVIDIA RTX card.".to_string())
   } else if gpu_vendor != "NVIDIA" {
      Some(format!(
         "DLSS needs an NVIDIA RTX card. {} is {}, so the feed cannot run.",
         gpu_name,
         if gpu_vendor == "Unknown" { "not an NVIDIA card" } else { gpu_vendor.as_str() }
      ))
   } else if neural_mode && !series50 {
      Some(format!(
         "DLSS 5's neural model was made for RTX 50 series. {} is not one. DLSS 4.5 Super Resolution works on this card; choose it above.",
         gpu_name
      ))
   } else {
      None
   };

   let feeder = feeder_dir(&root);
   let feeder_downloaded = feeder.join("dlss5-feed.addon64").is_file() && feeder.join("DLSS5_Feed.fx").is_file();
   let neural_downloaded = neural_dir(&root).join("OptiScaler.dll").is_file();

   let runtimes = RUNTIMES
      .iter()
      .map(|name| {
         let present = files_dir(&root).join(name).is_file();
         let needed = neural_mode || *name != "nvngx_dlssnr.dll";
         DlssFile {
            name: (*name).to_string(),
            present,
            detail: if !needed {
               "not needed for DLSS 4.5".into()
            } else if present {
               "downloaded".into()
            } else {
               "not downloaded".into()
            },
         }
      })
      .collect::<Vec<_>>();

   let installed = kit.is_some_and(|kit| {
      kit.join("dlss5-feed.addon64").is_file()
         && kit.join("reshade-shaders").join("Shaders").join("DLSS5_Feed.fx").is_file()
   });

   let enabled = kit.is_some_and(|kit| {
      fs::read_to_string(kit_preset(kit))
         .map(|text| {
            text.lines()
               .filter_map(|line| line.trim().strip_prefix("Techniques="))
               .any(|rest| split_list(rest).iter().any(|item| item == TECHNIQUE))
         })
         .unwrap_or(false)
   });

   let mut missing = Vec::new();
   if !feeder_downloaded {
      missing.push("DLSS feeder".to_string());
   }
   if neural_mode && !neural_downloaded {
      missing.push("neural runtime".to_string());
   }
   for runtime in &runtimes {
      if !runtime.present && (neural_mode || runtime.name != "nvngx_dlssnr.dll") {
         missing.push(runtime.name.clone());
      }
   }

   DlssStatus {
      dir: root.to_string_lossy().to_string(),
      gpu_name,
      gpu_vendor,
      series50,
      warning,
      feeder_downloaded,
      feeder_version: FEEDER_VERSION.to_string(),
      neural_downloaded,
      runtimes,
      installed,
      enabled,
      mode,
      missing,
   }
}

pub fn download(kit: Option<&Path>) -> Result<DlssStatus, String> {
   download_feeder()?;
   Ok(status(kit))
}

pub fn download_neural(kit: Option<&Path>) -> Result<DlssStatus, String> {
   fetch_neural()?;
   Ok(status(kit))
}

pub fn download_runtime_files(kit: Option<&Path>) -> Result<DlssStatus, String> {
   download_runtimes()?;
   Ok(status(kit))
}

pub fn add_files(paths: &[String], kit: Option<&Path>) -> Result<DlssStatus, String> {
   add_runtimes(paths)?;
   Ok(status(kit))
}

pub fn root_folder() -> Result<PathBuf, String> {
   root()
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn a_series50_card_is_recognised_and_a_40_is_not() {
      assert!(is_series50("NVIDIA GeForce RTX 5050 Laptop GPU"));
      assert!(is_series50("NVIDIA GeForce RTX 5090"));
      assert!(!is_series50("NVIDIA GeForce RTX 4070 SUPER"));
      assert!(!is_series50("AMD Radeon RX 7900 XTX"));
   }

   #[test]
   fn the_vendor_comes_from_the_adapter_name() {
      assert_eq!(vendor_of("NVIDIA GeForce RTX 5080"), "NVIDIA");
      assert_eq!(vendor_of("AMD Radeon RX 7800 XT"), "AMD");
      assert_eq!(vendor_of("Intel(R) Arc(TM) A770"), "Intel");
      assert_eq!(vendor_of("Microsoft Basic Display Adapter"), "Unknown");
   }

   #[test]
   fn a_list_line_keeps_everything_else_and_adds_the_token_once() {
      let mut text = "Techniques=Clarity@Clarity.fx,Levels@Levels.fx\nTechniqueSorting=x\n".to_string();
      edit_list_line(&mut text, "Techniques", TECHNIQUE, true);
      assert!(text.contains("Techniques=Clarity@Clarity.fx,Levels@Levels.fx,"));
      assert_eq!(text.matches(TECHNIQUE).count(), 1);
      edit_list_line(&mut text, "Techniques", TECHNIQUE, true);
      assert_eq!(text.matches(TECHNIQUE).count(), 1);
      edit_list_line(&mut text, "Techniques", TECHNIQUE, false);
      assert_eq!(text.matches(TECHNIQUE).count(), 0);
      assert!(text.contains("Clarity@Clarity.fx"));
   }

   // Network test, run on purpose: proves the pinned hash, the extraction, the
   // journal and the rollback against the real release.
   // Network test, run on purpose: the two NVIDIA archives are the ones upstream's
   // installer names, and both are checked against the pins in this file.
   #[test]
   #[ignore]
   fn live_runtime_download_matches_its_pins() {
      download_runtimes().expect("runtime download");
      let root = root().unwrap();
      for (name, _, _) in RUNTIME_SOURCES {
         let path = files_dir(&root).join(name);
         assert!(path.is_file(), "{name} was not written");
         assert!(fs::metadata(&path).unwrap().len() > 10_000_000, "{name} is too small");
      }
   }

   #[test]
   #[ignore]
   fn live_download_install_and_remove_round_trip() {
      let base = std::env::temp_dir().join(format!("prismshade-dlss5-{}", std::process::id()));
      let _ = fs::remove_dir_all(&base);
      let kit = base.join("kit");
      fs::create_dir_all(kit.join("reshade-shaders/Shaders")).unwrap();
      fs::write(kit.join("prismshade-reshade.dll"), b"dll").unwrap();
      fs::write(
         kit.join("ReShade.ini"),
         "[GENERAL]\nEffectSearchPaths=.\\reshade-shaders\\Shaders\\**\nPresetPath=.\\PrismShadePreset.ini\n",
      )
      .unwrap();
      fs::write(kit.join("PrismShadePreset.ini"), "Techniques=Color@Color.fx\nTechniqueSorting=\n").unwrap();

      download_feeder().expect("feeder download");
      let installed = install(&kit, MODE_5).expect("install");
      assert!(installed.installed);
      assert!(kit.join("dlss5-feed.addon64").is_file());
      assert!(kit.join("reshade-shaders/Shaders/DLSS5_Feed.fx").is_file());
      assert!(fs::read_to_string(kit.join("ReShade.ini")).unwrap().contains(MV_DEFINITION));
      assert!(fs::read_to_string(kit.join("PrismShadePreset.ini")).unwrap().contains(TECHNIQUE));

      let removed = remove(&kit).expect("remove");
      assert!(!removed.installed);
      assert!(!kit.join("dlss5-feed.addon64").exists());
      let preset = fs::read_to_string(kit.join("PrismShadePreset.ini")).unwrap();
      assert!(!preset.contains(TECHNIQUE));
      assert!(preset.contains("Color@Color.fx"));
      assert!(!fs::read_to_string(kit.join("ReShade.ini")).unwrap().contains(MV_DEFINITION));
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn a_missing_line_is_created_only_when_turning_something_on() {
      let mut text = "Techniques=\n".to_string();
      edit_list_line(&mut text, "PreprocessorDefinitions", MV_DEFINITION, false);
      assert!(!text.contains("PreprocessorDefinitions"));
      edit_list_line(&mut text, "PreprocessorDefinitions", MV_DEFINITION, true);
      assert!(text.contains("PreprocessorDefinitions=DLSS5_MV_PROVIDER=5"));
   }
}
