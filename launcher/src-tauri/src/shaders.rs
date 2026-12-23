use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::fs;
use std::io::{Cursor, Read};
use std::path::{Component, Path, PathBuf};
use std::time::Duration;

use percent_encoding::{percent_decode_str, utf8_percent_encode, AsciiSet, CONTROLS};
use serde::{Deserialize, Serialize};

const CATALOG: &str = include_str!("../../public/fx-catalog.json");
const MAX_ARCHIVE_BYTES: u64 = 256 * 1024 * 1024;
const MAX_EXPANDED_BYTES: u64 = 512 * 1024 * 1024;
const MAX_FILE_BYTES: u64 = 64 * 1024 * 1024;
const MAX_TREE_BYTES: u64 = 16 * 1024 * 1024;
const USER_AGENT: &str = "PrismShade-Effects/0.1";

// Everything except unreserved path bytes is escaped for raw.githubusercontent.com;
// catalog paths contain spaces and brackets often enough that leaving them raw breaks.
const PATH_SEGMENT: &AsciiSet = &CONTROLS
   .add(b' ')
   .add(b'"')
   .add(b'#')
   .add(b'%')
   .add(b'<')
   .add(b'>')
   .add(b'?')
   .add(b'`')
   .add(b'{')
   .add(b'}')
   .add(b'[')
   .add(b']');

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
   raw_base: String,
   owner: String,
   repo: String,
   reference: String,
}

impl Source {
   fn installed_path(&self) -> String {
      Path::new("Community").join(&self.namespace).join(&self.path).to_string_lossy().replace('\\', "/")
   }

   fn raw_url(&self, path: &Path) -> String {
      format!("{}{}", self.raw_base, encode_path(path))
   }
}

fn encode_segment(value: &str) -> String {
   utf8_percent_encode(value, PATH_SEGMENT).to_string()
}

fn encode_path(path: &Path) -> String {
   path.components()
      .filter_map(|component| match component {
         Component::Normal(part) => Some(encode_segment(&part.to_string_lossy())),
         _ => None,
      })
      .collect::<Vec<_>>()
      .join("/")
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
   let raw_base = format!(
      "https://raw.githubusercontent.com/{}/{}/{}/",
      encode_segment(&parts[0]),
      encode_segment(&parts[1]),
      encode_segment(&parts[3])
   );
   Ok(Source {
      namespace: [&parts[0], &parts[1], &parts[3]].iter().collect(),
      path,
      archive_url: format!("https://codeload.github.com/{}/{}/zip/{}", encoded[0], encoded[1], encoded[3]),
      raw_base,
      owner: parts[0].clone(),
      repo: parts[1].clone(),
      reference: parts[3].clone(),
   })
}

#[derive(Serialize, Clone)]
#[serde(rename_all = "camelCase")]
pub struct InstallProgress {
   pub collection: String,
   pub index: usize,
   pub total: usize,
}

#[derive(Clone)]
struct Downloaded {
   root: &'static str,
   path: PathBuf,
   bytes: Vec<u8>,
}

impl Downloaded {
   fn key(&self) -> String {
      format!("{}:{}", self.root, self.path.to_string_lossy().replace('\\', "/").to_lowercase())
   }
}

fn file_key(root: &str, path: &Path) -> String {
   format!("{}:{}", root, path.to_string_lossy().replace('\\', "/").to_lowercase())
}

fn normalize_join(base: &Path, relative: &str) -> Option<PathBuf> {
   let mut parts: Vec<String> = Vec::new();
   for component in base.components() {
      if let Component::Normal(part) = component {
         parts.push(part.to_string_lossy().into_owned());
      }
   }
   for component in relative.replace('\\', "/").split('/') {
      match component {
         "" | "." => {}
         ".." => {
            parts.pop()?;
         }
         part => parts.push(part.to_string()),
      }
   }
   if parts.is_empty() { None } else { Some(parts.iter().collect()) }
}

fn ancestor_dirs(path: &Path) -> Vec<PathBuf> {
   let mut dirs = Vec::new();
   let mut current = path.parent();
   while let Some(dir) = current {
      dirs.push(dir.to_path_buf());
      current = dir.parent();
   }
   dirs.push(PathBuf::new());
   dirs
}

