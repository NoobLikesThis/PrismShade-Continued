use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io::{Cursor, Read};
use std::path::{Path, PathBuf};
use std::time::Duration;

use percent_encoding::percent_decode_str;
use serde::{Deserialize, Serialize};

const CATALOG: &str = include_str!("../../public/fx-catalog.json");
const MAX_ARCHIVE_BYTES: u64 = 256 * 1024 * 1024;
const MAX_EXPANDED_BYTES: u64 = 512 * 1024 * 1024;
const MAX_FILE_BYTES: u64 = 64 * 1024 * 1024;

#[derive(Deserialize, Debug)]
#[serde(rename_all = "camelCase")]
pub struct ShaderToInstall {
   pub name: String,
   #[serde(alias = "github_url")]
   pub github_url: String,
}

#[derive(Deserialize)]
struct Catalog {
   effects: Vec<ShaderToInstall>,
}

#[derive(Serialize, Clone, Debug)]
#[serde(rename_all = "camelCase")]
pub struct InstallResult {
   pub installed: Vec<String>,
   pub failed: Vec<FailedShader>,
}

#[derive(Serialize, Clone, Debug)]
#[serde(rename_all = "camelCase")]
pub struct FailedShader {
   pub name: String,
   pub reason: String,
}

#[derive(Clone, Debug)]
struct Source {
   namespace: PathBuf,
   path: PathBuf,
   archive_url: String,
}

impl Source {
   fn installed_path(&self) -> String {
      Path::new("Community").join(&self.namespace).join(&self.path).to_string_lossy().replace('\\', "/")
   }
}

fn valid_component(component: &str) -> bool {
   let stem = component.split('.').next().unwrap_or("").to_ascii_uppercase();
   let reserved = matches!(stem.as_str(), "CON" | "PRN" | "AUX" | "NUL")
      || (stem.len() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && matches!(stem.as_bytes()[3], b'1'..=b'9'));
   !component.is_empty() && component != "." && component != ".." && !reserved
      && !component.ends_with([' ', '.'])
      && !component.chars().any(|c| c.is_control() || "/\\:<>\"|?*".contains(c))
}

fn source_for(shader: &ShaderToInstall) -> Result<Source, String> {
   let tail = shader.github_url.strip_prefix("https://github.com/").ok_or("Expected a GitHub file link")?;
   let encoded: Vec<_> = tail.split('/').collect();
   if encoded.len() < 5 || encoded[2] != "blob" { return Err("Expected a catalog GitHub file link".into()); }
   let parts: Vec<String> = encoded.iter().map(|part| percent_decode_str(part).decode_utf8().map(|part| part.into_owned()).map_err(|_| "Invalid UTF-8 in source link".to_string())).collect::<Result<_, _>>()?;
   if parts.iter().any(|part| !valid_component(part)) { return Err("Invalid source path".into()); }
   let path: PathBuf = parts[4..].iter().collect();
   if path.file_name().and_then(|name| name.to_str()) != Some(&shader.name) || path.extension().and_then(|ext| ext.to_str()) != Some("fx") {
      return Err("Source filename does not match the catalog effect".into());
   }
   Ok(Source {
      namespace: [&parts[0], &parts[1], &parts[3]].iter().collect(),
      path,
      archive_url: format!("https://codeload.github.com/{}/{}/zip/{}", encoded[0], encoded[1], encoded[3]),
   })
}

#[derive(Serialize, Clone)]
#[serde(rename_all = "camelCase")]
pub struct InstallProgress {
   pub collection: String,
   pub index: usize,
   pub total: usize,
}

