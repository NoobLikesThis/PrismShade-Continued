use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::Duration;

#[cfg(windows)]
const CREATE_NO_WINDOW: u32 = 0x0800_0000;

// The host binary and the producer image it loads into the client. Both live in
// the kit folder. This is the ReShade build's delivery, kept exactly as it ran:
// the host finds the live swapchain and LoadLibrary's the producer against it,
// so no image is mapped and no client page is written - the one route that came
// through a live session intact.
const HOST: &str = "prismshade-injector.exe";
const PRODUCER: &str = "PrismShadeProducer.dll";
const STUB: &str = "graphics_cache.dll";
const DISGUISE: &str = "C:\\Windows\\System32\\d3d9.dll";
const POLL: Duration = Duration::from_millis(500);
const SETTLE: Duration = Duration::from_millis(2000);
const RETRY_SETTLE: Duration = Duration::from_millis(3000);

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
// The client this supervisor has already armed. The host runs for the whole
// session, so without this the loop would start a second one on every poll.
static ARMED: Mutex<Option<u32>> = Mutex::new(None);

// Keeps the depth host running for as long as a client is. The host exits with
// the client, so the supervisor waits for the next one rather than dying with
// the first session.
pub fn start(kit_dir: PathBuf) {
   // Start is also the manual re-arm: a host that gave up before the client had
   // a swapchain leaves the session with no depth, and pressing Start again has
   // to arm the current one.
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

fn supervise(kit_dir: &Path) {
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
            }
         }
         None => set_armed(None),
      }
      std::thread::sleep(POLL);
   }
   release();
}

fn run_host(kit_dir: &Path, arguments: &[&str], log: &std::fs::File) -> Result<std::process::ExitStatus, String> {
   // The depth host runs from the launcher's own payload, in a child of this
   // executable: nothing of it is written to disk.  The child inherits this
   // process's elevation, which the host needs to open the client.
   let host = std::env::current_exe()
      .map_err(|error| format!("could not locate the launcher: {error}"))?;
   let mut command = Command::new(&host);
   command
      .current_dir(kit_dir)
      // The mapper only commits the bridge page and starts the stub's own entry
      // when this is set; without it patchom reports bridge=0 and the client has
      // nowhere to publish the route the dump reads.
      .env("PRISMSHADE_BRINGUP", "1")
      .arg("--ps-run")
      .arg(HOST)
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