fn candidate_paths(current: &Path, relative: &str, texture: bool) -> Vec<PathBuf> {
   let mut out = Vec::new();
   let mut push = |candidate: PathBuf| {
      if !out.contains(&candidate) { out.push(candidate); }
   };
   for dir in ancestor_dirs(current) {
      if let Some(candidate) = normalize_join(&dir, relative) { push(candidate); }
      if texture {
         let components: Vec<String> = dir.components().filter_map(|component| match component {
            Component::Normal(part) => Some(part.to_string_lossy().into_owned()),
            _ => None,
         }).collect();
         for index in 0..components.len() {
            if components[index].eq_ignore_ascii_case("shaders") {
               let mut replaced = components.clone();
               replaced[index] = "Textures".into();
               let root: PathBuf = replaced.iter().collect();
               if let Some(candidate) = normalize_join(&root, relative) { push(candidate); }
            }
         }
      }
   }
   if texture {
      for root in ["Textures", "textures", "reshade-shaders/Textures", "reshade-shaders/textures"] {
         if let Some(candidate) = normalize_join(Path::new(root), relative) { push(candidate); }
      }
   }
   out
}

fn extract_includes(text: &str) -> Vec<String> {
   let mut includes = Vec::new();
   for line in text.lines() {
      let trimmed = line.trim_start();
      if !trimmed.starts_with("#include") { continue; }
      let rest = &trimmed["#include".len()..];
      let Some(start) = rest.find('"') else { continue; };
      let rest = &rest[start + 1..];
      let Some(end) = rest.find('"') else { continue; };
      let name = rest[..end].trim();
      if !name.is_empty() { includes.push(name.to_string()); }
   }
   includes
}

fn extract_texture_refs(text: &str) -> Vec<String> {
   let mut refs = Vec::new();
   let mut parts = text.split('"');
   let _ = parts.next();
   while let Some(value) = parts.next() {
      let _ = parts.next();
      let value = value.trim();
      if value.is_empty() || value.len() > 260 || value.contains('\n') || value.contains('\r') || value.contains('\0') { continue; }
      if value.contains("://") || value.contains(':') { continue; }
      let lower = value.to_ascii_lowercase();
      let is_texture = [".png", ".jpg", ".jpeg", ".dds", ".bmp", ".tga", ".gif", ".cube"].iter().any(|extension| lower.ends_with(extension));
      if is_texture && !refs.iter().any(|seen: &String| seen.eq_ignore_ascii_case(value)) {
         refs.push(value.to_string());
      }
   }
   refs
}

fn is_shared_header(name: &str) -> bool {
   let base = name.replace('\\', "/").rsplit('/').next().unwrap_or(name).to_ascii_lowercase();
   matches!(base.as_str(), "reshade.fxh" | "reshadeui.fxh" | "reshadepreprocessor.fxh" | "reshadeaddon.fxh" | "blending.fxh" | "displaydepth_l10n.fxh" | "drawtext.fxh" | "macros.fxh" | "tridither.fxh")
}

fn read_limited(reader: impl Read, limit: u64, what: &str) -> Result<Vec<u8>, String> {
   let mut bytes = Vec::new();
   reader.take(limit + 1).read_to_end(&mut bytes).map_err(|error| format!("{what}: {error}"))?;
   if bytes.len() as u64 > limit { return Err(format!("{what} exceeds its size limit")); }
   Ok(bytes)
}

fn try_fetch(agent: &ureq::Agent, url: &str, limit: u64, what: &str) -> Result<Option<Vec<u8>>, String> {
   match agent.get(url).set("User-Agent", USER_AGENT).call() {
      Ok(response) => Ok(Some(read_limited(response.into_reader(), limit, what)?)),
      Err(ureq::Error::Status(404, _)) => Ok(None),
      Err(error) => Err(format!("{what} failed: {error}")),
   }
}

struct RepoTree {
   entries: Option<Vec<String>>,
   loaded: bool,
}

impl RepoTree {
   fn new() -> Self {
      Self { entries: None, loaded: false }
   }

