mod account_window;
mod captures;
mod control;
mod customization;
mod depth;
mod depth_diag;
mod dlss5;
mod elevation;
mod games;
#[cfg(feature = "spoof")]
mod guard;
mod kit;
mod logs;
mod offsets;
mod payload;
mod processes;
mod roblox;
mod roblox_account;
mod roblox_activity;
mod roblox_played;
mod settings;
mod shaders;

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

use serde::Serialize;
use tauri::{AppHandle, Emitter, Manager};

use crate::depth_diag::DepthDiagnosis;
use crate::kit::KitStatus;
use crate::logs::Reading;
use crate::processes::Running;
use crate::roblox::Install;
use crate::settings::{Accent, RecentGame, Settings};

/// Called before Tauri starts: the children the kit launches inherit this
/// process token, so this is the one place elevation has to happen.
pub fn ensure_elevated() {
   elevation::relaunch_elevated_if_needed();
}

const SETTINGS_FILE: &str = "Settings.json";

#[cfg(windows)]
fn show_offsets_popup() {
   use windows_sys::Win32::UI::WindowsAndMessaging::{MessageBoxW, MB_ICONWARNING, MB_OK};

   let text: Vec<u16> = "please close and press update offsets then try again <3"
      .encode_utf16()
      .chain(std::iter::once(0))
      .collect();
   let title: Vec<u16> = "PrismShade".encode_utf16().chain(std::iter::once(0)).collect();
   unsafe {
      MessageBoxW(std::ptr::null_mut(), text.as_ptr(), title.as_ptr(), MB_OK | MB_ICONWARNING);
   }
}

#[cfg(not(windows))]
fn show_offsets_popup() {}

#[cfg(windows)]
pub(crate) fn show_detection_popup() {
   use windows_sys::Win32::UI::WindowsAndMessaging::{MessageBoxW, MB_ICONERROR, MB_OK};

   let text: Vec<u16> = "error code 69 - they detected us again <3 please tell the devs to fix it ( sorry blame roblox )"
      .encode_utf16()
      .chain(std::iter::once(0))
      .collect();
   let title: Vec<u16> = "PrismShade".encode_utf16().chain(std::iter::once(0)).collect();
   unsafe {
      MessageBoxW(std::ptr::null_mut(), text.as_ptr(), title.as_ptr(), MB_OK | MB_ICONERROR);
   }
}

#[cfg(not(windows))]
pub(crate) fn show_detection_popup() {}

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
      if !(status.injector && status.overlay && status.engine && status.addon_file) {
         return Err("The included PrismShade files are incomplete. Reopen the downloaded EXE to repair them.".into());
      }
      settings.kit_dir = Some(directory.to_string_lossy().into_owned());
   }
   Ok(settings)
}

// A self-contained build wins over the stored folder: its payload is the kit it
// shipped with, and pointing it at someone else's folder is how it stops being
// self-contained. Everything else reads the folder the person chose.
fn kit_dir(app: &AppHandle) -> Result<PathBuf, String> {
   if let Some(embedded) = payload::kit() {
      return Ok(embedded);
   }

   // A kit beside this executable wins over the remembered folder. The stored
   // path survives reinstalls and upgrades, so a launcher that trusted it started
   // whatever kit was chosen months ago - an old engine build - while the
   // folder the person actually extracted sat next to the exe unused.
   if let Ok(launcher) = std::env::current_exe() {
      if let Some(beside) = kit::find_beside(&launcher) {
         return Ok(beside);
      }
   }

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
   let embedded = payload::kit();
   let beside = embedded
      .clone()
      .or_else(|| std::env::current_exe().ok().and_then(|exe| kit::find_beside(&exe)));

   AppInfo {
      version: env!("CARGO_PKG_VERSION").to_string(),
      windows: cfg!(windows),
      kit_beside: beside,
      bundled_kit: embedded.is_some() || std::env::var_os("PRISMSHADE_BUNDLED_KIT").is_some(),
   }
}

#[tauri::command]
fn get_settings(app: AppHandle) -> Result<Settings, String> {
   load_settings(&app)
}

// The name the greeting uses. The Windows account name is what a person sees on
// their own machine, and it is the only name the launcher has without asking
// Roblox for one.
// What can be booted: bootstrappers first, then the installed versions of each.
#[tauri::command]
fn roblox_targets() -> Vec<roblox::Target> {
   let local = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_default();
   roblox::targets(&local)
}

#[tauri::command]
fn account_name() -> String {
   std::env::var("USERNAME")
      .ok()
      .filter(|name| !name.trim().is_empty())
      .unwrap_or_else(|| "there".to_string())
}

#[tauri::command]
fn save_settings(app: AppHandle, settings: Settings) -> Result<Settings, String> {
   let mut clean = settings.sanitized();

   // kit_dir is owned by set_kit_dir, which writes the file directly. A UI snapshot
   // captured before the folder picker resolved must not clear or revert it.
   if let Ok(existing) = load_settings(&app) {
      clean.kit_dir = existing.kit_dir;
   }

   clean.save(&settings_file(&app)?)?;

   // Keep Session.ini in sync immediately so accent, theme, and snow changes
   // reach a running in-game overlay without waiting for the next restart.
   if let Ok(dir) = kit_dir(&app) {
      write_session_file(&dir, &clean);
   }

   Ok(clean)
}

