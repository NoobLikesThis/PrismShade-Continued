mod control;
mod depth;
mod elevation;
mod kit;
mod logs;
mod processes;
mod roblox;
mod settings;
mod shaders;

use std::path::{Path, PathBuf};

use serde::Serialize;
use tauri::{AppHandle, Emitter, Manager};

use crate::kit::KitStatus;
use crate::logs::Reading;
use crate::processes::Running;
use crate::roblox::Install;
use crate::settings::Settings;

/// Called before Tauri starts: the children the kit launches inherit this
/// process token, so this is the one place elevation has to happen.
pub fn ensure_elevated() {
   elevation::relaunch_elevated_if_needed();
}

const SETTINGS_FILE: &str = "Settings.json";
const RESHADE_PAGE: &str = "https://reshade.me/";

fn settings_file(app: &AppHandle) -> Result<PathBuf, String> {
   app.path()
      .app_config_dir()
      .map(|folder| folder.join(SETTINGS_FILE))
      .map_err(|error| format!("the settings folder could not be found: {error}"))
}

fn load_settings(app: &AppHandle) -> Result<Settings, String> {
   let mut settings = Settings::load(&settings_file(app)?);
   if let Some(path) = std::env::var_os("PRISMSHADE_BUNDLED_KIT") {
      let directory = PathBuf::from(path);
      let status = kit::inspect(Some(&directory));
      if !(status.injector && status.overlay && status.reshade && status.addon_file) {
         return Err("The included PrismShade files are incomplete. Reopen the downloaded EXE to repair them.".into());
      }
      settings.kit_dir = Some(directory.to_string_lossy().into_owned());
   }
   Ok(settings)
}