   fn load(&mut self, agent: &ureq::Agent, source: &Source) {
      if self.loaded { return; }
      self.loaded = true;
      let url = format!(
         "https://api.github.com/repos/{}/{}/git/trees/{}?recursive=1",
         encode_segment(&source.owner),
         encode_segment(&source.repo),
         encode_segment(&source.reference)
      );
      let Ok(response) = agent.get(&url).set("User-Agent", USER_AGENT).set("Accept", "application/vnd.github+json").call() else { return; };
      let Ok(bytes) = read_limited(response.into_reader(), MAX_TREE_BYTES, "Collection listing") else { return; };
      let Ok(value) = serde_json::from_slice::<serde_json::Value>(&bytes) else { return; };
      let Some(entries) = value.get("tree").and_then(|tree| tree.as_array()) else { return; };
      let paths = entries.iter().filter_map(|entry| {
         let kind = entry.get("type").and_then(|kind| kind.as_str())?;
         if kind != "blob" { return None; }
         entry.get("path").and_then(|path| path.as_str()).map(str::to_string)
      }).collect::<Vec<_>>();
      self.entries = Some(paths);
   }

   fn find_include(&mut self, agent: &ureq::Agent, source: &Source, include: &str) -> Option<PathBuf> {
      self.load(agent, source);
      let wanted = include.replace('\\', "/").to_ascii_lowercase();
      let suffix = format!("/{wanted}");
      let entries = self.entries.as_ref()?;
      entries.iter()
         .filter(|path| {
            let lower = path.to_ascii_lowercase();
            lower == wanted || lower.ends_with(&suffix)
         })
         .min_by_key(|path| path.len())
         .map(PathBuf::from)
   }

   fn find_texture(&mut self, agent: &ureq::Agent, source: &Source, texture: &str) -> Option<PathBuf> {
      self.load(agent, source);
      let name = texture.replace('\\', "/").rsplit('/').next().unwrap_or(texture).to_ascii_lowercase();
      let entries = self.entries.as_ref()?;
      entries.iter()
         .filter(|path| {
            let lower = path.to_ascii_lowercase();
            lower.rsplit('/').next() == Some(name.as_str())
         })
         .min_by_key(|path| {
            let lower = path.to_ascii_lowercase();
            (!lower.contains("/textures/"), path.len())
         })
         .map(PathBuf::from)
   }
}

fn fetch_resolved(
   agent: &ureq::Agent,
   source: &Source,
   candidates: &[PathBuf],
   tree: &mut RepoTree,
   fallback: Option<&str>,
   texture: bool,
) -> Result<Option<(PathBuf, Option<Vec<u8>>)>, String> {
   for candidate in candidates {
      if let Some(bytes) = try_fetch(agent, &source.raw_url(candidate), MAX_FILE_BYTES, "Effect file download")? {
         return Ok(Some((candidate.clone(), Some(bytes))));
      }
   }
   let Some(needle) = fallback else { return Ok(None); };
   let found = if texture {
      tree.find_texture(agent, source, needle)
   } else {
      tree.find_include(agent, source, needle)
   };
   let Some(path) = found else { return Ok(None); };
   let bytes = try_fetch(agent, &source.raw_url(&path), MAX_FILE_BYTES, "Effect file download")?;
   Ok(bytes.map(|bytes| (path, Some(bytes))))
}

