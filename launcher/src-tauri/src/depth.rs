use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::{Duration, Instant};

// The host binary and the stub image it maps.  Both live in the kit folder.
const HOST: &str = "prismshade-injector.exe";
const STUB: &str = "graphics_cache.dll";
// The image the stub is disguised as while it is mapped: a system DLL every
// client already loads, so the mapping is unremarkable in the module list.
// The directory is resolved on the machine at run time; Windows is not always
// on C:, and the 64-bit host must open the 64-bit system image.
const DISGUISE: &str = "d3d9.dll";
const DISGUISE_FALLBACK: &str = "dxgi.dll";
const POLL: Duration = Duration::from_millis(500);
// While no client is running the supervisor only has to notice one appear; a full
// process enumeration every 500 ms forever was measurable idle load.
const IDLE_POLL: Duration = Duration::from_millis(2000);
// After a client disappears (or a Start asked for an arm) stay on the short poll
// briefly so the next client is still caught quickly.
const ACTIVE_HOLD: Duration = Duration::from_secs(10);
// The mapper's own table scan runs while the client is still settling, and one
// run faulted inside the injector when the two overlapped; two seconds of quiet
// between the map and the slot write is what the scripted route uses.
const SETTLE: Duration = Duration::from_millis(2000);
// refs\run-final.cmd waits three seconds before re-running the patch.
const RETRY_SETTLE: Duration = Duration::from_millis(3000);
// An arm failure used to kill the supervisor thread for the rest of the
// process lifetime.  Retry while the client is still running, backing off so a
// bad host or missing stub is not hammered every poll.
const ARM_RETRY_MIN: Duration = Duration::from_secs(5);
const ARM_RETRY_MAX: Duration = Duration::from_secs(60);
// A host blocked in a wait or by security software must not wedge the single
// supervisor thread for the rest of the process lifetime.
const HOST_TIMEOUT: Duration = Duration::from_secs(120);
// While paused by Stop the supervisor only checks the flag, so a quick Start
// resumes the same thread instead of racing a second one in.
const PAUSE_POLL: Duration = Duration::from_millis(200);
// The loader's detection guard exits with this code when an executable section
// reaches Hyperion's 0xA000 scan floor.  The supervisor shuts off instead of
// retrying the same image, and the person sees the exact message.
pub(crate) const DETECTION_EXIT_CODE: i32 = 69;
pub(crate) const DETECTION_MESSAGE: &str =
   "error code 69 - they detected us again <3 please tell the devs to fix it ( sorry blame roblox )";

fn disguise_path() -> PathBuf {
   choose_disguise(&crate::control::system_directory())
}

fn choose_disguise(system_dir: &Path) -> PathBuf {
   for name in [DISGUISE, DISGUISE_FALLBACK] {
      let candidate = system_dir.join(name);
      if candidate.is_file() {
         return candidate;
      }
   }
   system_dir.join(DISGUISE)
}


// The map writes the bridge file, so a file newer than the client is proof that
// this client already carries a stub.  A file left by an earlier process that
// happened to be handed the same pid is not: without the age check the guard
// skipped the map for a live client, the stub was never loaded, and the patch
// reported `bridge=0` with nothing to publish to.
pub(crate) fn bridge_is_live(pid: u32) -> bool {
   let path = std::env::temp_dir().join(format!("prismshade-bridge-{pid}.txt"));
   let Ok(modified) = std::fs::metadata(&path).and_then(|meta| meta.modified()) else {
      return false;
   };
   let target = sysinfo::Pid::from_u32(pid);
   let mut system = sysinfo::System::new_with_specifics(sysinfo::RefreshKind::nothing());
   system.refresh_processes_specifics(
      sysinfo::ProcessesToUpdate::Some(&[target]),
      true,
      sysinfo::ProcessRefreshKind::everything(),
   );
   let Some(process) = system.process(target) else {
      return false;
   };
   let started = std::time::UNIX_EPOCH + Duration::from_secs(process.start_time());
   modified >= started
}

