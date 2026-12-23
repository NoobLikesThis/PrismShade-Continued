// DLSS 5, as PrismShade can honestly carry it.
//
// The neural pass does not exist in a driver setting: it is an add-on that feeds
// DLSS a frame, depth and motion vectors the game never supplied. PrismShade already
// presents a captured frame through PrismShade and already supplies real client depth,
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
// The technique and the file it lives in, as they appear in a PrismShade preset.
const TECHNIQUE: &str = "DLSS5_Feed@DLSS5_Feed.fx";
const MV_DEFINITION: &str = "DLSS5_MV_PROVIDER=5";
const MAX_DOWNLOAD: u64 = 420 * 1024 * 1024;
const RUNTIMES: [&str; 2] = ["nvngx_dlss.dll", "nvngx_dlssnr.dll"];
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
   pub compatible: bool,
   /// "dlss5" (RTX 50), "dlss" (RTX 20/30/40/Tensor), "amd" (compatible Radeon), or "unsupported".
   pub support_level: String,
   /// Set only when the GPU is unsupported or missing.
   pub warning: Option<String>,
   pub feeder_downloaded: bool,
   pub feeder_version: String,
   pub neural_downloaded: bool,
   pub runtimes: Vec<DlssFile>,
   pub installed: bool,
   pub enabled: bool,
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

#[derive(Clone, Debug)]
struct DetectedGpu {
   name: String,
   vendor_id: u32,
   vram_bytes: u64,
}

fn is_virtual_or_software_name(name: &str) -> bool {
   let lower = name.to_ascii_lowercase();
   lower.contains("microsoft basic")
      || lower.contains("microsoft remote")
      || lower.contains("parsec virtual")
      || lower.contains("virtual display")
      || lower.contains("iddcx")
      || lower.contains("indirect display")
      || lower.contains("citrix")
      || lower.contains("vmware")
      || lower.contains("qxl")
}

#[cfg(windows)]
fn dxgi_adapters() -> Vec<DetectedGpu> {
   use std::ffi::c_void;

   #[repr(C)]
   struct Guid {
      data1: u32,
      data2: u16,
      data3: u16,
      data4: [u8; 8],
   }

   #[repr(C)]
   struct Luid {
      low_part: u32,
      high_part: i32,
   }

   #[repr(C)]
   struct DxgiAdapterDesc1 {
      description: [u16; 128],
      vendor_id: u32,
      device_id: u32,
      sub_sys_id: u32,
      revision: u32,
      dedicated_video_memory: usize,
      dedicated_system_memory: usize,
      shared_system_memory: usize,
      adapter_luid: Luid,
      flags: u32,
   }

   #[link(name = "dxgi")]
   extern "system" {
      fn CreateDXGIFactory1(riid: *const Guid, pp_factory: *mut *mut c_void) -> i32;
   }

   // IID_IDXGIFactory1 = {770aae78-f26f-4dba-a829-253c83d1b387}
   const IID_IDXGIFACTORY1: Guid = Guid {
      data1: 0x770a_ae78,
      data2: 0xf26f,
      data3: 0x4dba,
      data4: [0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87],
   };
   const DXGI_ADAPTER_FLAG_SOFTWARE: u32 = 2;

   let mut results = Vec::new();
   unsafe {
      let mut factory: *mut c_void = std::ptr::null_mut();
      if CreateDXGIFactory1(&IID_IDXGIFACTORY1, &mut factory) < 0 || factory.is_null() {
         return results;
      }

      let factory_vtbl = *(factory as *const *const *const c_void);
      let release_factory: extern "system" fn(*mut c_void) -> u32 = std::mem::transmute(*factory_vtbl.add(2));
      // IDXGIFactory1::EnumAdapters1 is vtable slot 12
      let enum_adapters1: extern "system" fn(*mut c_void, u32, *mut *mut c_void) -> i32 =
         std::mem::transmute(*factory_vtbl.add(12));

      for index in 0..16u32 {
         let mut adapter: *mut c_void = std::ptr::null_mut();
         if enum_adapters1(factory, index, &mut adapter) < 0 || adapter.is_null() {
            break;
         }
         let adapter_vtbl = *(adapter as *const *const *const c_void);
         let release_adapter: extern "system" fn(*mut c_void) -> u32 = std::mem::transmute(*adapter_vtbl.add(2));
         // IDXGIAdapter1::GetDesc1 is vtable slot 10
         let get_desc1: extern "system" fn(*mut c_void, *mut DxgiAdapterDesc1) -> i32 =
            std::mem::transmute(*adapter_vtbl.add(10));

         let mut desc: DxgiAdapterDesc1 = std::mem::zeroed();
         if get_desc1(adapter, &mut desc) >= 0 && (desc.flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 {
            let len = desc.description.iter().position(|&c| c == 0).unwrap_or(desc.description.len());
            let name = String::from_utf16_lossy(&desc.description[..len]).trim().to_string();
            if !name.is_empty() && !is_virtual_or_software_name(&name) {
               results.push(DetectedGpu {
                  name,
                  vendor_id: desc.vendor_id,
                  vram_bytes: desc.dedicated_video_memory as u64,
               });
            }
         }
         release_adapter(adapter);
      }
      release_factory(factory);
   }
   results
}

#[cfg(windows)]
fn registry_adapters() -> Vec<DetectedGpu> {
   use winreg::enums::HKEY_LOCAL_MACHINE;
   use winreg::RegKey;

   let Ok(class) = RegKey::predef(HKEY_LOCAL_MACHINE).open_subkey(
      r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}",
   ) else {
      return Vec::new();
   };

   let mut results = Vec::new();
   for key in class.enum_keys().flatten() {
      if key.len() != 4 || !key.bytes().all(|byte| byte.is_ascii_digit()) {
         continue;
      }
      if let Ok(adapter) = class.open_subkey(&key) {
         let name = adapter
            .get_value::<String, _>("DriverDesc")
            .ok()
            .filter(|s| !s.trim().is_empty());
         if let Some(name) = name {
            if !is_virtual_or_software_name(&name) {
               let vram = adapter.get_value::<u64, _>("HardwareInformation.qwMemorySize").unwrap_or(0);
               results.push(DetectedGpu {
                  name: name.trim().to_string(),
                  vendor_id: 0,
                  vram_bytes: vram,
               });
            }
         }
      }
   }
   results
}