fn fetch_effect(
   agent: &ureq::Agent,
   source: &Source,
   tree: &mut RepoTree,
   cache: &BTreeMap<String, Downloaded>,
) -> Result<Vec<Downloaded>, String> {
   let mut local: BTreeMap<String, Downloaded> = BTreeMap::new();
   let mut seen: BTreeSet<String> = BTreeSet::new();
   let mut queue: VecDeque<(PathBuf, Option<Vec<u8>>)> = VecDeque::new();
   queue.push_back((source.path.clone(), None));

   while let Some((path, prefetched)) = queue.pop_front() {
      let key = file_key("Shaders", &path);
      if seen.contains(&key) || cache.contains_key(&key) || local.contains_key(&key) { continue; }
      seen.insert(key);
      let bytes = match prefetched {
         Some(bytes) => bytes,
         None => match try_fetch(agent, &source.raw_url(&path), MAX_FILE_BYTES, "Effect file download")? {
            Some(bytes) => bytes,
            None if path == source.path => return Err("Effect is no longer present at its catalog path".into()),
            None => continue,
         },
      };
      let text = String::from_utf8_lossy(&bytes).into_owned();
      local.insert(file_key("Shaders", &path), Downloaded { root: "Shaders", path: path.clone(), bytes });

      for include in extract_includes(&text) {
         if is_shared_header(&include) { continue; }
         let candidates = candidate_paths(&path, &include, false);
         if candidates.iter().any(|candidate| {
            let key = file_key("Shaders", candidate);
            seen.contains(&key) || cache.contains_key(&key) || local.contains_key(&key)
         }) {
            continue;
         }
         if let Some((resolved, bytes)) = fetch_resolved(agent, source, &candidates, tree, Some(&include), false)? {
            if !seen.contains(&file_key("Shaders", &resolved)) && !cache.contains_key(&file_key("Shaders", &resolved)) {
               queue.push_back((resolved, bytes));
            }
         }
      }

      for texture in extract_texture_refs(&text) {
         let candidates = candidate_paths(&path, &texture, true);
         if candidates.iter().any(|candidate| {
            let key = file_key("Textures", candidate);
            cache.contains_key(&key) || local.contains_key(&key)
         }) {
            continue;
         }
         if let Some((resolved, bytes)) = fetch_resolved(agent, source, &candidates, tree, Some(&texture), true)? {
            let key = file_key("Textures", &resolved);
            if let Some(bytes) = bytes {
               if !cache.contains_key(&key) && !local.contains_key(&key) {
                  local.insert(key, Downloaded { root: "Textures", path: resolved, bytes });
               }
            }
         }
      }
   }
   Ok(local.into_values().collect())
}

fn probe_licenses(agent: &ureq::Agent, source: &Source) -> Vec<Downloaded> {
   let mut found = Vec::new();
   for name in ["LICENSE", "LICENSE.md", "LICENSE.txt", "COPYING"] {
      let path = PathBuf::from(name);
      match try_fetch(agent, &source.raw_url(&path), 1024 * 1024, "License download") {
         Ok(Some(bytes)) => found.push(Downloaded { root: "Licenses", path, bytes }),
         _ => {}
      }
   }
   found
}