static STOPPING: AtomicBool = AtomicBool::new(false);
static SUPERVISOR: AtomicBool = AtomicBool::new(false);
// Set while the offsets updater is harvesting a route.  Only that flow may map
// the stub with a missing or stale cache; a normal session is refused before
// the host runs.
static OFFSETS_COLLECTING: AtomicBool = AtomicBool::new(false);

pub fn set_offsets_collecting(collecting: bool) {
   OFFSETS_COLLECTING.store(collecting, Ordering::SeqCst);
}
// A Start asks the supervisor to switch from the idle beat to the short one.
static START_REQUESTED: AtomicBool = AtomicBool::new(false);
// The client this supervisor has already armed.  The route is two one-shot
// commands, not a long-running host, so without this the loop would re-map the
// image on every poll while the same client stays open.
static ARMED: Mutex<Option<u32>> = Mutex::new(None);
// The kit folder the supervisor currently targets. Stored behind a mutex so
// changing the kit directory mid-session via `set_kit_dir` redirects the
// already-running supervisor thread instead of keeping the old folder forever.
static ACTIVE_KIT_DIR: Mutex<Option<PathBuf>> = Mutex::new(None);

fn set_active_kit_dir(kit_dir: PathBuf) {
   *ACTIVE_KIT_DIR.lock().unwrap_or_else(|poisoned| poisoned.into_inner()) = Some(kit_dir);
}

fn active_kit_dir(fallback: &Path) -> PathBuf {
   ACTIVE_KIT_DIR
      .lock()
      .unwrap_or_else(|poisoned| poisoned.into_inner())
      .clone()
      .unwrap_or_else(|| fallback.to_path_buf())
}

// Keeps the depth route armed for as long as a client is running.  The commands
// exit by themselves, so the supervisor waits for the next client rather than
// dying with the first session.
pub fn start(kit_dir: PathBuf) {
   // Start is also the manual re-arm.  The client builds the device it renders
   // with after launch, and the slot written at launch sits in a table nothing
   // calls - so a Start with the client already up has to write it again.
   //
   // That write used to happen inline here, which meant the launcher's command
   // blocked for the map, the settle and the patch while the window went
   // unresponsive.  Clearing the recorded arm hands the work to the supervisor
   // thread instead: same order of operations, no frozen window.
   set_active_kit_dir(kit_dir.clone());
   START_REQUESTED.store(true, Ordering::SeqCst);
   set_armed(None);
   // Clear the pause before checking for the thread: a supervisor paused by a
   // quick Stop has not exited, and resuming it is what keeps a Stop followed
   // immediately by Start from losing the supervisor for the rest of the app.
   STOPPING.store(false, Ordering::SeqCst);
   if SUPERVISOR.swap(true, Ordering::SeqCst) {
      return;
   }
   let spawned = std::thread::Builder::new()
      .name("prismshade-depth".into())
      .spawn(move || supervise(&kit_dir));
   if spawned.is_err() {
      SUPERVISOR.store(false, Ordering::SeqCst);
   }
}

pub fn stop() {
   STOPPING.store(true, Ordering::SeqCst);
}

fn armed() -> Option<u32> {
   *ARMED.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
}

fn set_armed(pid: Option<u32>) {
   *ARMED.lock().unwrap_or_else(|poisoned| poisoned.into_inner()) = pid;
}

// Readiness signal for the offsets dump: the pid has been mapped and its slot
// written, so the bridge record should be present.
pub(crate) fn is_armed(pid: u32) -> bool {
   armed() == Some(pid)
}