fn web_url(url: &str) -> Option<&str> {
   let url = url.trim();
   if url.contains('\0') {
      return None;
   }
   let rest = url
      .strip_prefix("https://")
      .or_else(|| url.strip_prefix("http://"))?;
   (!rest.is_empty() && !rest.starts_with('/')).then_some(url)
}

#[cfg(windows)]
fn shell_open(target: &str) -> Result<(), String> {
   use windows_sys::Win32::UI::Shell::ShellExecuteW;
   use windows_sys::Win32::UI::WindowsAndMessaging::SW_SHOWNORMAL;

   let operation: Vec<u16> = "open".encode_utf16().chain(std::iter::once(0)).collect();
   let file: Vec<u16> = target.encode_utf16().chain(std::iter::once(0)).collect();
   let result = unsafe {
      ShellExecuteW(
         std::ptr::null_mut(),
         operation.as_ptr(),
         file.as_ptr(),
         std::ptr::null(),
         std::ptr::null(),
         SW_SHOWNORMAL,
      )
   };

   // The shell reports success as a value greater than 32.
   if result as isize > 32 {
      Ok(())
   } else {
      Err("the shell could not open that target".to_string())
   }
}

#[cfg(not(windows))]
fn shell_open(_target: &str) -> Result<(), String> {
   Err("opening links only works on Windows".to_string())
}

#[tauri::command]
async fn games_feed(force: bool) -> games::GamesFeed {
   tauri::async_runtime::spawn_blocking(move || games::feed(force))
      .await
      .unwrap_or_else(|_| games::fallback_feed())
}

#[tauri::command]
async fn roblox_account(app: AppHandle) -> Option<roblox_account::RobloxAccount> {
   tauri::async_runtime::spawn_blocking(move || roblox_account::account(&app))
      .await
      .ok()
      .flatten()
}

#[tauri::command]
async fn sign_in_roblox(app: AppHandle) -> Result<roblox_account::RobloxAccount, String> {
   account_window::sign_in_with_roblox(&app).await
}

#[tauri::command]
fn sign_out_roblox(app: AppHandle) -> Result<(), String> {
   roblox_account::sign_out(&app)
}

#[tauri::command]
async fn played_games() -> roblox_played::RecentGames {
   tauri::async_runtime::spawn_blocking(roblox_played::recent_games)
      .await
      .unwrap_or_else(|_| roblox_played::RecentGames { games: Vec::new() })
}

fn remember_recent_game(app: &AppHandle, place_id: u64, name: &str) {
   let result = (|| -> Result<(), String> {
      let file = settings_file(app)?;
      let mut settings = load_settings(app)?;
      let trimmed: String = name.trim().chars().take(80).collect();
      let trimmed = trimmed.trim();
      let game = RecentGame {
         place_id,
         name: if trimmed.is_empty() {
            "Roblox game".to_string()
         } else {
            trimmed.to_string()
         },
      };

      settings.recent_games.retain(|recent| recent.place_id != place_id);
      settings.recent_games.insert(0, game);
      settings.recent_games.truncate(8);
      settings.sanitized().save(&file)
   })();

   if let Err(error) = result {
      eprintln!("play_game: the recent game was not saved: {error}");
   }
}

fn place_link(place_id: u64) -> String {
   format!("roblox://experiences/start?placeId={place_id}")
}

// One Roblox launch per session start: a bare auto-boot beside a place deep link
// starts two clients at once, and the deep link loses the single-instance handoff
// while the first is still loading, leaving Roblox on its home screen.
#[derive(Debug, PartialEq, Eq)]
enum RobloxLaunch {
   Place(String),
   Bare,
   Skip,
}

fn launch_plan(join_place: Option<u64>, auto_launch: bool, roblox_running: bool) -> RobloxLaunch {
   match (join_place, roblox_running) {
      (Some(place_id), _) => RobloxLaunch::Place(place_link(place_id)),
      (None, true) => RobloxLaunch::Skip,
      (None, false) if auto_launch => RobloxLaunch::Bare,
      (None, false) => RobloxLaunch::Skip,
   }
}

#[tauri::command]
async fn play_game(app: AppHandle, place_id: u64, name: String) -> Result<(), String> {
   if place_id == 0 {
      return Err("That is not a valid Roblox game.".to_string());
   }

   let local = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_default();
   if roblox::detect(&local).client.is_none() {
      return Err("Roblox isn't installed for this account yet.".to_string());
   }

   if !begin_session(&app, Some(place_id)).await? {
      return Err("Offsets are out of date. Close Roblox, press Update offsets, then try again.".to_string());
   }

   remember_recent_game(&app, place_id, &name);
   Ok(())
}

#[tauri::command]
fn open_url(url: String) -> Result<(), String> {
   let url = web_url(&url).ok_or_else(|| "only http and https links can be opened".to_string())?;
   shell_open(url)
}

fn local_app_data() -> PathBuf {
   std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_default()
}

#[tauri::command]
fn customization_status() -> customization::CustomizationStatus {
   customization::status(&local_app_data())
}

#[tauri::command]
fn set_custom_asset(kind: String, path: String) -> Result<customization::CustomizationStatus, String> {
   let local = local_app_data();
   let kind = customization::Kind::parse(&kind).ok_or_else(|| "Unknown customization type.".to_string())?;
   customization::set_asset(&local, kind, Path::new(&path))?;
   Ok(customization::status(&local))
}