pub fn install(kit_dir: &Path, shaders: &[ShaderToInstall], progress: Option<&dyn Fn(InstallProgress)>) -> Result<InstallResult, String> {
   let catalog: Catalog = serde_json::from_str(CATALOG).map_err(|error| format!("Invalid bundled catalog: {error}"))?;
   let allowed: BTreeSet<_> = catalog.effects.iter().map(|entry| (entry.name.as_str(), entry.github_url.as_str())).collect();
   let mut packages: BTreeMap<PathBuf, Vec<(String, Source)>> = BTreeMap::new();
   let mut result = InstallResult { installed: Vec::new(), failed: Vec::new() };
   // A selection can name the same effect from more than one list; installing it
   // twice is wasted downloads and a doubled count in the result.
   let mut seen: BTreeSet<(String, String)> = BTreeSet::new();
   // The same file name from two repositories lands on the same path in the kit, so
   // the second copy would overwrite the first after downloading a whole archive for
   // it. One file, once.
   let mut names: BTreeSet<String> = BTreeSet::new();
   for shader in shaders {
      if !seen.insert((shader.name.clone(), shader.github_url.clone())) {
         continue;
      }
      let file = shader.name.rsplit('/').next().unwrap_or(&shader.name).to_ascii_lowercase();
      if !names.insert(file) {
         continue;
      }
      let source = if allowed.contains(&(shader.name.as_str(), shader.github_url.as_str())) {
         source_for(shader)
      } else { Err("This effect is not in the supplied catalog".into()) };
      match source {
         Ok(source) => packages.entry(source.namespace.clone()).or_default().push((shader.name.clone(), source)),
         Err(reason) => result.failed.push(FailedShader { name: shader.name.clone(), reason }),
      }
   }
   // Files already in the kit are left alone, so pressing Install again after a
   // failure resumes where the last run stopped instead of downloading every
   // collection from the beginning again.
   let mut pending = Vec::new();
   for (namespace, effects) in packages {
      let (done, todo): (Vec<_>, Vec<_>) = effects.into_iter().partition(|(_, source)| installed_file(kit_dir, source).is_file());
      result.installed.extend(done.iter().map(|(_, source)| source.installed_path()));
      if !todo.is_empty() { pending.push((namespace, todo)); }
   }

   let total = pending.len();
   if total > 0 {
      if let Some(report) = progress { report(InstallProgress { collection: "Shared ReShade headers".into(), index: 0, total }); }
      if let Err(reason) = ensure_shared_headers(kit_dir) {
         result.failed.extend(pending.into_iter().flat_map(|(_, effects)| effects).map(|(name, _)| FailedShader { name, reason: format!("Shared ReShade headers: {reason}") }));
         return Ok(result);
      }
   }

   // Three collections failing in a row is a network or GitHub problem rather
   // than a bad effect, so the run stops instead of grinding through every
   // collection; what it finished is kept and the next press resumes.
   let mut streak = 0;
   for (index, (namespace, effects)) in pending.into_iter().enumerate() {
      if let Some(report) = progress { report(InstallProgress { collection: namespace.to_string_lossy().replace('\\', "/"), index: index + 1, total }); }
      let sources: Vec<_> = effects.iter().map(|(_, source)| source.clone()).collect();
      let outcome = fetch_archive(&sources[0].archive_url)
         .and_then(|bytes| prepare_package(&bytes, &sources))
         .and_then(|files| write_package(kit_dir, &files, &sources));
      match outcome {
         Ok(()) => {
            streak = 0;
            result.installed.extend(sources.iter().map(Source::installed_path));
         }
         Err(reason) => {
            streak += 1;
            // The collection failed, not each effect in it. One line for the
            // download, then one line per effect it cost, so a count of "failed"
            // reads as effects rather than as repeated copies of the same error.
            result.failed.push(FailedShader {
               name: format!("{} (collection)", effects[0].1.namespace.display()),
               reason: reason.clone(),
            });
            result.failed.extend(effects.into_iter().map(|(name, source)| FailedShader { name: format!("{} ({})", name, source.namespace.display()), reason: reason.clone() }));
            if streak >= 3 {
               result.failed.push(FailedShader { name: "Remaining collections".into(), reason: "Stopped after three collections failed in a row. Press Install again to resume; finished collections are kept.".into() });
               break;
            }
         }
      }
   }
   result.installed.sort();
   result.installed.dedup();
   enable_installed(kit_dir, &result.installed);
   Ok(result)
}