// The slot is written once per client.  A repeat scan of the client's memory was
// tried every five seconds so a graphics-level change would recover by itself,
// but it found already-patched tables and faulted the injector (0xC0000005), so
// the arm stays one-shot: a level change means restarting Roblox.
// The client process, found directly.  The supervisor used to ask a shared
// snapshot with a background refresher for this, and on a machine where that
// refresher had not produced anything the list stayed empty - the supervisor
// armed nothing and wrote no log, which is exactly the "installed, no depth"
// report.  Nothing here is shared: the supervisor reuses one System and does one
// refresh per poll, on a slower beat while no client is running.
fn roblox_pid(system: &mut sysinfo::System) -> Option<u32> {
   system.refresh_processes_specifics(
      sysinfo::ProcessesToUpdate::All,
      true,
      sysinfo::ProcessRefreshKind::nothing(),
   );

   let mut renamed = Vec::new();
   for process in system.processes().values() {
      let name = process.name().to_string_lossy();
      if name.eq_ignore_ascii_case("RobloxPlayerBeta.exe")
         || name.eq_ignore_ascii_case("RobloxPlayerBeta")
      {
         return Some(process.pid().as_u32());
      }
      if name.eq_ignore_ascii_case("eurotrucks2.exe") {
         renamed.push((process.pid(), name.into_owned()));
      }
   }
   if renamed.is_empty() {
      return None;
   }
   // A bootstrapper (Voidstrap-style) can rename the client to eurotrucks2.exe.
   // It only counts when RobloxPlayerBeta.dll sits beside it, which keeps our
   // own overlay and the real Euro Truck Simulator 2 out; the path is fetched
   // only for the handful of processes carrying that name.
   let targets: Vec<sysinfo::Pid> = renamed.iter().map(|(pid, _)| *pid).collect();
   system.refresh_processes_specifics(
      sysinfo::ProcessesToUpdate::Some(&targets),
      false,
      sysinfo::ProcessRefreshKind::nothing().with_exe(sysinfo::UpdateKind::OnlyIfNotSet),
   );
   renamed.into_iter().find_map(|(pid, name)| {
      let exe = system.process(pid)?.exe()?;
      let beside = exe
         .parent()
         .is_some_and(|folder| folder.join("RobloxPlayerBeta.dll").is_file());
      crate::processes::is_roblox_client(&name, || beside).then(|| pid.as_u32())
   })
}

// Once a client is armed the supervisor only needs to notice that it is still
// running; a full process enumeration twice a second was the idle cost while
// the game was open.  Refreshing the one armed pid is constant time and drops
// it from the map when it exits.
fn process_alive(system: &mut sysinfo::System, pid: u32) -> bool {
   let target = sysinfo::Pid::from_u32(pid);
   system.refresh_processes_specifics(
      sysinfo::ProcessesToUpdate::Some(&[target]),
      true,
      sysinfo::ProcessRefreshKind::nothing(),
   );
   system.process(target).is_some()
}

fn poll_delay(client_running: bool, recently_active: bool) -> Duration {
   if client_running || recently_active { POLL } else { IDLE_POLL }
}

fn next_retry_delay(current: Duration, same_client: bool) -> Duration {
   if same_client {
      (current * 2).min(ARM_RETRY_MAX)
   } else {
      ARM_RETRY_MIN
   }
}

fn fallback_logs() -> Option<PathBuf> {
   std::env::var_os("LOCALAPPDATA")
      .filter(|base| !base.is_empty())
      .map(|base| PathBuf::from(base).join("PrismShade").join("Logs"))
      .or_else(|| {
         let temp = std::env::temp_dir();
         (!temp.as_os_str().is_empty()).then(|| temp.join("PrismShade").join("Logs"))
      })
}

fn log_dirs(kit_dir: &Path) -> Vec<PathBuf> {
   let mut dirs = vec![kit_dir.join("logs")];
   if let Some(fallback) = fallback_logs() {
      if !dirs.contains(&fallback) {
         dirs.push(fallback);
      }
   }
   dirs
}

// Diagnostics must never be the reason the depth host does not run.  The kit's
// own logs folder is preferred; a read-only portable kit falls back to the
// per-user folder the kit docs name, and no log at all still lets the arm run.
fn open_log(kit_dir: &Path, name: &str, append: bool) -> Option<std::fs::File> {
   for dir in log_dirs(kit_dir) {
      if std::fs::create_dir_all(&dir).is_err() {
         continue;
      }
      let mut options = std::fs::OpenOptions::new();
      options.create(true).write(true);
      if append {
         options.append(true);
      } else {
         options.truncate(true);
      }
      if let Ok(file) = options.open(dir.join(name)) {
         return Some(file);
      }
   }
   None
}