#[tauri::command]
fn clear_custom_asset(kind: String) -> Result<customization::CustomizationStatus, String> {
   let local = local_app_data();
   let kind = customization::Kind::parse(&kind).ok_or_else(|| "Unknown customization type.".to_string())?;
   customization::clear_asset(&local, kind)?;
   Ok(customization::status(&local))
}

#[tauri::command]
fn apply_customizations() -> customization::CustomizationStatus {
   customization::apply_all(&local_app_data())
}

#[tauri::command]
fn kit_status(app: AppHandle) -> Result<KitStatus, String> {
   // A self-contained build carries its kit, so that is what the window is told
   // about. A stored folder from before it was installed is not its business.
   if let Some(embedded) = payload::kit() {
      return Ok(kit::inspect(Some(&embedded)));
   }

   // Same resolution the rest of the commands use: the kit beside the executable
   // first, the remembered folder after it. Reading the stored path here directly
   // let the window say "Setup needed" while every other command worked on the
   // kit next to the exe.
   Ok(kit::inspect(kit_dir(&app).ok().as_deref()))
}

// Remembers a folder as the kit only when it really holds the kit's watcher.
#[tauri::command]
fn set_kit_dir(app: AppHandle, path: String) -> Result<KitStatus, String> {
   if payload::kit().is_some() {
      return Err("This build carries its own kit. Reinstall it to change what ships with it.".to_string());
   }

   let folder = PathBuf::from(&path);

   if !folder.join("injector.exe").is_file() {
      return Err("That folder has no injector.exe. Choose the folder you extracted the kit into.".to_string());
   }

   let mut settings = load_settings(&app)?;

   settings.kit_dir = Some(path);
   settings.sanitized().save(&settings_file(&app)?)?;
   depth::start(folder.clone());

   Ok(kit::inspect(Some(&folder)))
}

#[tauri::command]
async fn roblox_status(app: AppHandle) -> Result<RobloxStatus, String> {
   let overlay = kit_dir(&app)
      .ok()
      .as_deref()
      .and_then(kit::overlay_name)
      .unwrap_or("overlay.exe");

   tauri::async_runtime::spawn_blocking(move || {
      let local = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_default();

      RobloxStatus { install: roblox::detect(&local), running: processes::snapshot(overlay).roblox }
   })
   .await
   .map_err(|error| error.to_string())
}

#[tauri::command]
async fn depth_diagnosis(app: AppHandle) -> Result<DepthDiagnosis, String> {
   let dir = kit_dir(&app).ok();
   let mut log_dirs = Vec::new();
   if let Some(kit) = &dir {
      log_dirs.push(kit.join("logs"));
   }
   if let Some(local) = std::env::var_os("LOCALAPPDATA").filter(|value| !value.is_empty()) {
      let logs = PathBuf::from(local).join("PrismShade").join("Logs");
      if !log_dirs.contains(&logs) {
         log_dirs.push(logs);
      }
   }
   let temp = std::env::temp_dir();
   let overlay = dir
      .as_deref()
      .and_then(kit::overlay_name)
      .unwrap_or("overlay.exe")
      .to_string();

   tauri::async_runtime::spawn_blocking(move || {
      let elevated = elevation::is_elevated();
      let running = processes::snapshot(&overlay);
      let pid = running.roblox.first().copied();
      let bridge_live = pid.map(depth::bridge_is_live).unwrap_or(false);
      let offsets = dir.as_deref().map(|folder| offsets::status(Some(folder)));
      let inputs = depth_diag::Inputs {
         kit_dir: dir.as_deref(),
         log_dirs: &log_dirs,
         temp_dir: &temp,
         elevated,
         roblox_running: !running.roblox.is_empty(),
         roblox_pid: pid,
         injector_running: running.injector,
         overlay_running: running.overlay,
         bridge_live,
         offsets_outdated: offsets.as_ref().is_some_and(|status| status.outdated),
         offsets_installed: offsets.as_ref().is_some_and(|status| status.installed.is_some()),
      };
      depth_diag::diagnose(&inputs)
   })
   .await
   .map_err(|error| error.to_string())
}

#[tauri::command]
async fn session_status(app: AppHandle) -> Result<SessionStatus, String> {
   let dir = kit_dir(&app).ok();

   tauri::async_runtime::spawn_blocking(move || {
      let overlay = dir.as_deref().and_then(kit::overlay_name).unwrap_or("overlay.exe");
      let running = processes::snapshot(overlay);
      // The log tail is only worth reading while the injector is running; when it
      // is not, the answer is Idle without touching the log folder.
      let reading = if running.injector {
         dir.as_deref()
            .map(|dir| dir.join("logs"))
            .and_then(|logs| logs::newest(&logs, "injector-"))
            .map(|file| logs::reading_from(&logs::tail_text(&file)))
            .unwrap_or(Reading { stage: logs::Stage::Idle, message: None })
      } else {
         Reading { stage: logs::Stage::Idle, message: None }
      };

      SessionStatus { running, reading }
   })
   .await
   .map_err(|error| error.to_string())
}

#[tauri::command]
async fn start_session(app: AppHandle) -> Result<bool, String> {
   begin_session(&app, None).await
}

// One session start at a time: two clicks (or a game launch beside a Start) used
// to run end_foreign_session concurrently and kill each other's controller.
static SESSION_START: tauri::async_runtime::Mutex<()> = tauri::async_runtime::Mutex::const_new(());
// Bumped whenever a session starts or stops; a pending open_overlay_soon thread
// from an older session gives up instead of opening an overlay after Stop.
static SESSION_EPOCH: AtomicU64 = AtomicU64::new(0);