fn kit_dir(app: &AppHandle) -> Result<PathBuf, String> {
   load_settings(app)?
      .kit_dir
      .map(PathBuf::from)
      .ok_or_else(|| "Choose the kit folder first.".to_string())
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct AppInfo {
   version: String,
   windows: bool,
   kit_beside: Option<PathBuf>,
   bundled_kit: bool,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct SessionStatus {
   running: Running,
   reading: Reading,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct RobloxStatus {
   install: Install,
   running: Vec<u32>,
}

#[tauri::command]
fn app_info() -> AppInfo {
   let beside = std::env::current_exe().ok().and_then(|exe| kit::find_beside(&exe));

   AppInfo { version: env!("CARGO_PKG_VERSION").to_string(), windows: cfg!(windows), kit_beside: beside, bundled_kit: std::env::var_os("PRISMSHADE_BUNDLED_KIT").is_some() }
}

#[tauri::command]
fn get_settings(app: AppHandle) -> Result<Settings, String> {
   load_settings(&app)
}

#[tauri::command]
fn save_settings(app: AppHandle, settings: Settings) -> Result<Settings, String> {
   let clean = settings.sanitized();

   clean.save(&settings_file(&app)?)?;

   Ok(clean)
}

#[tauri::command]
fn kit_status(app: AppHandle) -> Result<KitStatus, String> {
   let settings = load_settings(&app)?;

   Ok(kit::inspect(settings.kit_dir.as_deref().map(Path::new)))
}

// Remembers a folder as the kit only when it really holds the kit's watcher.
#[tauri::command]
fn set_kit_dir(app: AppHandle, path: String) -> Result<KitStatus, String> {
   let folder = PathBuf::from(&path);

   if !folder.join("injector.exe").is_file() {
      return Err("That folder has no injector.exe. Choose the folder you extracted the kit into.".to_string());
   }

   let mut settings = load_settings(&app)?;

   settings.kit_dir = Some(path);
   settings.sanitized().save(&settings_file(&app)?)?;

   Ok(kit::inspect(Some(&folder)))
}

#[tauri::command]
async fn roblox_status() -> Result<RobloxStatus, String> {
   tauri::async_runtime::spawn_blocking(|| {
      let local = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_default();

      RobloxStatus { install: roblox::detect(&local), running: processes::snapshot("overlay.exe").roblox }
   })
   .await
   .map_err(|error| error.to_string())
}

#[tauri::command]
async fn session_status(app: AppHandle) -> Result<SessionStatus, String> {
   let dir = load_settings(&app)?.kit_dir.map(PathBuf::from);

   tauri::async_runtime::spawn_blocking(move || {
      let overlay = dir.as_deref().and_then(kit::overlay_name).unwrap_or("overlay.exe");
      let running = processes::snapshot(overlay);
      let reading = dir
         .as_deref()
         .map(|dir| dir.join("logs"))
         .and_then(|logs| logs::newest(&logs, "injector-"))
         .map(|file| logs::reading_from(&logs::tail_text(&file)))
         .filter(|_| running.injector)
         .unwrap_or(Reading { stage: logs::Stage::Idle, message: None });

      SessionStatus { running, reading }
   })
   .await
   .map_err(|error| error.to_string())
}

#[tauri::command]
fn start_session(app: AppHandle) -> Result<(), String> {
   let dir = kit_dir(&app)?;
   let status = kit::inspect(Some(&dir));

   if !status.injector || !status.overlay {
      return Err("The kit is incomplete. Extract the whole kit into one folder.".to_string());
   }

   // The overlay reads depth from the host on the window-capture path, so the
   // supervisor starts before the early return below.  It used to start after
   // the watcher, which meant a controller that was already running - the
   // normal case when the console is left open between sessions - skipped it
   // entirely and every session came up with no depth host at all.
   depth::start(dir.clone());

   if processes::snapshot(status.overlay_name.as_deref().unwrap_or("overlay.exe")).injector {
      return Ok(());
   }

   let settings = load_settings(&app)?;

   control::start_watcher(&dir, settings.hook_capture)
}

#[tauri::command]
fn open_overlay(app: AppHandle) -> Result<(), String> {
   control::open_overlay(&kit_dir(&app)?)
}

#[tauri::command]
fn stop_session() -> Result<u32, String> {
   depth::stop();
   control::stop_session()
}

#[tauri::command]
fn read_log(app: AppHandle, lines: usize) -> Result<Vec<String>, String> {
   let logs = kit_dir(&app)?.join("logs");
   let file = logs::newest(&logs, "injector-").ok_or("There is no injector log yet.")?;

   Ok(logs::last_lines(&logs::tail_text(&file), lines.clamp(1, 500)))
}

#[tauri::command]
fn read_overlay_log(app: AppHandle, lines: usize) -> Result<Vec<String>, String> {
   let logs = kit_dir(&app)?.join("logs");
   let file = logs::newest(&logs, "overlay-").ok_or("There is no overlay log yet.")?;

   Ok(logs::last_lines(&logs::tail_text(&file), lines.clamp(1, 500)))
}

#[tauri::command]
async fn install_shaders(
   app: AppHandle,
   to_install: Vec<shaders::ShaderToInstall>,
) -> Result<shaders::InstallResult, String> {
   let dir = kit_dir(&app)?;

   tauri::async_runtime::spawn_blocking(move || shaders::install(&dir, &to_install, Some(&|progress| {
      let _ = app.emit("shader-install-progress", progress);
   })))
      .await
      .map_err(|e| e.to_string())?
}

#[tauri::command]
fn shader_state(app: AppHandle) -> Result<Vec<String>, String> {
   let dir = kit_dir(&app)?;
   Ok(shaders::list_installed(&dir))
}

#[tauri::command]
fn open_place(app: AppHandle, place: String) -> Result<(), String> {
   if place == "reshade" {
      return control::open_page(RESHADE_PAGE);
   }

   let dir = kit_dir(&app)?;
   let target = match place.as_str() {
      "kit" => dir,
      "logs" => dir.join("logs"),
      "shaders" => dir.join("reshade-shaders"),
      "presets" => dir.join("reshade-presets"),
      _ => return Err("unknown place".to_string()),
   };

   if !target.is_dir() {
      return Err(format!("{} does not exist yet.", target.display()));
   }

   control::reveal(&target)
}

pub fn run() {
   tauri::Builder::default()
      .plugin(tauri_plugin_dialog::init())
      .invoke_handler(tauri::generate_handler![
         app_info,
         get_settings,
         save_settings,
         kit_status,
         set_kit_dir,
         roblox_status,
         session_status,
         start_session,
         open_overlay,
         stop_session,
         read_log,
         read_overlay_log,
         open_place,
         install_shaders,
         shader_state,
      ])
      .build(tauri::generate_context!())
      .expect("the launcher could not start")
      .run(|_app, event| {
         if let tauri::RunEvent::Exit = event {
            depth::stop();
         }
      });
}