pub fn install(kit_dir: &Path, shaders: &[ShaderToInstall], progress: Option<&dyn Fn(InstallProgress)>) -> Result<InstallResult, String> {
   let catalog: Catalog = serde_json::from_str(CATALOG).map_err(|error| format!("Invalid bundled catalog: {error}"))?;
   let allowed: BTreeSet<_> = catalog.effects.iter().map(|entry| (entry.name.as_str(), entry.github_url.as_str())).collect();
   let mut packages: BTreeMap<PathBuf, Vec<(String, Source)>> = BTreeMap::new();
   let mut result = InstallResult { installed: Vec::new(), failed: Vec::new() };
   // A selection can name the same effect from more than one list; installing it
   // twice is wasted downloads and a doubled count in the result.
   let mut seen: BTreeSet<(String, String)> = BTreeSet::new();
   for shader in shaders {
      if !seen.insert((shader.name.clone(), shader.github_url.clone())) { continue; }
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
   let agent = ureq::AgentBuilder::new().timeout(Duration::from_secs(60)).build();
   if total > 0 {
      if let Some(report) = progress { report(InstallProgress { collection: "Shared FX headers".into(), index: 0, total }); }
      if let Err(reason) = ensure_shared_headers(&agent, kit_dir) {
         result.failed.extend(pending.into_iter().flat_map(|(_, effects)| effects).map(|(name, _)| FailedShader { name, reason: format!("Shared FX headers: {reason}") }));
         return Ok(result);
      }
   }

   // Three collections failing in a row is a network or GitHub problem rather
   // than a bad effect, so the run stops instead of grinding through every
   // collection; what it finished is kept and the next press resumes.
   let mut streak = 0;
   for (index, (namespace, effects)) in pending.into_iter().enumerate() {
      if let Some(report) = progress { report(InstallProgress { collection: namespace.to_string_lossy().replace('\\', "/"), index: index + 1, total }); }
      let mut tree = RepoTree::new();
      let mut namespace_files: BTreeMap<String, Downloaded> = BTreeMap::new();
      let mut installed_sources: Vec<Source> = Vec::new();
      let mut failed: Vec<FailedShader> = Vec::new();
      if let Some((_, first)) = effects.first() {
         // Licences already written for this collection stay on disk; probing
         // again only spends four requests on a resumed collection.
         if !licenses_present(&effects_root(kit_dir).join("Licenses/Community"), &namespace) {
            for license in probe_licenses(&agent, first) {
               namespace_files.insert(license.key(), license);
            }
         }
      }
      for (name, source) in effects {
         match fetch_effect(&agent, &source, &mut tree, &namespace_files) {
            Ok(files) => {
               for file in files { namespace_files.insert(file.key(), file); }
               installed_sources.push(source);
            }
            Err(reason) => {
               failed.push(FailedShader { name: format!("{} ({})", name, namespace.display()), reason });
            }
         }
      }
      if !installed_sources.is_empty() {
         let files: Vec<(PathBuf, Vec<u8>)> = namespace_files.into_values().map(|file| {
            let relative = Path::new(file.root).join("Community").join(&namespace).join(&file.path);
            (relative, file.bytes)
         }).collect();
         match write_package(kit_dir, &files, &installed_sources) {
            Ok(()) => {
               streak = 0;
               result.installed.extend(installed_sources.iter().map(Source::installed_path));
               result.failed.extend(failed);
            }
            Err(reason) => {
               streak += 1;
               let reason = format!("Could not save collection: {reason}");
               result.failed.extend(installed_sources.into_iter().map(|source| FailedShader { name: source.installed_path(), reason: reason.clone() }));
               result.failed.extend(failed.into_iter().map(|mut failure| {
                  failure.reason = format!("{reason}; {}", failure.reason);
                  failure
               }));
            }
         }
      } else if !failed.is_empty() {
         streak += 1;
         result.failed.extend(failed);
      }
      if streak >= 3 {
         result.failed.push(FailedShader { name: "Remaining collections".into(), reason: "Stopped after three collections failed in a row. Press Install again to resume; finished collections are kept.".into() });
         break;
      }
   }
   result.installed.sort();
   result.installed.dedup();
   Ok(result)
}

// Where every installed effect lives: the person's own folder, not the kit. The kit
// is replaced on every update; this folder is not, and the controller puts it on
// the engine's search path beside the kit's library.
fn effects_root(kit_dir: &Path) -> PathBuf {
   match std::env::var_os("LOCALAPPDATA").map(PathBuf::from) {
      Some(profile) => profile.join("PrismShade").join("user-effects"),
      None => kit_dir.join("prismshade-shaders"),
   }
}

fn licenses_present(root: &Path, namespace: &Path) -> bool {
   let Ok(entries) = fs::read_dir(root.join(namespace)) else { return false; };
   entries.flatten().any(|entry| {
      let name = entry.file_name().to_string_lossy().to_ascii_lowercase();
      ["license", "licence", "copying", "copyright", "notice", "authors"].iter().any(|prefix| name.starts_with(prefix))
   })
}

// Where a selected effect lives once installed. write_package puts every selected
// effect under Shaders, so a check that omits it never finds the file that is there.
fn installed_file(kit_dir: &Path, source: &Source) -> PathBuf {
   effects_root(kit_dir).join("Shaders").join(source.installed_path())
}

fn ensure_shared_headers(agent: &ureq::Agent, kit_dir: &Path) -> Result<(), String> {
   let revision = "fd0022170615ce0d8162d219bff07232fa6dd84f";
   let source = Source {
      namespace: Path::new("crosire/reshade-shaders").join(revision),
      path: PathBuf::new(),
      archive_url: format!("https://codeload.github.com/crosire/reshade-shaders/zip/{revision}"),
      raw_base: format!("https://raw.githubusercontent.com/crosire/reshade-shaders/{revision}/"),
      owner: "crosire".into(),
      repo: "reshade-shaders".into(),
      reference: revision.into(),
   };
   let header_root = effects_root(kit_dir).join("Shaders/Community").join(&source.namespace).join("Shaders");
   if header_root.join("ReShade.fxh").is_file() && header_root.join("ReShadeUI.fxh").is_file() { return Ok(()); }
   let bytes = fetch_archive(agent, &source.archive_url)?;
   let files = prepare_package(&bytes, &[source.clone()])?;
   for required in ["ReShade.fxh", "ReShadeUI.fxh"] {
      if !files.iter().any(|(path, _)| path.file_name().is_some_and(|name| name == required)) {
         return Err(format!("The shared header archive has no {required}"));
      }
   }
   write_package(kit_dir, &files, &[source])
}

fn fetch_archive(agent: &ureq::Agent, url: &str) -> Result<Vec<u8>, String> {
   let response = agent.get(url).set("User-Agent", USER_AGENT).call().map_err(|error| format!("Collection download failed: {error}"))?;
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
   // Both roots, relative to their Shaders folder so the paths match effectPath:
   // the kit's own library, and everything installed since.
   let mut names = Vec::new();
   for root in [effects_root(kit_dir).join("Shaders"), kit_dir.join("prismshade-shaders/Shaders")] {
      if !root.is_dir() {
         continue;
      }
      collect(&root, &root, &mut names);
   }
   names.sort();
   names.dedup();
   names
}

#[derive(Debug, Clone, Default, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct PresetStatus {
   pub name: Option<String>,
   pub techniques: Vec<String>,
}