async fn begin_session(app: &AppHandle, join_place: Option<u64>) -> Result<bool, String> {
   let _starting = SESSION_START.lock().await;
   // A declined UAC prompt used to leave the launcher running unelevated: the
   // overlay and the window capture work, and the depth host then fails with
   // STATUS_ACCESS_DENIED opening Roblox - a dead end that looked like a bug in
   // the kit. Say it here instead.
   // Not fatal: a person whose Windows account is not an administrator answers
   // the UAC prompt with another admin's credentials, and the launcher then runs
   // as that account while Roblox runs as the signed-in one - every session was
   // refused as an account mismatch. Running unelevated keeps the accounts
   // matched, so window capture and effects work; depth reports its own refusal
   // if the client will not give it a handle.
   if !elevation::is_elevated() {
      eprintln!("elevation: running without administrator; depth may be unavailable");
   }
   let dir = kit_dir(app)?;
   let status = kit::inspect(Some(&dir));

   if !status.injector || !status.overlay {
      return Err("The kit is incomplete. Extract the whole kit into one folder.".to_string());
   }

   // Wrong offsets are the one failure the launcher cannot repair while booting:
   // the client has to be closed and the offsets refreshed first. Say it in a
   // popup instead of letting the session come up broken.
   let offsets_dir = dir.clone();
   let offsets = tauri::async_runtime::spawn_blocking(move || offsets::status(Some(&offsets_dir)))
      .await
      .map_err(|error| error.to_string())?;
   if offsets.outdated {
      show_offsets_popup();
      return Ok(false);
   }

   // The scanner walks every process on the machine, so it runs off the command
   // thread; the window keeps drawing while the session comes up.
   let overlay_name = status.overlay_name.clone().unwrap_or_else(|| "overlay.exe".to_string());
   let session = SESSION_EPOCH.fetch_add(1, Ordering::SeqCst) + 1;
   // A session from another install - the old Program Files build, an older kit -
   // is still drawing its own menu and its own depth feed over the game, and it is
   // elevated, so nothing in this session can close it politely. The launcher is
   // elevated too, and Start is a clean start: the images go by name before the
   // snapshot, or a click on Start reports "already running" and leaves the stale
   // session on screen.
   let scanning = dir.clone();
   let running = tauri::async_runtime::spawn_blocking(move || {
      let running = end_foreign_session(&overlay_name);
      // The overlay reads depth from the host on the window-capture path, so the
      // supervisor starts before the early return below.  It used to start after
      // the watcher, which meant a controller that was already running - the
      // normal case when the console is left open between sessions - skipped it
      // entirely and every session came up with no depth host at all.
      // An overlay from an older install, or one whose engine never loaded, keeps the
      // launcher from opening this one - and Home then talks to a process with no menu.
      // Both are self-healed here rather than left to Task Manager.
      clear_stale_overlays(&scanning, &running);
      running
   })
   .await
   .map_err(|error| error.to_string())?;
   if SESSION_EPOCH.load(Ordering::SeqCst) != session {
      return Err("The session start was stopped.".to_string());
   }

   let settings = load_settings(app)?;
   write_session_file(&dir, &settings);

   // Auto-boot: Roblox first, then PrismShade. The launch happens before anything
   // of ours is started, so a machine with no Roblox reports why instead of
   // leaving a half session behind. A game launch opens only the place deep link
   // instead of booting the client bare and then racing it with a second process.
   let local = local_app_data();
   let customizing = local.clone();
   let _ = tauri::async_runtime::spawn_blocking(move || customization::apply_all(&customizing)).await;
   if SESSION_EPOCH.load(Ordering::SeqCst) != session {
      return Err("The session start was stopped.".to_string());
   }
   let mut booting = false;
   let roblox_running = !running.roblox.is_empty();
   match launch_plan(join_place, settings.auto_launch_roblox, roblox_running) {
      RobloxLaunch::Place(link) => {
         roblox::launch_place(&local, &link).map_err(|_| {
            "Roblox did not accept the launch link. Open Roblox and start the game from its own page.".to_string()
         })?;
         booting = !roblox_running;
      }
      RobloxLaunch::Bare => {
         let through = roblox::launch(&local, settings.roblox_target.as_deref())?;
         booting = true;
         std::eprintln!("auto-boot: Roblox started through {through}");
      }
      RobloxLaunch::Skip => {}
   }

   if SESSION_EPOCH.load(Ordering::SeqCst) != session {
      return Err("The session start was stopped.".to_string());
   }
   depth::start(dir.clone());

   let output_height = settings.output_scale.height();
   let capture_fps = settings.capture_fps.value();
   let frame_generation_backend = settings.frame_generation_backend.env_value();

   if running.injector {
      open_overlay_soon(dir, output_height, settings.frame_generation, frame_generation_backend, capture_fps, booting, session);
      return Ok(true);
   }

   let started = control::start_watcher(&dir, settings.close_roblox_with_app);
   if started.is_ok() {
      open_overlay_soon(dir, output_height, settings.frame_generation, frame_generation_backend, capture_fps, booting, session);
   }
   started.map(|()| true)
}