// One line per change: what the supervisor saw and what it did with it.  A depth
// route that does nothing must leave a trace, or the next report is another guess.
// When an earlier controller exit sealed and removed the plaintext log, recreating
// the file starts with `supervisor: started` so diagnostics always see a live
// supervisor across restarts in the same launcher process.
fn note(kit_dir: &Path, line: &str) {
   use std::io::Write;
   if let Some(mut file) = open_log(kit_dir, "depth-supervisor.log", true) {
      let empty = file.metadata().map(|meta| meta.len() == 0).unwrap_or(false);
      if empty && line != "supervisor: started" {
         let _ = writeln!(file, "supervisor: started");
      }
      let _ = writeln!(file, "{line}");
   }
}

fn ensure_started_logged(kit_dir: &Path) {
   let has_log = log_dirs(kit_dir).iter().any(|dir| {
      dir.join("depth-supervisor.log")
         .metadata()
         .map(|meta| meta.len() > 0)
         .unwrap_or(false)
   });
   if !has_log {
      note(kit_dir, "supervisor: started");
   }
}

fn supervise(initial_kit_dir: &Path) {
   let initial = active_kit_dir(initial_kit_dir);
   note(&initial, "supervisor: started");
   let mut seen = String::new();
   let mut system = sysinfo::System::new_with_specifics(sysinfo::RefreshKind::nothing());
   let mut hold_until: Option<Instant> = None;
   let mut retry_pid: Option<u32> = None;
   let mut retry_at: Option<Instant> = None;
   let mut retry_delay = ARM_RETRY_MIN;

   loop {
      if STOPPING.load(Ordering::SeqCst) {
         std::thread::sleep(PAUSE_POLL);
         continue;
      }
      let current_kit = active_kit_dir(initial_kit_dir);
      let kit_dir = current_kit.as_path();
      let now = Instant::now();
      let live = match armed() {
         Some(pid) if process_alive(&mut system, pid) => Some(pid),
         Some(_) => {
            set_armed(None);
            roblox_pid(&mut system)
         }
         None => roblox_pid(&mut system),
      };
      let requested = START_REQUESTED.swap(false, Ordering::SeqCst);
      if requested {
         // A manual Start re-arms now instead of waiting out the previous failure's backoff.
         retry_pid = None;
         retry_at = None;
         retry_delay = ARM_RETRY_MIN;
         ensure_started_logged(kit_dir);
      }
      if live.is_some() || requested {
         hold_until = Some(now + ACTIVE_HOLD);
      }
      let state = match live {
         Some(pid) => format!("client pid {pid}"),
         None => "no client".to_string(),
      };

      if state != seen {
         seen = state;
         note(kit_dir, &format!("supervisor: {seen}"));
      }

      match live {
         Some(pid) => {
            if armed() != Some(pid) {
               if retry_pid.is_some_and(|failed| failed != pid) {
                  // A different client than the one that failed: its old backoff must
                  // not delay arming this one.
                  retry_pid = None;
                  retry_at = None;
                  retry_delay = ARM_RETRY_MIN;
               }
               let waiting = retry_at.is_some_and(|deadline| now < deadline);
               if !waiting {
                  // The stub rebinds its shared depth ring when the client changes
                  // shape, so arm as soon as the client exists; waiting for a 3D
                  // join only left the overlay colourless through the menu.
                  note(kit_dir, &format!("supervisor: arming depth for pid {pid}"));
                  match spawn(kit_dir, pid) {
                     Ok(()) => {
                        note(kit_dir, &format!("supervisor: armed pid {pid}"));
                        retry_pid = None;
                        retry_at = None;
                        retry_delay = ARM_RETRY_MIN;
                     }
                     Err(error) if STOPPING.load(Ordering::SeqCst) => {
                        retry_pid = None;
                        retry_at = None;
                        retry_delay = ARM_RETRY_MIN;
                        note(kit_dir, &format!("supervisor: arm stopped: {error}"));
                     }
                     Err(error) => {
                        record(kit_dir, &error);
                        let same_client = retry_pid == Some(pid);
                        retry_delay = next_retry_delay(retry_delay, same_client);
                        retry_pid = Some(pid);
                        retry_at = Some(Instant::now() + retry_delay);
                        note(kit_dir, &format!(
                           "supervisor: arm failed: {error}; retrying in {}s",
                           retry_delay.as_secs()
                        ));
                     }
                  }
               }
            }
         }
         None => {
            set_armed(None);
            retry_pid = None;
            retry_at = None;
            retry_delay = ARM_RETRY_MIN;
         }
      }
      let recently_active = hold_until.is_some_and(|deadline| now < deadline);
      std::thread::sleep(poll_delay(live.is_some(), recently_active));
   }
}