fn pick_best_gpu(mut candidates: Vec<DetectedGpu>) -> Option<DetectedGpu> {
   if candidates.is_empty() {
      return None;
   }
   // Prefer discrete NVIDIA (0x10DE) > discrete AMD (0x1002) > Intel Arc > others,
   // breaking ties by dedicated VRAM so Optimus/hybrid laptops always pick the dGPU.
   candidates.sort_by_key(|gpu| {
      let vendor = vendor_of_gpu(gpu.vendor_id, &gpu.name);
      let vendor_rank: u8 = match vendor {
         "NVIDIA" => 3,
         "AMD" => 2,
         "Intel" => 1,
         _ => 0,
      };
      let discrete_rank: u8 = if gpu.vram_bytes >= 1024 * 1024 * 1024 { 1 } else { 0 };
      std::cmp::Reverse((discrete_rank, vendor_rank, gpu.vram_bytes))
   });
   candidates.into_iter().next()
}

fn detect_gpu() -> DetectedGpu {
   #[cfg(windows)]
   {
      let dxgi = dxgi_adapters();
      if let Some(best) = pick_best_gpu(dxgi) {
         return best;
      }
      if let Some(best) = pick_best_gpu(registry_adapters()) {
         return best;
      }
   }
   DetectedGpu {
      name: String::new(),
      vendor_id: 0,
      vram_bytes: 0,
   }
}

fn vendor_of_gpu(vendor_id: u32, name: &str) -> &'static str {
   match vendor_id {
      0x10DE => return "NVIDIA",
      0x1002 | 0x1022 => return "AMD",
      0x8086 => return "Intel",
      _ => {}
   }
   vendor_of(name)
}

fn vendor_of(name: &str) -> &'static str {
   let lower = name.to_ascii_lowercase();
   if lower.contains("nvidia")
      || lower.contains("geforce")
      || lower.contains("rtx")
      || lower.contains("gtx")
      || lower.contains("quadro")
      || lower.contains("tesla")
      || lower.contains("titan")
   {
      "NVIDIA"
   } else if lower.contains("radeon") || lower.contains("amd") || lower.contains("firepro") {
      "AMD"
   } else if lower.contains("intel") || lower.contains("arc") {
      "Intel"
   } else {
      "Unknown"
   }
}

fn is_series50(name: &str) -> bool {
   let upper = name.to_ascii_uppercase();
   upper.contains("RTX 50") || upper.contains("RTX PRO 50") || upper.contains("BLACKWELL")
}