// Where every installed effect lives: the person's own folder, not the kit. The kit
// is replaced on every update; this folder is not, and the controller puts it on
// ReShade's search path beside the kit's library.
fn effects_root(kit_dir: &Path) -> PathBuf {
   match std::env::var_os("LOCALAPPDATA").map(PathBuf::from) {
      Some(profile) => profile.join("PrismShade").join("user-effects"),
      None => kit_dir.join("reshade-shaders/Shaders"),
   }
}

// Where a selected effect lives once installed. write_package puts every selected
// effect under Shaders, so a check that omits it never finds the file that is there.
fn installed_file(kit_dir: &Path, source: &Source) -> PathBuf {
   effects_root(kit_dir).join("Shaders").join(source.installed_path())
}

// The overlay only mirrors the effects its preset names, so an installed effect
// has to join the preset or it never appears in game. Installing is the person
// saying they want it; enabling it here is the same statement.
fn preset_path(kit_dir: &Path) -> std::path::PathBuf {
   let default = kit_dir.join("PrismShadePreset.ini");
   let Ok(config) = fs::read_to_string(kit_dir.join("ReShade.ini")) else {
      return default;
   };
   for line in config.lines() {
      if let Some(value) = line.strip_prefix("PresetPath=") {
         let value = value.trim();
         if value.is_empty() {
            break;
         }
         let candidate = std::path::Path::new(value);
         return if candidate.is_absolute() { candidate.to_path_buf() } else { kit_dir.join(candidate) };
      }
   }
   default
}

fn first_technique(source: &str) -> Option<String> {
   for line in source.lines() {
      let line = line.trim_start();
      let Some(rest) = line.strip_prefix("technique ") else {
         continue;
      };
      let name: String = rest.chars().take_while(|c| c.is_ascii_alphanumeric() || *c == '_').collect();
      if !name.is_empty() {
         return Some(name);
      }
   }
   None
}

fn add_preset_token(text: &mut String, token: &str) -> bool {
   let key = "Techniques=";
   let mut line_start = 0;
   while line_start <= text.len() {
      let line_end = text[line_start..].find('\n').map(|at| line_start + at).unwrap_or(text.len());
      let line = &text[line_start..line_end];
      if let Some(rest) = line.strip_prefix(key) {
         if rest.split(',').map(str::trim).any(|item| item == token) {
            return false;
         }
         let value_start = line_start + key.len();
         let value_end = value_start + rest.len();
         let mut value = rest.to_string();
         if !value.trim().is_empty() && !value.trim_end().ends_with(',') {
            value.push(',');
         }
         value.push_str(token);
         text.replace_range(value_start..value_end, &value);
         return true;
      }
      if line_end == text.len() {
         break;
      }
      line_start = line_end + 1;
   }
   if !text.is_empty() && !text.ends_with('\n') {
      text.push('\n');
   }
   text.push_str(key);
   text.push_str(token);
   text.push('\n');
   true
}

fn enable_installed(kit_dir: &Path, installed: &[String]) {
   let preset = preset_path(kit_dir);
   let Ok(mut text) = fs::read_to_string(&preset) else {
      return;
   };
   let mut changed = false;
   for relative in installed {
      let path = effects_root(kit_dir).join("Shaders").join(relative);
      let Ok(source) = fs::read_to_string(&path) else {
         continue;
      };
      let Some(name) = first_technique(&source) else {
         continue;
      };
      let Some(file) = path.file_name().and_then(|value| value.to_str()) else {
         continue;
      };
      if add_preset_token(&mut text, &format!("{name}@{file}")) {
         changed = true;
      }
   }
   if changed {
      let _ = fs::write(preset, text);
   }
}