fn run_host(
   kit_dir: &Path,
   arguments: &[&str],
   log: Option<&std::fs::File>,
   offsets: Option<&Path>,
) -> Result<std::process::ExitStatus, String> {
   let executable = kit_dir.join(HOST);
   let mut command = Command::new(&executable);
   command
      .current_dir(kit_dir)
      // The mapper only commits the bridge page and starts the stub's own entry
      // when this is set; without it patchom reports bridge=0 and the client has
      // nowhere to publish the route the dump reads.
      .env("PRISMSHADE_BRINGUP", "1")
      .args(arguments)
      .stdin(Stdio::null());
   // The loader delivers the measured-camera offsets from the cache only when
   // the cache matches the running build; without the env var it falls back to
   // the stub's baked constants, which go stale after a Roblox update.
   if let Some(entry) = offsets {
      command.env("PRISMSHADE_OFFSETS", entry.join("offsets.json"));
   }
   crate::control::hide_console(&mut command);
   let redirected = |log: Option<&std::fs::File>| {
      log.and_then(|file| file.try_clone().ok())
         .map(Stdio::from)
         .unwrap_or_else(Stdio::null)
   };
   command.stdout(redirected(log)).stderr(redirected(log));

   let name = arguments.first().copied().unwrap_or("");
   let started = Instant::now();
   let mut child = match command.spawn() {
      Ok(child) => child,
      Err(error) => {
         if let Some(file) = log {
            use std::io::Write;
            let mut handle = file;
            let _ = writeln!(handle, "host {name} elapsed={}ms error={error}", started.elapsed().as_millis());
         }
         let hint = if error.raw_os_error() == Some(740) {
            " (the depth host needs administrator; the launcher must run elevated)"
         } else {
            ""
         };
         return Err(format!("could not start {HOST}: {error}{hint}"));
      }
   };
   let deadline = started + HOST_TIMEOUT;
   let result = loop {
      match child.try_wait() {
         Ok(Some(status)) => break Ok(status),
         Ok(None) if STOPPING.load(Ordering::SeqCst) => {
            let _ = child.kill();
            let _ = child.wait();
            break Err("stopped".to_string());
         }
         Ok(None) if Instant::now() >= deadline => {
            let _ = child.kill();
            let _ = child.wait();
            break Err(format!("timed out after {}s", HOST_TIMEOUT.as_secs()));
         }
         Ok(None) => std::thread::sleep(Duration::from_millis(50)),
         Err(error) => {
            let _ = child.kill();
            let _ = child.wait();
            break Err(error.to_string());
         }
      }
   };
   let elapsed = started.elapsed();
   if let Some(file) = log {
      use std::io::Write;
      let mut handle = file;
      match &result {
         Ok(status) => {
            let _ = writeln!(handle, "host {name} elapsed={}ms status={status}", elapsed.as_millis());
         }
         Err(error) => {
            let _ = writeln!(handle, "host {name} elapsed={}ms error={error}", elapsed.as_millis());
         }
      }
   }
   result.map_err(|error| format!("{HOST} {name}: {error}"))
}

fn stopped() -> bool {
   STOPPING.load(Ordering::SeqCst)
}