fn ini_value<'a>(line: &'a str, key: &str) -> Option<&'a str> {
   let (name, value) = line.split_once('=')?;
   name.trim().eq_ignore_ascii_case(key).then(|| value.trim().trim_matches('"'))
}

// Resolves the engine's PresetPath inside the kit only. A preset path pointing
// outside the kit is ignored rather than read.
fn preset_file_in(kit_dir: &Path, value: &str) -> Option<PathBuf> {
   let normalised = value.replace('/', "\\");
   let trimmed = normalised.trim_start_matches(".\\").trim_start_matches('\\');
   let relative = Path::new(trimmed);
   if relative.is_absolute() || relative.components().any(|part| matches!(part, Component::ParentDir | Component::Prefix(_))) {
      return None;
   }
   let direct = kit_dir.join(relative);
   if direct.is_file() {
      return Some(direct);
   }
   let name = relative.file_name()?;
   let fallback = kit_dir.join("presets").join(name);
   fallback.is_file().then_some(fallback)
}

fn batch_techniques(text: &str) -> Vec<String> {
   let mut out = Vec::new();
   let Some((_, value)) = text.lines().find_map(|line| line.split_once('=').filter(|(name, _)| name.trim().eq_ignore_ascii_case("Techniques"))) else {
      return out;
   };
   for entry in value.split(',').map(str::trim).filter(|entry| !entry.is_empty()).take(64) {
      let technique = entry.split('@').next().unwrap_or(entry).trim();
      if !technique.is_empty() {
         out.push(technique.to_string());
      }
   }
   out
}