fn ensure_shared_headers(kit_dir: &Path) -> Result<(), String> {
   let revision = "fd0022170615ce0d8162d219bff07232fa6dd84f";
   let source = Source {
      namespace: Path::new("crosire/reshade-shaders").join(revision),
      path: PathBuf::new(),
      archive_url: format!("https://codeload.github.com/crosire/reshade-shaders/zip/{revision}"),
   };
   let header_root = effects_root(kit_dir).join("Shaders/Community").join(&source.namespace).join("Shaders");
   if header_root.join("ReShade.fxh").is_file() && header_root.join("ReShadeUI.fxh").is_file() { return Ok(()); }
   let bytes = fetch_archive(&source.archive_url)?;
   let files = prepare_package(&bytes, &[source.clone()])?;
   for required in ["ReShade.fxh", "ReShadeUI.fxh"] {
      if !files.iter().any(|(path, _)| path.file_name().is_some_and(|name| name == required)) {
         return Err(format!("The shared header archive has no {required}"));
      }
   }
   write_package(kit_dir, &files, &[source])
}

fn fetch_archive(url: &str) -> Result<Vec<u8>, String> {
   let agent = ureq::AgentBuilder::new().timeout(Duration::from_secs(60)).build();
   let response = agent.get(url).set("User-Agent", "PrismShade-Effects/0.1").call().map_err(|error| format!("Collection download failed: {error}"))?;
   let mut bytes = Vec::new();
   response.into_reader().take(MAX_ARCHIVE_BYTES + 1).read_to_end(&mut bytes).map_err(|error| format!("Collection download interrupted: {error}"))?;
   if bytes.len() as u64 > MAX_ARCHIVE_BYTES { return Err("Collection exceeds the 256 MiB download limit".into()); }
   Ok(bytes)
}

fn prepare_package(bytes: &[u8], sources: &[Source]) -> Result<Vec<(PathBuf, Vec<u8>)>, String> {
   let source = sources.first().ok_or("No effects selected")?;
   let mut archive = zip::ZipArchive::new(Cursor::new(bytes)).map_err(|error| format!("Invalid collection archive: {error}"))?;
   if archive.len() > 30000 { return Err("Collection has too many files".into()); }
   let selected: BTreeSet<_> = sources.iter().filter(|source| !source.path.as_os_str().is_empty()).map(|source| source.path.clone()).collect();
   let mut found = BTreeSet::new();
   let mut destinations = BTreeSet::new();
   let mut files = Vec::new();
   let mut expanded = 0u64;
   for index in 0..archive.len() {
      let mut file = archive.by_index(index).map_err(|error| format!("Archive entry: {error}"))?;
      if file.is_dir() { continue; }
      if file.unix_mode().is_some_and(|mode| mode & 0o170000 == 0o120000) { return Err("Collection contains a symbolic link".into()); }
      let path = file.enclosed_name().ok_or("Collection contains a path outside its folder")?;
      let components: Vec<_> = path.iter().map(|part| part.to_string_lossy().into_owned()).collect();
      if components.len() < 2 || components.iter().any(|part| !valid_component(part)) { return Err("Collection contains an unsupported file path".into()); }
      let relative: PathBuf = components[1..].iter().collect();
      expanded = expanded.checked_add(file.size()).ok_or("Collection size overflow")?;
      if expanded > MAX_EXPANDED_BYTES { return Err("Collection exceeds the 512 MiB unpacked limit".into()); }
      let extension = relative.extension().and_then(|ext| ext.to_str()).unwrap_or("").to_ascii_lowercase();
      let name = relative.file_name().unwrap().to_string_lossy().to_ascii_lowercase();
      let is_license = ["license", "licence", "copying", "copyright", "notice", "authors"].iter().any(|prefix| name.starts_with(prefix));
      let is_texture = matches!(extension.as_str(), "png" | "jpg" | "jpeg" | "dds" | "bmp" | "tga" | "gif" | "cube");
      let root = if selected.contains(&relative) { found.insert(relative.clone()); "Shaders" }
         else if extension == "fxh" { "Shaders" }
         else if is_texture && !selected.is_empty() { "Textures" }
         else if is_license { "Licenses" }
         else { continue };
      if file.size() > MAX_FILE_BYTES { return Err(format!("{} exceeds the 64 MiB file limit", relative.display())); }
      let destination = Path::new(root).join("Community").join(&source.namespace).join(&relative);
      let key = destination.to_string_lossy().to_lowercase();
      if !destinations.insert(key) { return Err("Collection has conflicting Windows file paths".into()); }
      let mut contents = Vec::new();
      file.by_ref().take(MAX_FILE_BYTES + 1).read_to_end(&mut contents).map_err(|error| format!("Could not read {}: {error}", relative.display()))?;
      if contents.len() as u64 > MAX_FILE_BYTES || contents.len() as u64 != file.size() { return Err("Collection file size mismatch".into()); }
      files.push((destination, contents));
   }
   if found != selected { return Err("Some selected effects are no longer present at their catalog paths".into()); }
   Ok(files)
}

