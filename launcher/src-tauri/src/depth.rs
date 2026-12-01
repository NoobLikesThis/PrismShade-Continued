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
const POLL: Duration = Duration::from_millis(500);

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

// `external <pid> 0` is the host that serves the depth pipe: it waits for the
// client's swapchain, loads PRISMSHADE_LOAD_PROXY into the client against it,
// and forwards the shared section the overlay opens. `0` is "until the client
// exits" - the same argument the working scripted route passed.
fn spawn(kit_dir: &Path, pid: u32) -> Result<(), String> {
   let executable = kit_dir.join(HOST);
   if !executable.is_file() {
      return Err(format!("{HOST} is missing from the kit folder"));
   }
   let producer = kit_dir.join(PRODUCER);
   if !producer.is_file() {
      return Err(format!("{PRODUCER} is missing from the kit folder"));
   }

   let logs = kit_dir.join("logs");
   std::fs::create_dir_all(&logs).map_err(|error| format!("could not create {}: {error}", logs.display()))?;
   let log = std::fs::File::create(logs.join(format!("depth-{pid}.log")))
      .map_err(|error| format!("could not write the depth log: {error}"))?;

   let pid_text = pid.to_string();
   let mut command = Command::new(&executable);
   command
      .current_dir(kit_dir)
      .env("PRISMSHADE_LOAD_PROXY", &producer)
      .args(["external", &pid_text, "0"])
      .stdin(Stdio::null())
      .stdout(Stdio::from(log.try_clone().map_err(|error| error.to_string())?))
      .stderr(Stdio::from(log.try_clone().map_err(|error| error.to_string())?));

   #[cfg(windows)]
   {
      use std::os::windows::process::CommandExt;
      command.creation_flags(CREATE_NO_WINDOW);
   }

   command
      .spawn()
      .map_err(|error| {
         let hint = if error.raw_os_error() == Some(740) {
            " (the depth host needs administrator; the launcher must run elevated)"
         } else {
            ""
         };
         format!("could not start {HOST}: {error}{hint}")
      })?;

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
