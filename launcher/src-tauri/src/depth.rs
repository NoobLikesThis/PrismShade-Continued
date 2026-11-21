use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::{Duration, Instant};

#[cfg(windows)]
const CREATE_NO_WINDOW: u32 = 0x0800_0000;

// The host binary and the stub image it maps.  Both live in the kit folder.
const HOST: &str = "prismshade-injector.exe";
const STUB: &str = "PrismShadeDepthStub.dll";
// The image the stub is disguised as while it is mapped: a system DLL every
// client already loads, so the mapping is unremarkable in the module list.
const DISGUISE: &str = "C:\\Windows\\System32\\d3d9.dll";
const POLL: Duration = Duration::from_millis(500);
// The mapper's own table scan runs while the client is still settling, and one
// run faulted inside the injector when the two overlapped; two seconds of quiet
// between the map and the slot write is what the scripted route uses.
const SETTLE: Duration = Duration::from_millis(2000);
// refs\run-final.cmd waits three seconds before re-running the patch.
const RETRY_SETTLE: Duration = Duration::from_millis(3000);
// A graphics-level change rebuilds the client's device, and the new context
// carries its own vtable: the slot written at map time is never called again, so
// depth died until Roblox was restarted.  The slot write is idempotent (the
// forward always comes from d3d11's own module table, never from the slot it
// replaces), so it is repeated while the same client runs.
const REARM: Duration = Duration::from_secs(5);

// The map writes the bridge file, so a file newer than the client is proof that
// this client already carries a stub.  A file left by an earlier process that
// happened to be handed the same pid is not: without the age check the guard
// skipped the map for a live client, the stub was never loaded, and the patch
// reported `bridge=0` with nothing to publish to.
fn bridge_is_live(pid: u32) -> bool {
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
// The client this supervisor has already armed.  The route is two one-shot
// commands, not a long-running host, so without this the loop would re-map the
// image on every poll while the same client stays open.
static ARMED: Mutex<Option<u32>> = Mutex::new(None);

// Keeps the depth route armed for as long as a client is running.  The commands
// exit by themselves, so the supervisor waits for the next client rather than
// dying with the first session.
pub fn start(kit_dir: PathBuf) {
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

// Only the slot write: the stub is already mapped, and mapping again would load
// a second one into the same client.
fn rearm(kit_dir: &Path, pid: u32) -> Result<(), String> {
   let logs = kit_dir.join("logs");
   let _ = std::fs::create_dir_all(&logs);
   let log = std::fs::OpenOptions::new()
      .create(true)
      .append(true)
      .open(logs.join(format!("depth-{pid}.log")))
      .map_err(|error| format!("could not open the depth log: {error}"))?;
   let stub = kit_dir.join(STUB);
   let pid_text = pid.to_string();
   let status = run_host(kit_dir, &["patchom", &pid_text, &stub.to_string_lossy(), "33"], &log)?;
   if !status.success() {
      return Err(format!("rearm patchom 33 failed ({status}) for pid {pid}"));
   }
   Ok(())
}

fn supervise(kit_dir: &Path) {
   let mut last_rearm = Instant::now();
   while !STOPPING.load(Ordering::SeqCst) {
      let live = crate::processes::snapshot("overlay.exe").roblox.first().copied();
      match live {
         Some(pid) => {
            if armed() != Some(pid) {
               if let Err(error) = spawn(kit_dir, pid) {
                  record(kit_dir, &error);
                  release();
                  return;
               }
               last_rearm = Instant::now();
            } else if last_rearm.elapsed() >= REARM {
               last_rearm = Instant::now();
               if let Err(error) = rearm(kit_dir, pid) {
                  record(kit_dir, &error);
               }
            }
         }
         None => set_armed(None),
      }
      std::thread::sleep(POLL);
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

   command
      .status()
      .map_err(|error| {
         let hint = if error.raw_os_error() == Some(740) {
            " (the depth host needs administrator; the launcher must run elevated)"
         } else {
            ""
         };
         format!("could not start {HOST}: {error}{hint}")
      })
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