fn write_package(kit_dir: &Path, files: &[(PathBuf, Vec<u8>)], sources: &[Source]) -> Result<(), String> {
   // The package paths already carry "Shaders/..." and "Textures/..."; the root is the
   // user's folder, so a reinstall replaces the kit without touching a single effect.
   let root = effects_root(kit_dir);
   for (relative, contents) in files {
      let destination = root.join(relative);
      fs::create_dir_all(destination.parent().unwrap()).map_err(|error| format!("Could not create collection folder: {error}"))?;
      fs::write(&destination, contents).map_err(|error| format!("Could not save {}: {error}", relative.display()))?;
   }
   let provenance = root.join("Licenses/Community").join(&sources[0].namespace).join("PrismShade-source.json");
   fs::create_dir_all(provenance.parent().unwrap()).map_err(|error| error.to_string())?;
   let metadata = serde_json::json!({ "archive": sources[0].archive_url, "effects": sources.iter().map(|source| source.path.to_string_lossy()).collect::<Vec<_>>(), "licenseStatus": "Upstream terms apply; catalog inclusion is not a redistribution grant" });
   fs::write(provenance, serde_json::to_vec_pretty(&metadata).map_err(|error| error.to_string())?).map_err(|error| error.to_string())?;
   Ok(())
}

pub fn list_installed(kit_dir: &Path) -> Vec<String> {
   fn collect(root: &Path, directory: &Path, names: &mut Vec<String>) {
      let Ok(entries) = fs::read_dir(directory) else { return };
      for entry in entries.flatten() {
         let Ok(kind) = entry.file_type() else { continue };
         if kind.is_dir() { collect(root, &entry.path(), names); }
         else if kind.is_file() && entry.path().extension().is_some_and(|ext| ext == "fx") {
            if let Ok(path) = entry.path().strip_prefix(root) { names.push(path.to_string_lossy().replace('\\', "/")); }
         }
      }
   }
   // Both roots: the kit's own library, and everything installed since.
   let mut names = Vec::new();
   for root in [effects_root(kit_dir), kit_dir.join("reshade-shaders/Shaders")] {
      if !root.is_dir() {
         continue;
      }
      collect(&root, &root, &mut names);
   }
   names.sort();
   names.dedup();
   names
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn discovers_bundled_and_nested_effects_without_replacing_the_preset() {
      let dir = std::env::temp_dir().join(format!("prismshade-effects-{}", std::process::id()));
      let nested = dir.join("reshade-shaders/Shaders/Community");
      fs::create_dir_all(&nested).unwrap();
      fs::write(nested.join("Community.fx"), "technique Community {}").unwrap();
      fs::write(nested.parent().unwrap().join("PrismShadeColor.fx"), "technique Color {}").unwrap();
      fs::write(dir.join("PrismShadePreset.ini"), "Techniques=MySavedLook").unwrap();
      // The list covers two roots: the kit's own library and the person's installed
      // effects. Only the kit half is under this test's control.
      let listed = list_installed(&dir);
      assert!(listed.contains(&"Community/Community.fx".to_string()));
      assert!(listed.contains(&"PrismShadeColor.fx".to_string()));
      assert!(install(&dir, &[], None).unwrap().failed.is_empty());
      assert_eq!(fs::read_to_string(dir.join("PrismShadePreset.ini")).unwrap(), "Techniques=MySavedLook");
      fs::remove_dir_all(dir).unwrap();
   }
}

#[cfg(test)]
mod collection_tests {
   use super::*;
   use std::io::{Cursor, Write};

