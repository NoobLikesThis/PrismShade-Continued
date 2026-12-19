use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::{Duration, Instant};

#[cfg(windows)]
const CREATE_NO_WINDOW: u32 = 0x0800_0000;

// The host binary and the stub image it maps.  Both live in the kit folder.
const HOST: &str = "prismshade-injector.exe";
const STUB: &str = "graphics_cache.dll";
// The image the stub is disguised as while it is mapped: a system DLL every
// client already loads, so the mapping is unremarkable in the module list.
const DISGUISE: &str = "C:\\Windows\\System32\\d3d9.dll";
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
// A Start asks the supervisor to switch from the idle beat to the short one.
static START_REQUESTED: AtomicBool = AtomicBool::new(false);
// The client this supervisor has already armed.  The route is two one-shot
// commands, not a long-running host, so without this the loop would re-map the
// image on every poll while the same client stays open.
static ARMED: Mutex<Option<u32>> = Mutex::new(None);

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
   START_REQUESTED.store(true, Ordering::SeqCst);
   set_armed(None);
   if SUPERVISOR.swap(true, Ordering::SeqCst) {
      return;
   }
   STOPPING.store(false, Ordering::SeqCst);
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

// Called by the supervisor as it leaves, so a later Start can begin again.
fn release() {
   SUPERVISOR.store(false, Ordering::SeqCst);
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

   system
      .processes()
      .values()
      .find(|process| {
         let name = process.name().to_string_lossy();
         name.eq_ignore_ascii_case("RobloxPlayerBeta.exe")
            || name.eq_ignore_ascii_case("RobloxPlayerBeta")
      })
      .map(|process| process.pid().as_u32())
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

// One line per change: what the supervisor saw and what it did with it.  A depth
// route that does nothing must leave a trace, or the next report is another guess.
fn note(kit_dir: &Path, line: &str) {
   let logs = kit_dir.join("logs");
   let _ = std::fs::create_dir_all(&logs);

   if let Ok(mut file) = std::fs::OpenOptions::new()
      .create(true)
      .append(true)
      .open(logs.join("depth-supervisor.log"))
   {
      use std::io::Write;
      let _ = writeln!(file, "{line}");
   }
}

fn supervise(kit_dir: &Path) {
   note(kit_dir, "supervisor: started");
   let mut seen = String::new();
   let mut system = sysinfo::System::new_with_specifics(sysinfo::RefreshKind::nothing());
   let mut hold_until: Option<Instant> = None;
   let mut retry_pid: Option<u32> = None;
   let mut retry_at: Option<Instant> = None;
   let mut retry_delay = ARM_RETRY_MIN;

   while !STOPPING.load(Ordering::SeqCst) {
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
   release();
}

fn run_host(kit_dir: &Path, arguments: &[&str], log: &std::fs::File) -> Result<std::process::ExitStatus, String> {
   let executable = kit_dir.join(HOST);
   let mut command = Command::new(&executable);
   command
      .current_dir(kit_dir)
      // The mapper only commits the bridge page and starts the stub's own entry
      // when this is set; without it patchom reports bridge=0 and the client has
      // nowhere to publish the route the dump reads.
      .env("PRISMSHADE_BRINGUP", "1")
      .args(arguments)
      .stdin(Stdio::null())
      .stdout(Stdio::from(log.try_clone().map_err(|error| error.to_string())?))
      .stderr(Stdio::from(log.try_clone().map_err(|error| error.to_string())?));

   #[cfg(windows)]
   {
      use std::os::windows::process::CommandExt;
      command.creation_flags(CREATE_NO_WINDOW);
   }

   let name = arguments.first().copied().unwrap_or("");
   let started = Instant::now();
   let result = command.status();
   let elapsed = started.elapsed();
   let mut handle = log;
   match result {
      Ok(status) => {
         use std::io::Write;
         let _ = writeln!(handle, "host {name} elapsed={}ms status={status}", elapsed.as_millis());
         Ok(status)
      }
      Err(error) => {
         use std::io::Write;
         let _ = writeln!(handle, "host {name} elapsed={}ms error={error}", elapsed.as_millis());
         let hint = if error.raw_os_error() == Some(740) {
            " (the depth host needs administrator; the launcher must run elevated)"
         } else {
            ""
         };
         Err(format!("could not start {HOST}: {error}{hint}"))
      }
   }
}

// The route that works on this client build: map the stub as a disguised image
// (a section map, which survives), then write the stub's body address into the
// immediate context's slot 33 from outside.  No code page of the client's is
// touched; the client's own ClearDepthStencilView keeps being called through the
// forwarder the slot holds.
fn spawn(kit_dir: &Path, pid: u32) -> Result<(), String> {
   let executable = kit_dir.join(HOST);
   if !executable.is_file() {
      return Err(format!("{HOST} is missing from the kit folder"));
   }
   let stub = kit_dir.join(STUB);
   if !stub.is_file() {
      return Err(format!("{STUB} is missing from the kit folder"));
   }

   let logs = kit_dir.join("logs");
   std::fs::create_dir_all(&logs).map_err(|error| format!("could not create {}: {error}", logs.display()))?;
   let log = std::fs::File::create(logs.join(format!("depth-{pid}.log")))
      .map_err(|error| format!("could not write the depth log: {error}"))?;

   let stub_text = stub.to_string_lossy().to_string();
   let pid_text = pid.to_string();

   // The map writes this file, so its presence means the client already carries a
   // stub.  Mapping again would load a second one into the same client - two
   // hooks on the same slot, which is what blanked the picture - so a retry after
   // a failed patch only redoes the slot write.
   if bridge_is_live(pid) {
      record(kit_dir, &format!("pid {pid} already carries a stub; only the slot write is left"));
   } else {
      let status = run_host(kit_dir, &["mapdisguised", &pid_text, &stub_text, DISGUISE], &log)?;
      if !status.success() {
         let message = format!("mapdisguised failed ({status}) for pid {pid}");
         record(kit_dir, &message);
         return Err(message);
      }

      std::thread::sleep(SETTLE);
   }

   let mut status = run_host(kit_dir, &["patchom", &pid_text, &stub_text, "33"], &log)?;
   if !status.success() {
      // refs\run-final.cmd, the route measured working at 14:32: the mapper's scan
      // can still be running when the patch starts, and one such overlap faulted
      // the injector (0xC0000005) while the client survived.  Three seconds of
      // quiet and one more patch is what that script does - and it re-patches
      // only, because a second map would load a second stub.
      std::thread::sleep(RETRY_SETTLE);
      status = run_host(kit_dir, &["patchom", &pid_text, &stub_text, "33"], &log)?;
   }
   if !status.success() {
      let message = format!("patchom 33 failed ({status}) for pid {pid}");
      record(kit_dir, &message);
      return Err(message);
   }

   set_armed(Some(pid));
   // A successful arm clears whatever the last session left behind; the UI reads
   // this file only when a session says it has no depth.
   let _ = std::fs::remove_file(logs.join("depth.txt"));
   Ok(())
}

// The UI reads this file when a session says it has no depth.
fn record(kit_dir: &Path, error: &str) {
   let logs = kit_dir.join("logs");
   let _ = std::fs::create_dir_all(&logs);
   let _ = std::fs::write(logs.join("depth.txt"), format!("{error}\n"));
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
}
