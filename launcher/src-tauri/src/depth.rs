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
// One supervisor, ever.  Every Start used to stop the old thread and spawn a
// new one, and the new thread could look at a host that had not been reaped
// yet, spawn its own, and leave the first one orphaned in the same client -
// which is the double load.
static SUPERVISOR: AtomicBool = AtomicBool::new(false);

// Which log the running host writes, and whether this spawn asked for the
// in-process route.  Both are needed after the host exits: a patched session that
// loses the client has to leave the next launch on the safe path by itself, because
// the operator should not have to remember that a flag file is the thing that
// crashes it.
static LAST_LOG: Mutex<Option<PathBuf>> = Mutex::new(None);
static PATCH_ARMED: AtomicBool = AtomicBool::new(false);

// Keeps a depth host running for as long as the session needs one.  The host
// exits by itself when the game closes, so the supervisor waits for the next
// client rather than dying with the first session.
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
   stop_child();
}

// Called by the supervisor as it leaves, so a later Start can begin again.
fn release() {
   SUPERVISOR.store(false, Ordering::SeqCst);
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
   release();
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
      disarm_after_loss();
   }
   alive
}

// A patched session that loses the client takes the opt-in with it.  The route maps
// the stub into the game and the game has died inside the first second of every run
// that reached the entry patch, so the marker cannot be left standing: the next
// launch would crash again without anybody asking for it.  Reads the host's own log
// rather than guessing from the exit code, and leaves the evidence beside it.
fn disarm_after_loss() {
   if !PATCH_ARMED.swap(false, Ordering::SeqCst) {
      return;
   }
   let log = match LAST_LOG.lock() {
      Ok(mut guard) => guard.take(),
      Err(poisoned) => poisoned.into_inner().take(),
   };
   let Some(log) = log else { return };
   let text = std::fs::read_to_string(&log).unwrap_or_default();
   // A session that published frames is a live route, not a loss; only a client
   // that vanished before a single frame is the crash this removes the marker for.
   if text.contains("frames=0") || text.contains("client-gone") {
      let kit = match log.parent().and_then(|logs| logs.parent()) {
         Some(kit) => kit.to_path_buf(),
         None => return,
      };
      let marker = kit.join("client").join("prismshade-real-depth.flag");
      let _ = std::fs::remove_file(&marker);
      let _ = std::fs::remove_file(kit.join("client").join("prismshade-client-patch.flag"));
      // The entry-patch opt-in lives beside the host, not in client\: a lost
      // client takes it with it, the same rule the client-side flags follow.
      let _ = std::fs::remove_file(kit.join("prismshade-om-patch.flag"));
      let why = text
         .lines()
         .rev()
         .find(|line| line.contains("client-gone") || line.contains("result frames="))
         .unwrap_or("client lost before the first frame");
      let _ = std::fs::write(
         kit.join("logs").join("real-depth-disarmed.txt"),
         format!(
            "the in-process route lost the client, so the opt-in was removed
{}
run enable-real-depth.cmd to try it again
",
            why.trim()
         ),
      );
      record(
         &kit,
         "real depth is off: the client died on the in-process route, marker removed",
      );
   }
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

   // The entry-patch route is chosen by a flag file beside the host executable
   // (flag_file_present in the mapper reads its own exe's folder, which is
   // kit_dir: the spawn below sets current_dir to it).  It turns into bridge
   // word 0x390, the stub publishes the relay record, and the host completes it
   // from outside: read the prologue, build the trampoline, flip the entry.
   // Measured 19 Nov on the bench with this exact shape: relay x2, entry
   // flips, 212 fresh depth records in 55 s (seq 320 -> 5162), client alive
   // the whole window.  The inline 5-byte route stays off: the relay is the
   // shape that both survived and published.
   // This one is written every spawn so it cannot be lost between sessions.
   std::fs::write(kit_dir.join("prismshade-om-patch.flag"), b"1")
      .map_err(|error| format!("could not arm the entry patch: {error}"))?;
   let _ = std::fs::remove_file(kit_dir.join("prismshade-inline-om.flag"));
   // The producer's route is chosen by flag files in the operator's temp folder,
   // not by anything beside the kit: the image is mapped into the client and reads
   // GetTempPathW from there.  A GUI session that writes nothing lands the mapper
   // and never arms the detour, which reads as "mapped, no depth" - exactly the
   // difference between a scripted run and a launcher run.
   let temp = std::env::temp_dir();
   for stale in [
      "prismshade-guard.flag",
      "prismshade-map-only.flag",
      "prismshade-break.flag",
      "prismshade-break-late.flag",
      "prismshade-vptr.flag",
      "prismshade-probe.flag",
      "prismshade-rehunt.flag",
      "prismshade-vtable-slot.flag",
      "prismshade-silent.flag",
   ] {
      let _ = std::fs::remove_file(temp.join(stale));
   }
   // Temp-folder bisect flags stay off: the map-only/break shapes are for
   // reading a failure, not for running.
   let temp = std::env::temp_dir();
   for stale in [
      "prismshade-guard.flag",
      "prismshade-map-only.flag",
      "prismshade-break.flag",
      "prismshade-break-late.flag",
      "prismshade-vptr.flag",
      "prismshade-probe.flag",
      "prismshade-rehunt.flag",
      "prismshade-vtable-slot.flag",
      "prismshade-silent.flag",
   ] {
      let _ = std::fs::remove_file(temp.join(stale));
   }
   // The patch STANDS only inside its window.  The 19:13 GUI run measured the
   // standing shape against the live client: both relays landed, the clear
   // detour sampled at 1.39 s, and the client's own guard pulled the floor out
   // at 1.84 s (rip in a freed d3d11 page, 0xC0000005).  The 2 s restored
   // window is the shape the record shows surviving with real depth (alive
   // 258 s), so the window is on and the host re-arms it every cycle.
   // The producer/pipe route (LOAD_PROXY) is retired: the stub is the
   // producer, it publishes the shared surface on the bridge, and the host
   // forwards the handle to the overlay.
   // The park tail is the mapper's default since 19 Nov; the return tail (the
   // shape that put a pool worker into stack garbage ~5.9 s after a clean blob
   // completion) only comes back with PRISMSHADE_ENTRY_TAIL=r, which nothing
   // here sets.
   // ARM_STUB is what actually maps PrismShadeDepthStub.dll beside the host:
   // without it the external host logs armed=0 and the session falls back to
   // the raster.
   PATCH_ARMED.store(true, Ordering::SeqCst);
   if let Ok(mut guard) = LAST_LOG.lock() {
      *guard = Some(logs.join(format!("depth-{pid}.log")));
   }

   let mut command = Command::new(&executable);
   command
      .current_dir(kit_dir)
      .arg("external")
      .arg(pid.to_string())
      .arg("0")
      // Body stage 24, not 23: 23 is the retired capture-proof seam (surface
      // and handle exist, blit deliberately skipped, overlay shows nothing).
      // 24 runs the copy and publishes real depth, measured end to end.
      // PATCH_SWAPCHAIN=1 + the om-patch flag beside the host select the
      // entry-patch route: the stub publishes the relay record, the host
      // builds the trampoline and flips the entry from outside, and the
      // detour samples on the client's own render thread.
      // Window mode: the standing patch ended the live session 1.8 s after the
      // second relay landed (19:13 GUI run, rip in a freed d3d11 page), while a
      // 2 s restored window is the measured survivor (real depth, alive 258 s).
      // With PRISMSHADE_RESTORE_MS on, the mapper arms single-site window mode:
      // one site (the clear, the one that carries the view), the copy inside
      // its detour, and the host re-arms the window every cycle - depth bursts
      // every ~3.5 s for as long as the session lives.
      .env("PRISMSHADE_BODY_STAGE", "24")
      .env("PRISMSHADE_PATCH_SWAPCHAIN", "1")
      .env("PRISMSHADE_ARM_STUB", "1")
      .env("PRISMSHADE_RESTORE_MS",
         std::env::var("PRISMSHADE_LAUNCHER_HOLD_MS").unwrap_or_else(|_| "2000".to_string()))
      // One mapper cycle: the mapper opens and restores the first window itself,
      // and the depth host's re-arm clock takes over for the rest of the
      // session, so the two never double-write the same entry.
      .env("PRISMSHADE_CYCLES",
         std::env::var("PRISMSHADE_LAUNCHER_CYCLES").unwrap_or_else(|_| "1".to_string()))
      .env("PRISMSHADE_CYCLE_IDLE_MS",
         std::env::var("PRISMSHADE_LAUNCHER_IDLE_MS").unwrap_or_else(|_| "1500".to_string()))
      .stdin(Stdio::null())
      .stdout(Stdio::from(file.try_clone().map_err(|error| error.to_string())?))
      .stderr(Stdio::from(file));

   #[cfg(windows)]
   {
      use std::os::windows::process::CommandExt;
      command.creation_flags(CREATE_NO_WINDOW);
   }

   let child = command.spawn().map_err(|error| {
      // 740 is ERROR_ELEVATION_REQUIRED: the host asks for administrator and this
      // process does not have it.  It is a different failure from "the exe is
      // missing" and the launcher now carries the same manifest, so if it ever
      // shows up the build is wrong and the message says which one it is.
      let hint = if error.raw_os_error() == Some(740) {
         " (the depth host needs administrator; the launcher must run elevated)"
      } else {
         ""
      };
      let message = format!("could not start {HOST}: {error}{hint}");
      record(kit_dir, &message);
      std::eprintln!("{message}");
      message
   })?;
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