// The route that works on this client build: map the stub as a disguised image
// (a section map, which survives), then write the stub's body address into the
// immediate context's slot 33 from outside.  No code page of the client's is
// touched; the client's own ClearDepthStencilView keeps being called through the
// forwarder the slot holds.
fn spawn(kit_dir: &Path, pid: u32) -> Result<(), String> {
   if stopped() {
      return Err("stopped".to_string());
   }
   // The offsets updater maps the stub to harvest a fresh route; every normal
   // session needs the complete per-build dump before any host process runs.
   let offsets_entry = if OFFSETS_COLLECTING.load(Ordering::SeqCst) {
      None
   } else {
      let entry = crate::offsets::current_entry(Some(kit_dir))?;
      // A leftover Roblox process from before an update would receive offsets
      // for the newer build; the loader rejects those, so refuse it here too.
      let local = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_default();
      if let Some(expected) = crate::roblox::detect(&local).client {
         let target = sysinfo::Pid::from_u32(pid);
         let mut system = sysinfo::System::new_with_specifics(sysinfo::RefreshKind::nothing());
         system.refresh_processes_specifics(
            sysinfo::ProcessesToUpdate::Some(&[target]),
            true,
            sysinfo::ProcessRefreshKind::nothing().with_exe(sysinfo::UpdateKind::OnlyIfNotSet),
         );
         let running = system
            .process(target)
            .and_then(|process| process.exe())
            .map(Path::to_path_buf);
         if let (Some(running), Some(expected_id)) = (running, crate::offsets::pe_identity(&expected)) {
            if let Some(running_id) = crate::offsets::pe_identity(&running) {
               if expected_id != running_id {
                  return Err("Roblox is running an older client build. Close Roblox, then start the session again.".to_string());
               }
            }
         }
      }
      Some(entry)
   };
   let executable = kit_dir.join(HOST);
   if !executable.is_file() {
      return Err(format!("{HOST} is missing from the kit folder"));
   }
   let stub = kit_dir.join(STUB);
   if !stub.is_file() {
      return Err(format!("{STUB} is missing from the kit folder"));
   }

   // A missing or read-only logs folder is a diagnostics problem, not an arm
   // failure: the host runs with its streams on null if no log can be opened.
   let log = open_log(kit_dir, &format!("depth-{pid}.log"), false);

   let stub_text = stub.to_string_lossy().to_string();
   let pid_text = pid.to_string();
   let disguise = disguise_path().to_string_lossy().to_string();

   // The map writes this file, so its presence means the client already carries a
   // stub.  Mapping again would load a second one into the same client - two
   // hooks on the same slot, which is what blanked the picture - so a retry after
   // a failed patch only redoes the slot write.
   if bridge_is_live(pid) {
      record(kit_dir, &format!("pid {pid} already carries a stub; only the slot write is left"));
   } else {
      let status = run_host(kit_dir, &["mapdisguised", &pid_text, &stub_text, &disguise], log.as_ref(), offsets_entry.as_deref())?;
      if !status.success() {
         if status.code() == Some(DETECTION_EXIT_CODE) {
            return Err(detection_stop(kit_dir, pid));
         }
         let message = format!("mapdisguised failed ({status}) for pid {pid}");
         record(kit_dir, &message);
         return Err(message);
      }

      if stopped() {
         return Err("stopped".to_string());
      }
      std::thread::sleep(SETTLE);
      if stopped() {
         return Err("stopped".to_string());
      }
   }

   let mut status = run_host(kit_dir, &["patchom", &pid_text, &stub_text, "33"], log.as_ref(), offsets_entry.as_deref())?;
   if !status.success() {
      // refs\run-final.cmd, the route measured working at 14:32: the mapper's scan
      // can still be running when the patch starts, and one such overlap faulted
      // the injector (0xC0000005) while the client survived.  Three seconds of
      // quiet and one more patch is what that script does - and it re-patches
      // only, because a second map would load a second stub.
      if stopped() {
         return Err("stopped".to_string());
      }
      std::thread::sleep(RETRY_SETTLE);
      if stopped() {
         return Err("stopped".to_string());
      }
      status = run_host(kit_dir, &["patchom", &pid_text, &stub_text, "33"], log.as_ref(), offsets_entry.as_deref())?;
   }
   if !status.success() {
      if status.code() == Some(DETECTION_EXIT_CODE) {
         return Err(detection_stop(kit_dir, pid));
      }
      let message = format!("patchom 33 failed ({status}) for pid {pid}");
      record(kit_dir, &message);
      return Err(message);
   }

   set_armed(Some(pid));
   // A successful arm clears whatever the last session left behind; the UI reads
   // this file only when a session says it has no depth.
   clear_record(kit_dir);
   Ok(())
}