fn taskkill(arguments: &[&str]) {
   let mut command = std::process::Command::new(control::system_tool("taskkill.exe"));
   command.args(arguments);
   control::hide_console(&mut command);
   let _ = command.status();
}

// Ends any overlay and controller that is not this session's. Only PrismShade's
// own processes are killed: overlay and injector pids come from the marker-checked
// process snapshot, because eurotrucks2.exe and injector.exe are shared names.
fn end_foreign_session(overlay_name: &str) -> Running {
   let before = processes::fresh(overlay_name);
   let mut pids = before.overlay_pids;
   pids.extend(before.injector_pids);
   pids.sort_unstable();
   pids.dedup();
   for pid in pids {
      let pid = pid.to_string();
      taskkill(&["/F", "/T", "/PID", &pid]);
   }
   // The one-shot depth host has its own image name.
   taskkill(&["/F", "/IM", "prismshade-injector.exe"]);
   std::thread::sleep(std::time::Duration::from_millis(700));
   processes::fresh(overlay_name)
}

// Closes any overlay that is not this kit's own file, and any whose last session
// could not load the engine. WM_CLOSE first, because it lets the process clean up; a
// process that does not answer within two seconds is ended, because a hung overlay
// would otherwise block every session after it.
fn clear_stale_overlays(kit_dir: &std::path::Path, running: &Running) {
   if !running.overlay {
      return;
   }

   let expected = kit::overlay_name(kit_dir).map(|name| kit_dir.join(name));
   let ours = expected.as_ref().and_then(|path| path.canonicalize().ok());
   let foreign = ours
      .as_ref()
      .and_then(|_| running.overlay_path.as_ref())
      .and_then(|path| path.canonicalize().ok())
      .is_none_or(|actual| Some(&actual) != ours.as_ref());

   // The old external host load fails in a healthy session too:
   // the engine boots as the local dxgi.dll first, and that line is a second attempt.
   // Treating it as unhealthy killed working overlays at Start, which reads as
   // "it didn't boot".  Only an overlay that is not this kit's file is stale.
   if !foreign {
      return;
   }

   let _ = control::stop_session();
   std::thread::sleep(std::time::Duration::from_millis(1200));

   let survivors = processes::fresh(kit::overlay_name(kit_dir).unwrap_or("overlay.exe"));
   for pid in survivors.overlay_pids {
      let pid = pid.to_string();
      taskkill(&["/PID", &pid, "/F", "/T"]);
   }

   std::thread::sleep(std::time::Duration::from_millis(400));
}

// A bootstrapper with an update to apply takes a minute on a slow disk, so the
// wait is generous. When it runs out the overlay opens anyway: its own loop finds
// the game window whenever it appears.
const CLIENT_BOOT_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(180);

// Start opens the whole session, not just the controller: the overlay is what
// draws, and leaving it to a second button made a Start that looked like it did
// nothing.  The controller's control channel has to be up first, so the window
// opens from a short-lived thread; an overlay that is already running is left
// alone rather than doubled.
//
// With `wait_for_client` the thread holds the overlay until a client this app
// booted is up, so a bootstrapper's update does not put an empty overlay on
// screen for a minute. A session that is stopped during the wait gives up on it.
// The overlay the controller starts is not the one this process starts: the controller
// spawns it first, and the window only starts one when none is running. Writing the
// numbers into the kit is how both routes see the same session - the controller reads
// this file immediately before it creates the overlay process.
fn write_session_file(dir: &std::path::Path, settings: &Settings) {
   // The accent and theme travel with the session so the in-game menu and the
   // launcher stay visually unified. The menu reads this while its own accent
   // override is off.
   let accent = match settings.accent {
      Accent::Christmas => "E86878",
      Accent::Rose => "E996A8",
      Accent::Amber => "E8AE5E",
      Accent::Teal => "3FB9A8",
      Accent::Blue => "6496F0",
      Accent::Violet => "9B7BF0",
   };
   let frame_generation_mode = if settings.frame_generation {
      settings.frame_generation_backend.env_value()
   } else {
      "off"
   };
   let contents = format!(
      "outputHeight={}\nframeGeneration={}\nframeGenerationMode={}\ncaptureFps={}\naccent={}\ntheme={}\nsnow={}\n",
      settings.output_scale.height(),
      u8::from(settings.frame_generation),
      frame_generation_mode,
      settings.capture_fps.value(),
      accent,
      settings.theme.tone_value(),
      u8::from(settings.snow),
   );

   if let Err(error) = std::fs::write(dir.join("Session.ini"), contents) {
      std::eprintln!("session file: {error}");
   }
}

fn open_overlay_soon(
   dir: PathBuf,
   output_height: u32,
   frame_generation: bool,
   frame_generation_backend: &'static str,
   capture_fps: u32,
   wait_for_client: bool,
   session: u64,
) {
   std::thread::spawn(move || {
      std::thread::sleep(std::time::Duration::from_millis(2500));
      if SESSION_EPOCH.load(Ordering::SeqCst) != session {
         return;
      }
      let name = kit::overlay_name(&dir).unwrap_or("overlay.exe");

      if wait_for_client {
         // Make sure the background refresher is running for the boot wait's
         // cached watching() reads.
         let _ = processes::snapshot(&name);
         let deadline = std::time::Instant::now() + CLIENT_BOOT_TIMEOUT;
         let mut seen_injector = false;

         while std::time::Instant::now() < deadline {
            if SESSION_EPOCH.load(Ordering::SeqCst) != session {
               return;
            }
            let state = processes::watching();

            if state.injector {
               seen_injector = true;
            } else if seen_injector {
               return;   // stopped while waiting; the overlay is not wanted any more
            }

            if state.client {
               break;
            }

            std::thread::sleep(std::time::Duration::from_secs(1));
         }
      }

      if SESSION_EPOCH.load(Ordering::SeqCst) != session {
         return;
      }
      if processes::fresh(name).overlay {
         return;
      }
      if SESSION_EPOCH.load(Ordering::SeqCst) != session {
         return;
      }
      if let Err(error) = control::open_overlay(&dir, output_height, frame_generation, frame_generation_backend, capture_fps) {
         std::eprintln!("{error}");
      }
   });
}