   fn archive(files: &[(&str, &[u8])]) -> Vec<u8> {
      let mut zip = zip::ZipWriter::new(Cursor::new(Vec::new()));
      for (name, bytes) in files {
         zip.start_file(*name, zip::write::SimpleFileOptions::default()).unwrap();
         zip.write_all(bytes).unwrap();
      }
      zip.finish().unwrap().into_inner()
   }

   #[test]
   fn parses_every_catalog_file_link_and_preserves_encoded_names() {
      let catalog: Catalog = serde_json::from_str(CATALOG).unwrap();
      assert_eq!(catalog.effects.len(), 2049);
      for effect in catalog.effects {
         let source = source_for(&effect).unwrap_or_else(|error| panic!("{}: {error}", effect.github_url));
         assert!(source.archive_url.starts_with("https://codeload.github.com/"));
         assert_eq!(source.path.file_name().unwrap().to_str().unwrap(), effect.name);
      }
   }

   #[test]
   fn rejects_unlisted_sources_before_any_network_request() {
      let dir = std::env::temp_dir().join("prismshade-unlisted-effects");
      let result = install(&dir, &[ShaderToInstall { name: "Outside.fx".into(), github_url: "https://github.com/elsewhere/repo/blob/main/Outside.fx".into() }], None).unwrap();
      assert!(result.installed.is_empty());
      assert!(result.failed[0].reason.contains("catalog"));
   }

   #[test]
   fn stages_selected_effects_headers_textures_and_licenses_without_extra_effects() {
      let selected = ShaderToInstall { name: "Color.fx".into(), github_url: "https://github.com/example/effects/blob/main/Shaders/Color.fx".into() };
      let source = source_for(&selected).unwrap();
      let bytes = archive(&[
         ("effects-main/Shaders/Color.fx", b"#include \"Common.fxh\""),
         ("effects-main/Shaders/Common.fxh", b"header"),
         ("effects-main/Shaders/Other.fx", b"unselected"),
         ("effects-main/Textures/LUT.png", b"texture"),
         ("effects-main/LICENSE", b"license text"),
         ("effects-main/tool.exe", b"executable"),
      ]);
      // Package paths are built with the platform's separator, so the comparisons run
      // on a slash form rather than on a Windows backslash string.
      let files = prepare_package(&bytes, &[source]).unwrap();
      let paths: Vec<String> = files.iter().map(|(path, _)| path.to_string_lossy().replace('\\', "/")).collect();
      assert!(paths.iter().any(|path| path.ends_with("Shaders/Color.fx")));
      assert!(paths.iter().any(|path| path.ends_with("Shaders/Common.fxh")));
      assert!(paths.iter().any(|path| path.ends_with("Textures/LUT.png")));
      assert!(paths.iter().any(|path| path.ends_with("LICENSE")));
      assert!(!paths.iter().any(|path| path.contains("Other.fx")));
      assert!(!files.iter().any(|(path, _)| path.to_string_lossy().contains("tool.exe")));
   }

   #[test]
   fn rejects_traversal_and_missing_effects_before_writing() {
      let effect = ShaderToInstall { name: "Color.fx".into(), github_url: "https://github.com/example/effects/blob/main/Shaders/Color.fx".into() };
      let source = source_for(&effect).unwrap();
      let bytes = archive(&[("effects-main/../../escape.fxh", b"bad")]);
      assert!(prepare_package(&bytes, &[source.clone()]).is_err());
      let missing = archive(&[("effects-main/Shaders/Common.fxh", b"header")]);
      assert!(prepare_package(&missing, &[source]).is_err());
      assert!(source_for(&ShaderToInstall { name: "Color.fx".into(), github_url: "https://github.com/example/effects/blob/main/%2e%2e/Color.fx".into() }).is_err());
   }

   #[test]
   fn isolates_identical_names_by_repository_and_reference() {
      let make = |repo| source_for(&ShaderToInstall { name: "Color.fx".into(), github_url: format!("https://github.com/example/{repo}/blob/main/Color.fx") }).unwrap();
      assert_ne!(make("first").installed_path(), make("second").installed_path());
   }
}
