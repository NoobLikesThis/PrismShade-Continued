use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::Duration;

#[cfg(windows)]
const CREATE_NO_WINDOW: u32 = 0x0800_0000;

const HOST: &str = "prismshade-injector.exe";
const POLL: Duration = Duration::from_millis(500);

static STOPPING: AtomicBool = AtomicBool::new(false);
static CHILD: Mutex<Option<Child>> = Mutex::new(None);

// Keeps a depth host running for as long as the session needs one.  The host
// exits by itself when the game closes, so the supervisor waits for the next
// client rather than dying with the first session.
pub fn start(kit_dir: PathBuf) {
   stop();
   STOPPING.store(false, Ordering::SeqCst);
   let _ = std::thread::Builder::new()
      .name("prismshade-depth".into())
      .spawn(move || supervise(&kit_dir));
}

pub fn stop() {
   STOPPING.store(true, Ordering::SeqCst);
   stop_child();
}

fn supervise(kit_dir: &Path) {
   while !STOPPING.load(Ordering::SeqCst) {
      if !child_running() {
         if let Some(pid) = crate::processes::snapshot("overlay.exe").roblox.first().copied() {
            if let Err(error) = spawn(kit_dir, pid) {
               record(kit_dir, &error);
               return;
            }
         }
      }
      std::thread::sleep(POLL);
   }
   stop_child();
}

// A finished host is reaped here so the next client gets a fresh one.
fn child_running() -> bool {
   let mut guard = match CHILD.lock() {
      Ok(guard) => guard,
      Err(poisoned) => poisoned.into_inner(),
   };
   let alive = matches!(guard.as_mut().map(|child| child.try_wait()), Some(Ok(None)));
   if !alive {
      guard.take();
   }
   alive
}

fn spawn(kit_dir: &Path, pid: u32) -> Result<(), String> {
   let executable = kit_dir.join(HOST);
   if !executable.is_file() {
      return Err(format!("{HOST} is missing from the kit folder"));
   }

   let logs = kit_dir.join("logs");
   std::fs::create_dir_all(&logs).map_err(|error| format!("could not create {}: {error}", logs.display()))?;
   let file = std::fs::File::create(logs.join(format!("depth-{pid}.log")))
      .map_err(|error| format!("could not write the depth log: {error}"))?;

   let mut command = Command::new(&executable);
   command
      .current_dir(kit_dir)
      .arg("external")
      .arg(pid.to_string())
      .arg("0")
      .stdin(Stdio::null())
      .stdout(Stdio::from(file.try_clone().map_err(|error| error.to_string())?))
      .stderr(Stdio::from(file));

   #[cfg(windows)]
   {
      use std::os::windows::process::CommandExt;
      command.creation_flags(CREATE_NO_WINDOW);
   }

   let child = command.spawn().map_err(|error| format!("could not start {HOST}: {error}"))?;
   let mut guard = CHILD.lock().map_err(|_| "the depth host lock is poisoned".to_string())?;
   *guard = Some(child);
   Ok(())
}

// The UI reads this file when a session says it has no depth.
fn record(kit_dir: &Path, error: &str) {
   let logs = kit_dir.join("logs");
   let _ = std::fs::create_dir_all(&logs);
   let _ = std::fs::write(logs.join("depth.txt"), format!("{error}\n"));
}

fn stop_child() {
   let child = match CHILD.lock() {
      Ok(mut guard) => guard.take(),
      Err(poisoned) => poisoned.into_inner().take(),
   };
   if let Some(mut child) = child {
      let _ = child.kill();
      let _ = child.wait();
   }
}