#[tauri::command]
fn offsets_status(app: AppHandle) -> offsets::OffsetsStatus {
   let dir = kit_dir(&app).ok();
   offsets::status(dir.as_deref())
}

// Runs the kit's own dump against the running client - booting a hidden one when
// none is open - which is the only place the live route exists, and writes it
// into the cache for this build.  Each step is reported to the window so the
// button can say what is happening while it waits for the host to arm.
#[tauri::command]
async fn update_offsets(app: AppHandle) -> Result<offsets::OffsetsStatus, String> {
   let dir = kit_dir(&app)?;
   let window = app.clone();
   let main = app.get_webview_window("main");

   // Roblox opens in front of the launcher, so the launcher is pinned above it
   // and brought forward for the duration: the progress it reports has to stay
   // readable while the client starts.
   if let Some(main) = &main {
      let _ = main.set_always_on_top(true);
      let _ = main.set_focus();
   }

   let result = tauri::async_runtime::spawn_blocking(move || {
      offsets::update(&dir, &|message| {
         let _ = window.emit("offsets-progress", message);
      })
   })
   .await;

   if let Some(main) = &main {
      let _ = main.set_always_on_top(false);
   }

   result.map_err(|error| error.to_string())?
}

#[tauri::command]
fn open_overlay(app: AppHandle) -> Result<(), String> {
   let settings = load_settings(&app)?;
   control::open_overlay(
      &kit_dir(&app)?,
      settings.output_scale.height(),
      settings.frame_generation,
      settings.frame_generation_backend.env_value(),
      settings.capture_fps.value(),
   )
}

#[tauri::command]
fn stop_session() -> Result<u32, String> {
   SESSION_EPOCH.fetch_add(1, Ordering::SeqCst);
   depth::stop();
   control::stop_session()
}

#[tauri::command]
fn captures_list() -> Vec<captures::CaptureEntry> {
   captures::list()
}

#[tauri::command]
fn capture_presets(app: AppHandle) -> Vec<String> {
   match kit_dir(&app) {
      Ok(dir) => captures::presets(&dir),
      Err(_) => Vec::new(),
   }
}

#[tauri::command]
fn capture_set_preset(path: String, preset: String) -> Result<(), String> {
   captures::set_preset(&path, &preset)
}

// Renders a take again through the kit's own renderer. Height 0 keeps the take's
// size, which is what a plain re-encode is; anything else resamples into it.
#[tauri::command]
async fn capture_render(app: AppHandle, path: String, height: u32, interp: Option<u32>) -> Result<String, String> {
   let dir = kit_dir(&app)?;
   let interp = interp.unwrap_or(1);
   tauri::async_runtime::spawn_blocking(move || captures::render(&dir, &path, height, interp))
      .await
      .map_err(|error| error.to_string())?
}

#[tauri::command]
fn capture_open(path: String) -> Result<(), String> {
   captures::open(&path)
}

#[tauri::command]
fn capture_reveal(path: String) -> Result<(), String> {
   captures::reveal(&path)
}