fn is_nvidia_dlss_capable(vendor: &str, name: &str) -> bool {
   if vendor != "NVIDIA" {
      return false;
   }
   let upper = name.to_ascii_uppercase();
   upper.contains("RTX")
      || upper.contains("TESLA T4")
      || upper.contains(" L4")
      || upper.contains("L40")
      || upper.contains("A10")
      || upper.contains("A40")
      || upper.contains("A100")
      || upper.contains("H100")
}

fn is_amd_compatible(vendor: &str, name: &str, vram_bytes: u64) -> bool {
   if vendor != "AMD" {
      return false;
   }
   let upper = name.to_ascii_uppercase();
   upper.contains("RX 9")
      || upper.contains("RX 8")
      || upper.contains("RX 7")
      || upper.contains("RX 6")
      || upper.contains("RX 5")
      || upper.contains("RADEON RX")
      || upper.contains("RADEON PRO")
      || vram_bytes >= 2 * 1024 * 1024 * 1024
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

// A journal entry is a string from a JSON file in the person's profile, so it is
// data, not a path to follow. An entry resolves only when it lands inside the
// folder it is supposed to be in. Canonicalizing first resolves `..`, junctions
// and symlinks, so a crafted entry cannot step outside after the check. A target
// whose parent folders do not exist yet resolves against its nearest existing
// ancestor plus the remaining plain components.
fn contained(path: &Path, root: &Path) -> Option<PathBuf> {
   let root = root.canonicalize().ok()?;
   let mut current = path.to_path_buf();
   let mut tail: Vec<std::ffi::OsString> = Vec::new();
   loop {
      if let Ok(resolved) = current.canonicalize() {
         let mut resolved = resolved;
         for part in tail.iter().rev() {
            resolved.push(part);
         }
         return resolved.starts_with(&root).then_some(resolved);
      }
      let name = current.file_name()?.to_os_string();
      tail.push(name);
      current = current.parent()?.to_path_buf();
   }
}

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

   // Returns the canonical target once it is recorded, or None when the target
   // is outside the kit - the caller then must not write there either.
   fn remember(&mut self, root: &Path, kit: &Path, target: &Path) -> Option<PathBuf> {
      let target = contained(target, kit)?;
      let target_text = target.to_string_lossy().to_string();
      if self.entries.iter().any(|entry| entry.target == target_text) {
         return Some(target);
      }

      let backup = if target.exists() {
         let folder = root.join("backup");
         if fs::create_dir_all(&folder).is_err() {
            return None;
         }
         let name = format!("{}-{}", self.entries.len(), target.file_name().unwrap_or_default().to_string_lossy());
         let copy = folder.join(name);
         if fs::copy(&target, &copy).is_err() {
            return None;
         }
         Some(copy.to_string_lossy().to_string())
      } else {
         None
      };

      self.entries.push(JournalEntry { target: target_text, backup });
      // Saved before the caller writes: a failed or interrupted install still
      // leaves a journal that Remove can roll back.
      self.save(root);
      Some(target)
   }
}