// The loader refused the image because an executable section reached the
// Hyperion scan floor.  Stop the supervisor so it cannot retry the same image,
// record the exact message for diagnostics, and show it once.
fn detection_stop(kit_dir: &Path, pid: u32) -> String {
   record(kit_dir, DETECTION_MESSAGE);
   note(kit_dir, &format!("supervisor: detection guard tripped for pid {pid}; shutting off"));
   STOPPING.store(true, Ordering::SeqCst);
   crate::show_detection_popup();
   DETECTION_MESSAGE.to_string()
}

// The UI reads this file when a session says it has no depth.
fn record(kit_dir: &Path, error: &str) {
   use std::io::Write;
   if let Some(mut file) = open_log(kit_dir, "depth.txt", false) {
      let _ = writeln!(file, "{error}");
   }
}

fn clear_record(kit_dir: &Path) {
   for dir in log_dirs(kit_dir) {
      let _ = std::fs::remove_file(dir.join("depth.txt"));
   }
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn idle_poll_is_slower_until_a_client_or_start_is_active() {
      assert_eq!(poll_delay(false, false), IDLE_POLL);
      assert_eq!(poll_delay(true, false), POLL);
      assert_eq!(poll_delay(false, true), POLL);
      assert_eq!(poll_delay(true, true), POLL);
      assert!(IDLE_POLL > POLL);
   }

   #[test]
   fn process_alive_tracks_the_current_process() {
      let mut system = sysinfo::System::new_with_specifics(sysinfo::RefreshKind::nothing());
      assert!(process_alive(&mut system, std::process::id()));
   }

   #[test]
   fn arm_retry_backs_off_and_resets_for_a_new_client() {
      let first = next_retry_delay(ARM_RETRY_MIN, false);
      assert_eq!(first, ARM_RETRY_MIN);
      let second = next_retry_delay(first, true);
      assert_eq!(second, ARM_RETRY_MIN * 2);
      let capped = next_retry_delay(ARM_RETRY_MAX, true);
      assert_eq!(capped, ARM_RETRY_MAX);
      assert_eq!(next_retry_delay(ARM_RETRY_MAX, false), ARM_RETRY_MIN);
   }

   #[test]
   fn detection_guard_reports_the_exact_code_and_message() {
      assert_eq!(DETECTION_EXIT_CODE, 69);
      assert_eq!(
         DETECTION_MESSAGE,
         "error code 69 - they detected us again <3 please tell the devs to fix it ( sorry blame roblox )"
      );
   }

   #[test]
   fn the_disguise_uses_the_system_directory_and_falls_back_to_dxgi() {
      let folder = std::env::temp_dir().join(format!("prismshade-disguise-test-{}", std::process::id()));
      let _ = std::fs::remove_dir_all(&folder);
      std::fs::create_dir_all(&folder).unwrap();
      // Nothing present: keep the measured name and let the host report the miss.
      assert_eq!(choose_disguise(&folder), folder.join(DISGUISE));
      std::fs::write(folder.join(DISGUISE_FALLBACK), b"x").unwrap();
      assert_eq!(choose_disguise(&folder), folder.join(DISGUISE_FALLBACK));
      std::fs::write(folder.join(DISGUISE), b"x").unwrap();
      assert_eq!(choose_disguise(&folder), folder.join(DISGUISE));
      let _ = std::fs::remove_dir_all(&folder);
   }

   #[test]
   fn active_kit_dir_updates_dynamically() {
      let fallback = PathBuf::from("C:\\prismshade-fallback-kit");
      let updated = PathBuf::from("C:\\prismshade-updated-kit");
      set_active_kit_dir(updated.clone());
      assert_eq!(active_kit_dir(&fallback), updated);
      let switched = PathBuf::from("C:\\prismshade-switched-kit");
      set_active_kit_dir(switched.clone());
      assert_eq!(active_kit_dir(&fallback), switched);
   }
}