#[tauri::command]
fn capture_delete(path: String) -> Result<(), String> {
   captures::delete(&path)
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
fn preset_status(app: AppHandle) -> shaders::PresetStatus {
   kit_dir(&app).map(|dir| shaders::preset_status(&dir)).unwrap_or_default()
}

fn place_folder(dir: &Path, place: &str) -> Option<PathBuf> {
   match place {
      "kit" => Some(dir.to_path_buf()),
      "logs" => Some(dir.join("logs")),
      "shaders" => Some(dir.join("prismshade-shaders")),
      "presets" => {
         let presets = dir.join("presets");
         if presets.is_dir() {
            Some(presets)
         } else {
            let legacy = dir.join("prismshade-presets");
            if legacy.is_dir() {
               Some(legacy)
            } else {
               Some(dir.to_path_buf())
            }
         }
      }
      _ => None,
   }
}

#[tauri::command]
fn open_place(app: AppHandle, place: String) -> Result<(), String> {
   let dir = kit_dir(&app)?;
   let target = place_folder(&dir, &place).ok_or_else(|| "unknown place".to_string())?;

   if !target.is_dir() {
      return Err(format!("{} does not exist yet.", target.display()));
   }

   control::reveal(&target)
}

// `PrismShade.exe --extract-kit <folder>`: write the payload out and stop. Used by
// the spoofed build's smoke test, and by anyone who wants the kit as files.
pub fn extract_kit_argument(args: &[std::ffi::OsString]) -> Option<Result<(), String>> {
   let at = args
      .iter()
      .position(|arg| arg.as_os_str() == std::ffi::OsStr::new("--extract-kit"))?;
   let Some(folder) = args.get(at + 1) else {
      return Some(Err("--extract-kit needs a folder to extract into".to_string()));
   };
   let target = std::path::Path::new(folder);

   Some(payload::extract_to(target).and_then(|()| {
      // A real kit extraction is the moment after an upgrade: adopt whatever the
      // installer staged before it removed the old kit. A scratch folder is not.
      let wanted = payload::target_folder();
      let same = match (wanted.as_deref(), std::fs::canonicalize(target)) {
         (Some(wanted), Ok(actual)) => std::fs::canonicalize(wanted).map(|path| path == actual).unwrap_or(false),
         _ => false,
      };
      if same { payload::adopt_pending() } else { Ok(()) }
   }))
}


// ---------------------------------------------------------------------- DLSS 5

fn dlss_kit(kit_dir: Option<String>) -> Option<PathBuf> {
   kit_dir.map(PathBuf::from).filter(|path| path.is_dir())
}

#[tauri::command]
fn dlss5_status(kit_dir: Option<String>) -> dlss5::DlssStatus {
   dlss5::status(dlss_kit(kit_dir).as_deref())
}

#[tauri::command]
async fn dlss5_download(kit_dir: Option<String>) -> Result<dlss5::DlssStatus, String> {
   tauri::async_runtime::spawn_blocking(move || dlss5::download(dlss_kit(kit_dir).as_deref()))
      .await
      .map_err(|error| error.to_string())?
}

#[tauri::command]
async fn dlss5_download_neural(kit_dir: Option<String>) -> Result<dlss5::DlssStatus, String> {
   tauri::async_runtime::spawn_blocking(move || dlss5::download_neural(dlss_kit(kit_dir).as_deref()))
      .await
      .map_err(|error| error.to_string())?
}

#[tauri::command]
async fn dlss5_download_runtimes(kit_dir: Option<String>) -> Result<dlss5::DlssStatus, String> {
   tauri::async_runtime::spawn_blocking(move || dlss5::download_runtime_files(dlss_kit(kit_dir).as_deref()))
      .await
      .map_err(|error| error.to_string())?
}

#[tauri::command]
fn dlss5_add_files(paths: Vec<String>, kit_dir: Option<String>) -> Result<dlss5::DlssStatus, String> {
   dlss5::add_files(&paths, dlss_kit(kit_dir).as_deref())
}

#[tauri::command]
async fn dlss5_install(kit_dir: String) -> Result<dlss5::DlssStatus, String> {
   let kit = PathBuf::from(kit_dir);
   tauri::async_runtime::spawn_blocking(move || dlss5::install(&kit))
      .await
      .map_err(|error| error.to_string())?
}

#[tauri::command]
async fn dlss5_remove(kit_dir: String) -> Result<dlss5::DlssStatus, String> {
   let kit = PathBuf::from(kit_dir);
   tauri::async_runtime::spawn_blocking(move || dlss5::remove(&kit))
      .await
      .map_err(|error| error.to_string())?
}

#[tauri::command]
fn dlss5_set_enabled(kit_dir: String, enabled: bool) -> Result<dlss5::DlssStatus, String> {
   dlss5::set_enabled(Path::new(&kit_dir), enabled)
}

#[tauri::command]
fn dlss5_open_folder() -> Result<(), String> {
   let folder = dlss5::root_folder()?;
   let _ = std::fs::create_dir_all(&folder);
   control::reveal(&folder)
}

// The spoofed build's first move, before the window exists. A normal build has no
// guard module and this is not compiled at all.
pub fn start_guard() {
   #[cfg(feature = "spoof")]
   guard::start();
}

// Tauri's window setter only fills the small icon slot; Alt+Tab and the taskbar
// also read ICON_BIG. Load resource 1 (the exe's embedded app icon) into both.
#[cfg(windows)]
fn apply_brand_window_icons<R: tauri::Runtime>(window: &tauri::WebviewWindow<R>) {
   use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
   use windows_sys::Win32::UI::WindowsAndMessaging::{
      GetSystemMetrics, LoadImageW, SendMessageW, ICON_BIG, ICON_SMALL, IMAGE_ICON, LR_DEFAULTCOLOR,
      SM_CXICON, SM_CXSMICON, SM_CYICON, SM_CYSMICON, WM_SETICON,
   };

   let Ok(hwnd) = window.hwnd() else { return };
   let raw = hwnd.0 as *mut core::ffi::c_void;
   unsafe {
      let module = GetModuleHandleW(std::ptr::null());
      let big = LoadImageW(
         module,
         1 as *const u16,
         IMAGE_ICON,
         GetSystemMetrics(SM_CXICON),
         GetSystemMetrics(SM_CYICON),
         LR_DEFAULTCOLOR,
      );
      let small = LoadImageW(
         module,
         1 as *const u16,
         IMAGE_ICON,
         GetSystemMetrics(SM_CXSMICON),
         GetSystemMetrics(SM_CYSMICON),
         LR_DEFAULTCOLOR,
      );
      if !big.is_null() {
         SendMessageW(raw, WM_SETICON, ICON_BIG as usize, big as isize);
      }
      if !small.is_null() {
         SendMessageW(raw, WM_SETICON, ICON_SMALL as usize, small as isize);
      }
   }
}

pub fn run() {
   tauri::Builder::default()
      // The depth supervisor starts with the app, not with a session action. With
      // the game auto-booting, the launcher window could be open and Roblox running
      // with nothing ever arming the depth host - no depth log, no map, no depth.
      .setup(|app| {
         if let Ok(dir) = kit_dir(&app.handle()) {
            depth::start(dir);
         }
         #[cfg(windows)]
         if let Some(window) = app.get_webview_window("main") {
            apply_brand_window_icons(&window);
         }
         let local = local_app_data();
         tauri::async_runtime::spawn_blocking(move || {
            customization::apply_all(&local);
         });
         Ok(())
      })
      .plugin(tauri_plugin_dialog::init())
      .invoke_handler(tauri::generate_handler![
         app_info,
         dlss5_status,
         dlss5_download,
         dlss5_download_neural,
         dlss5_download_runtimes,
         dlss5_add_files,
         dlss5_install,
         dlss5_remove,
         dlss5_set_enabled,
         dlss5_open_folder,
         account_name,
         roblox_targets,
         get_settings,
         save_settings,
         games_feed,
         roblox_account,
         sign_in_roblox,
         sign_out_roblox,
         played_games,
         play_game,
         open_url,
         customization_status,
         set_custom_asset,
         clear_custom_asset,
         apply_customizations,
         kit_status,
         set_kit_dir,
         roblox_status,
         session_status,
         depth_diagnosis,
         start_session,
         offsets_status,
         update_offsets,
         open_overlay,
         stop_session,
         captures_list,
         capture_presets,
         capture_set_preset,
         capture_render,
         capture_open,
         capture_reveal,
         capture_delete,
         read_log,
         read_overlay_log,
         open_place,
         install_shaders,
         shader_state,
         preset_status,
      ])
      .build(tauri::generate_context!())
      .expect("the launcher could not start")
      .run(|_app, event| {
         if let tauri::RunEvent::Exit = event {
            depth::stop();
            // Closing the launcher closes the kit with it: the controller and the
            // overlay get the same close Stop sends, so nothing is left watching
            // for Roblox after PrismShade is gone.
            let _ = control::stop_session();
            // Nothing of ours stays on disk once the app is closed.
            let _ = payload::discard();
         }
      });
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn a_game_launch_uses_the_official_place_deep_link_once() {
      assert_eq!(place_link(142823291), "roblox://experiences/start?placeId=142823291");
      assert_eq!(
         launch_plan(Some(142823291), true, false),
         RobloxLaunch::Place("roblox://experiences/start?placeId=142823291".to_string())
      );
      assert_eq!(
         launch_plan(Some(142823291), false, true),
         RobloxLaunch::Place("roblox://experiences/start?placeId=142823291".to_string())
      );
   }

   #[test]
   fn only_the_plain_session_start_auto_boots_roblox() {
      assert_eq!(launch_plan(None, true, false), RobloxLaunch::Bare);
      assert_eq!(launch_plan(None, true, true), RobloxLaunch::Skip);
      assert_eq!(launch_plan(None, false, false), RobloxLaunch::Skip);
      assert_eq!(launch_plan(None, false, true), RobloxLaunch::Skip);
      for auto_launch in [false, true] {
         for roblox_running in [false, true] {
            assert!(!matches!(
               launch_plan(None, auto_launch, roblox_running),
               RobloxLaunch::Place(_)
            ));
         }
      }
   }

   #[test]
   fn only_http_and_https_urls_are_allowed() {
      assert_eq!(web_url("https://github.com/example/repo"), Some("https://github.com/example/repo"));
      assert_eq!(web_url("  http://example.com/path  "), Some("http://example.com/path"));
      assert_eq!(web_url("http://"), None);
      assert_eq!(web_url("https:///path"), None);
      assert_eq!(web_url("javascript:alert(1)"), None);
      assert_eq!(web_url("file:///C:/Windows/System32/calc.exe"), None);
      assert_eq!(web_url("https://example.com/\0extra"), None);
   }

   #[test]
   fn presets_place_uses_the_existing_folder_and_falls_back_to_the_kit_root() {
      let folder = std::env::temp_dir().join(format!("prismshade-place-test-{}", std::process::id()));
      let _ = std::fs::remove_dir_all(&folder);
      std::fs::create_dir_all(&folder).unwrap();

      assert_eq!(place_folder(&folder, "presets"), Some(folder.clone()));
      assert_eq!(place_folder(&folder, "kit"), Some(folder.clone()));
      assert_eq!(place_folder(&folder, "logs"), Some(folder.join("logs")));
      assert_eq!(place_folder(&folder, "shaders"), Some(folder.join("prismshade-shaders")));
      assert_eq!(place_folder(&folder, "nope"), None);

      let legacy = folder.join("prismshade-presets");
      std::fs::create_dir_all(&legacy).unwrap();
      assert_eq!(place_folder(&folder, "presets"), Some(legacy));

      let current = folder.join("presets");
      std::fs::create_dir_all(&current).unwrap();
      assert_eq!(place_folder(&folder, "presets"), Some(current));

      let _ = std::fs::remove_dir_all(&folder);
   }

   #[test]
   fn extract_kit_without_a_folder_is_an_error() {
      let missing = vec![std::ffi::OsString::from("--extract-kit")];
      assert!(matches!(extract_kit_argument(&missing), Some(Err(_))));

      let unrelated = vec![std::ffi::OsString::from("--watch")];
      assert!(extract_kit_argument(&unrelated).is_none());
   }
}