fn copy_journaled(journal: &mut Journal, root: &Path, kit: &Path, source: &Path, target: &Path) -> Result<(), String> {
   if !source.is_file() {
      return Ok(());
   }
   let target = journal
      .remember(root, kit, target)
      .ok_or_else(|| format!("refusing to write outside the kit: {}", target.display()))?;
   if let Some(parent) = target.parent() {
      fs::create_dir_all(parent).map_err(|error| error.to_string())?;
   }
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

fn patch_ini(journal: &mut Journal, root: &Path, kit: &Path, path: &Path, key: &str, token: &str, present: bool) -> Result<(), String> {
   let path = journal
      .remember(root, kit, path)
      .ok_or_else(|| format!("refusing to edit outside the kit: {}", path.display()))?;
   // "missing" and "unreadable" are not the same: writing back a default for a
   // locked preset would wipe everything but the one edited line.
   let mut text = match fs::read_to_string(&path) {
      Ok(text) => text,
      Err(error) if error.kind() == std::io::ErrorKind::NotFound => String::new(),
      Err(error) => return Err(format!("could not read {}: {error}", path.display())),
   };
   edit_list_line(&mut text, key, token, present);
   fs::write(&path, text).map_err(|error| error.to_string())
}

fn kit_preset(kit: &Path) -> PathBuf {
   kit.join("PrismShadePreset.ini")
}

fn kit_engine_ini(kit: &Path) -> PathBuf {
   kit.join("PrismShadeEngine.ini")
}

fn set_technique(kit: &Path, enabled: bool) -> Result<(), String> {
   let root = root()?;
   let preset = kit_preset(kit);
   if !preset.is_file() {
      return Err(format!("{} is missing", preset.display()));
   }
   let mut journal = Journal::load(&root);
   patch_ini(&mut journal, &root, kit, &preset, "Techniques", TECHNIQUE, enabled)?;
   journal.save(&root);
   Ok(())
}

// ---------------------------------------------------------------------- install

pub fn install(kit: &Path) -> Result<DlssStatus, String> {
   if !kit.join("PrismShadeEngine.dll").is_file() && !kit.join("dxgi.dll").is_file() {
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
   copy_journaled(&mut journal, &root, kit, &addon, &kit.join("dlss5-feed.addon64"))?;
   copy_journaled(
      &mut journal,
      &root,
      kit,
      &effect,
      &kit.join("prismshade-shaders").join("Shaders").join("DLSS5_Feed.fx"),
   )?;

   let neural = neural_dir(&root).join("OptiScaler.dll");
   if neural.is_file() {
      copy_journaled(&mut journal, &root, kit, &neural, &kit.join("winmm.dll"))?;
      let ini = kit.join("OptiScaler.ini");
      let ini = journal
         .remember(&root, kit, &ini)
         .ok_or_else(|| format!("refusing to write outside the kit: {}", ini.display()))?;
      // A fresh OptiScaler reads what it knows and fills the rest; these are the two
      // keys without which the neural pass is off.
      fs::write(
         &ini,
         "[DlssNr]\nEnabled=true\n\n[Upscalers]\nDx12Upscaler=dlss\n\n[ProcessFilter]\nTargetProcessName=auto\n",
      )
      .map_err(|error| format!("could not write {}: {error}", ini.display()))?;
   }

   for runtime in RUNTIMES {
      copy_journaled(&mut journal, &root, kit, &files_dir(&root).join(runtime), &kit.join(runtime))?;
   }

   journal.save(&root);

   let exists = kit_engine_ini(kit).is_file();
   if exists {
      let mut journal = Journal::load(&root);
      patch_ini(&mut journal, &root, kit, &kit_engine_ini(kit), "PreprocessorDefinitions", MV_DEFINITION, true)?;
      journal.save(&root);
   }

   set_technique(kit, true)?;
   Ok(status(Some(kit)))
}

pub fn remove(kit: &Path) -> Result<DlssStatus, String> {
   let root = root()?;
   remove_journal(kit, &root)?;
   Ok(status(Some(kit)))
}

// Undoes what install() wrote. An entry is followed only after it resolves
// inside the kit (a target) or root\backup (a backup): the journal is a file the
// person's own medium-integrity processes can edit.
fn remove_journal(kit: &Path, root: &Path) -> Result<(), String> {
   let journal = Journal::load(root);
   let backups = root.join("backup");
   let mut failures = Vec::new();

   for entry in journal.entries.iter().rev() {
      let Some(target) = contained(Path::new(&entry.target), kit) else {
         eprintln!("dlss5: dropping journal entry outside the kit: {}", entry.target);
         continue;
      };
      match &entry.backup {
         Some(backup) => match contained(Path::new(backup), &backups).filter(|path| path.is_file()) {
            Some(backup) => {
               if let Err(error) = fs::copy(&backup, &target) {
                  failures.push(format!("{}: {error}", target.display()));
               }
            }
            None => eprintln!("dlss5: dropping journal backup outside {}: {backup}", backups.display()),
         },
         None => {
            if let Err(error) = fs::remove_file(&target) {
               if error.kind() != std::io::ErrorKind::NotFound {
                  failures.push(format!("{}: {error}", target.display()));
               }
            }
         }
      }
   }

   if failures.is_empty() {
      let _ = fs::remove_file(journal_path(root));
      let _ = fs::remove_dir_all(backups);
      Ok(())
   } else {
      // Keep the journal and backups so Remove can be pressed again once the
      // file is released; reporting success here would pretend the kit is clean.
      Err(format!(
         "could not restore {} ({}); close anything holding the kit and press Remove again",
         failures[0], failures.len()
      ))
   }
}

pub fn set_enabled(kit: &Path, enabled: bool) -> Result<DlssStatus, String> {
   set_technique(kit, enabled)?;
   Ok(status(Some(kit)))
}

// ----------------------------------------------------------------------- status

pub fn status(kit: Option<&Path>) -> DlssStatus {
   let root = root().unwrap_or_default();
   let gpu = detect_gpu();
   let gpu_name = gpu.name;
   let gpu_vendor = vendor_of_gpu(gpu.vendor_id, &gpu_name).to_string();
   let series50 = gpu_vendor == "NVIDIA" && is_series50(&gpu_name);
   let nvidia_dlss = is_nvidia_dlss_capable(&gpu_vendor, &gpu_name);
   let amd_ok = is_amd_compatible(&gpu_vendor, &gpu_name, gpu.vram_bytes);
   let compatible = series50 || nvidia_dlss || amd_ok;

   let support_level = if series50 {
      "dlss5"
   } else if nvidia_dlss {
      "dlss"
   } else if amd_ok {
      "amd"
   } else {
      "unsupported"
   }
   .to_string();

   let warning = if gpu_name.is_empty() {
      Some("No discrete graphics card was detected. Make sure your NVIDIA or AMD drivers are installed.".to_string())
   } else if series50 || nvidia_dlss || amd_ok {
      None
   } else {
      Some(format!(
         "{} ({}) does not support hardware DLSS/FSR upscaling. An NVIDIA RTX or AMD Radeon RX card is recommended.",
         gpu_name,
         if gpu_vendor == "Unknown" { "unknown vendor" } else { gpu_vendor.as_str() }
      ))
   };

   let feeder = feeder_dir(&root);
   let feeder_downloaded = feeder.join("dlss5-feed.addon64").is_file() && feeder.join("DLSS5_Feed.fx").is_file();
   let neural_downloaded = neural_dir(&root).join("OptiScaler.dll").is_file();

   let runtimes = RUNTIMES
      .iter()
      .map(|name| {
         let present = files_dir(&root).join(name).is_file();
         DlssFile {
            name: (*name).to_string(),
            present,
            detail: if present {
               "supplied".into()
            } else {
               "you provide this one".into()
            },
         }
      })
      .collect::<Vec<_>>();

   let installed = kit.is_some_and(|kit| {
      kit.join("dlss5-feed.addon64").is_file()
         && kit.join("prismshade-shaders").join("Shaders").join("DLSS5_Feed.fx").is_file()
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
      missing.push("DLSS 5 feeder".to_string());
   }
   if !neural_downloaded {
      missing.push("neural runtime".to_string());
   }
   for runtime in &runtimes {
      if !runtime.present {
         missing.push(runtime.name.clone());
      }
   }

   DlssStatus {
      dir: root.to_string_lossy().to_string(),
      gpu_name,
      gpu_vendor,
      series50,
      compatible,
      support_level,
      warning,
      feeder_downloaded,
      feeder_version: FEEDER_VERSION.to_string(),
      neural_downloaded,
      runtimes,
      installed,
      enabled,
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
      fs::create_dir_all(kit.join("prismshade-shaders/Shaders")).unwrap();
      fs::write(kit.join("PrismShadeEngine.dll"), b"dll").unwrap();
      fs::write(
         kit.join("PrismShadeEngine.ini"),
         "[GENERAL]\nEffectSearchPaths=.\\prismshade-shaders\\Shaders\\**\nPresetPath=.\\PrismShadePreset.ini\n",
      )
      .unwrap();
      fs::write(kit.join("PrismShadePreset.ini"), "Techniques=Color@Color.fx\nTechniqueSorting=\n").unwrap();

      download_feeder().expect("feeder download");
      let installed = install(&kit).expect("install");
      assert!(installed.installed);
      assert!(kit.join("dlss5-feed.addon64").is_file());
      assert!(kit.join("prismshade-shaders/Shaders/DLSS5_Feed.fx").is_file());
      assert!(fs::read_to_string(kit.join("PrismShadeEngine.ini")).unwrap().contains(MV_DEFINITION));
      assert!(fs::read_to_string(kit.join("PrismShadePreset.ini")).unwrap().contains(TECHNIQUE));

      let removed = remove(&kit).expect("remove");
      assert!(!removed.installed);
      assert!(!kit.join("dlss5-feed.addon64").exists());
      let preset = fs::read_to_string(kit.join("PrismShadePreset.ini")).unwrap();
      assert!(!preset.contains(TECHNIQUE));
      assert!(preset.contains("Color@Color.fx"));
      assert!(!fs::read_to_string(kit.join("PrismShadeEngine.ini")).unwrap().contains(MV_DEFINITION));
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

   fn scratch(name: &str) -> PathBuf {
      let folder = std::env::temp_dir().join(format!("prismshade-dlss5-{name}-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();
      folder
   }

   #[test]
   fn a_path_is_contained_only_under_its_root() {
      let base = scratch("contained");
      let root = base.join("root");
      fs::create_dir_all(root.join("sub")).unwrap();
      fs::write(root.join("sub/file.txt"), "x").unwrap();
      fs::write(base.join("outside.txt"), "x").unwrap();

      assert!(contained(&root.join("sub/file.txt"), &root).is_some());
      // A file that does not exist yet is checked by its parent.
      assert!(contained(&root.join("sub/new.txt"), &root).is_some());
      // Missing intermediate folders are plain components under the root.
      assert!(contained(&root.join("deep/er/new.txt"), &root).is_some());
      assert!(contained(&base.join("outside.txt"), &root).is_none());
      assert!(contained(&root.join("sub/../sub/file.txt"), &root).is_some());
      assert!(contained(&root.join("..").join("outside.txt"), &root).is_none());
      assert!(contained(&root.join("deep/../../outside.txt"), &root).is_none());
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn a_journal_entry_outside_the_kit_is_not_followed() {
      let base = scratch("journal");
      let kit = base.join("kit");
      let root = base.join("dlss5");
      let backups = root.join("backup");
      fs::create_dir_all(&kit).unwrap();
      fs::create_dir_all(&backups).unwrap();
      fs::write(kit.join("engine.ini"), "current").unwrap();
      fs::write(kit.join("inside.ini"), "current").unwrap();
      fs::write(backups.join("0-engine.ini.bak"), "original").unwrap();
      let outside = base.join("outside.txt");
      fs::write(&outside, "not ours").unwrap();

      let journal = Journal {
         entries: vec![
            JournalEntry { target: outside.to_string_lossy().to_string(), backup: None },
            JournalEntry {
               target: kit.join("engine.ini").to_string_lossy().to_string(),
               backup: Some(backups.join("0-engine.ini.bak").to_string_lossy().to_string()),
            },
            JournalEntry {
               target: kit.join("inside.ini").to_string_lossy().to_string(),
               backup: Some(base.join("not-a-backup").to_string_lossy().to_string()),
            },
         ],
      };
      journal.save(&root);

      remove_journal(&kit, &root).unwrap();

      assert!(outside.is_file(), "a file outside the kit was deleted");
      assert_eq!(fs::read_to_string(kit.join("engine.ini")).unwrap(), "original");
      assert_eq!(
         fs::read_to_string(kit.join("inside.ini")).unwrap(),
         "current",
         "a target whose backup is outside the backup folder was deleted"
      );
      assert!(!journal_path(&root).exists());
      let _ = fs::remove_dir_all(&base);
   }

   #[test]
   fn a_recorded_change_is_in_the_journal_before_the_write_and_a_blocked_restore_keeps_it() {
      let base = scratch("journal-durable");
      let kit = base.join("kit");
      let root = base.join("dlss5");
      fs::create_dir_all(&kit).unwrap();
      fs::write(kit.join("engine.ini"), "original").unwrap();

      let mut journal = Journal::load(&root);
      let target = journal.remember(&root, &kit, &kit.join("engine.ini")).unwrap();
      fs::write(&target, "changed").unwrap();

      let saved = Journal::load(&root);
      assert_eq!(saved.entries.len(), 1);
      assert_eq!(fs::read_to_string(&kit.join("engine.ini")).unwrap(), "changed");

      // A target that cannot be overwritten keeps the journal so Remove can retry.
      fs::remove_file(kit.join("engine.ini")).unwrap();
      fs::create_dir_all(kit.join("engine.ini")).unwrap();
      assert!(remove_journal(&kit, &root).is_err());
      assert!(journal_path(&root).exists());
      assert!(kit.join("engine.ini").is_dir());

      fs::remove_dir_all(kit.join("engine.ini")).unwrap();
      remove_journal(&kit, &root).unwrap();
      assert_eq!(fs::read_to_string(kit.join("engine.ini")).unwrap(), "original");
      assert!(!journal_path(&root).exists());
      let _ = fs::remove_dir_all(&base);
   }
}