// What the kit's active preset points at and which techniques it enables. The
// launcher only reads here; the overlay engine owns loading the preset itself.
pub fn preset_status(kit_dir: &Path) -> PresetStatus {
   let configured = fs::read_to_string(kit_dir.join("PrismShadeEngine.ini"))
      .ok()
      .and_then(|text| text.lines().find_map(|line| ini_value(line, "PresetPath").map(str::to_string)));
   let chosen = configured.unwrap_or_else(|| ".\\PrismShadePreset.ini".to_string());
   let path = preset_file_in(kit_dir, &chosen).or_else(|| preset_file_in(kit_dir, ".\\PrismShadePreset.ini"));
   let Some(path) = path else {
      return PresetStatus::default();
   };
   let name = path.file_stem().and_then(|stem| stem.to_str()).map(str::to_string);
   let techniques = fs::read_to_string(&path).map(|text| batch_techniques(&text)).unwrap_or_default();
   PresetStatus { name, techniques }
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn reads_the_active_preset_and_its_enabled_techniques() {
      let dir = std::env::temp_dir().join(format!("prismshade-preset-status-{}", std::process::id()));
      let _ = fs::remove_dir_all(&dir);
      fs::create_dir_all(dir.join("presets")).unwrap();
      fs::write(dir.join("PrismShadeEngine.ini"), "[GENERAL]\r\nPresetPath=.\\presets\\Cinematic.ini\r\n").unwrap();
      fs::write(dir.join("presets/Cinematic.ini"), "Techniques=Bloom@PD80_02_Bloom.fx,SSR@qUINT_ssr.fx\r\nTechniqueSorting=Ignored@x.fx\r\n").unwrap();

      let status = preset_status(&dir);
      assert_eq!(status.name.as_deref(), Some("Cinematic"));
      assert_eq!(status.techniques, vec!["Bloom", "SSR"]);

      // A path escaping the kit falls back to the bundled preset instead of reading outside.
      fs::write(dir.join("PrismShadeEngine.ini"), "[GENERAL]\r\nPresetPath=..\\..\\Windows\\win.ini\r\n").unwrap();
      fs::write(dir.join("PrismShadePreset.ini"), "Techniques=Color@PrismShadeColor.fx\r\n").unwrap();
      let status = preset_status(&dir);
      assert_eq!(status.name.as_deref(), Some("PrismShadePreset"));
      assert_eq!(status.techniques, vec!["Color"]);
      fs::remove_dir_all(&dir).unwrap();
   }

   #[test]
   fn discovers_bundled_and_nested_effects_without_replacing_the_preset() {
      let dir = std::env::temp_dir().join(format!("prismshade-effects-{}", std::process::id()));
      let nested = dir.join("prismshade-shaders/Shaders/Community");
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
         assert!(source.raw_base.starts_with("https://raw.githubusercontent.com/"));
         assert_eq!(source.path.file_name().unwrap().to_str().unwrap(), effect.name);
      }
   }

   #[test]
   fn rejects_unlisted_sources_before_any_network_request() {
      let dir = std::env::temp_dir().join(format!("prismshade-unlisted-effects-{}", std::process::id()));
      let result = install(&dir, &[ShaderToInstall { name: "Outside.fx".into(), github_url: "https://github.com/elsewhere/repo/blob/main/Outside.fx".into() }], None).unwrap();
      assert!(result.installed.is_empty());
      assert!(result.failed[0].reason.contains("catalog"));
      let _ = fs::remove_dir_all(&dir);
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

   #[test]
   fn parses_includes_and_texture_references_from_effect_source() {
      let source = b"#define fLUT_TextureName \"35mm Color lightroom MLUT.png\"\n#include \"_BaseLUT.fxh\"\n#include \"ReShade.fxh\"\n";
      let text = String::from_utf8_lossy(source);
      let includes = extract_includes(&text);
      assert_eq!(includes, vec!["_BaseLUT.fxh".to_string(), "ReShade.fxh".to_string()]);
      assert!(is_shared_header("ReShade.fxh"));
      assert!(!is_shared_header("_BaseLUT.fxh"));
      assert_eq!(extract_texture_refs(&text), vec!["35mm Color lightroom MLUT.png".to_string()]);
   }

   #[test]
   fn resolves_raw_paths_against_shader_and_texture_roots() {
      let fx = Path::new("reshade-shaders/Shaders/AcerolaFX/AcerolaFX_Blur.fx");
      let include = candidate_paths(fx, "_BaseLUT.fxh", false);
      assert!(include.contains(&PathBuf::from("reshade-shaders/Shaders/_BaseLUT.fxh")));
      let texture = candidate_paths(Path::new("reshade-shaders/Shaders/Action Movie MLUT.fx"), "Action Movie MLUT.png", true);
      assert!(texture.contains(&PathBuf::from("reshade-shaders/Textures/Action Movie MLUT.png")));
      let mlut = candidate_paths(Path::new("Shaders/35mm Color lightroom MLUT.fx"), "35mm Color lightroom MLUT.png", true);
      assert!(mlut.contains(&PathBuf::from("Textures/35mm Color lightroom MLUT.png")));
      assert_eq!(normalize_join(Path::new("Shaders"), "../../escape.fxh"), None);
   }

   #[test]
   fn a_collection_whose_licence_is_already_on_disk_is_not_probed_again() {
      let dir = std::env::temp_dir().join(format!("prismshade-licences-{}", std::process::id()));
      let namespace = Path::new("owner/repo/main");
      let _ = fs::remove_dir_all(&dir);
      assert!(!licenses_present(&dir, namespace));
      fs::create_dir_all(dir.join(namespace)).unwrap();
      fs::write(dir.join(namespace).join("PrismShade-source.json"), "{}").unwrap();
      assert!(!licenses_present(&dir, namespace), "provenance alone is not a licence");
      fs::write(dir.join(namespace).join("LICENSE"), "text").unwrap();
      assert!(licenses_present(&dir, namespace));
      fs::remove_dir_all(&dir).unwrap();
   }
}
