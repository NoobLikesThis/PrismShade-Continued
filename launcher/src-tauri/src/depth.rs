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

   // The entry-patch route is chosen by a flag file the host reads from its own
   // working directory, and the interactive launcher had no way to write one.  A
   // session started from the GUI therefore took the old route and reported no
   // depth while the very same host patched fine when the test script wrote this
   // file.  kit_dir is the host's current_dir below, so the flag lands where the
   // host looks for it.  This one stays unconditional: it only changes which route
   // the host takes against an already-unpatched client.
   // The entry-patch route is the one that kills the client: the mapper turns this
   // flag into bridge word 0x390, the stub writes a 25-byte jump into the client's
   // own OMSetRenderTargets, and every session that reached it died inside a second
   // (18:52: client-gone at 590 ms).  The producer that needs no code write is the
   // clone: install_context_capture copies the context table, points one slot at
   // this image and flips the object's vptr, which is the same data write the
   // Present hook already survives.  Removing these flags selects it.
   for stale in ["prismshade-om-patch.flag", "prismshade-inline-om.flag"] {
      let _ = std::fs::remove_file(kit_dir.join(stale));
   }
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
   // How the crashing actually stopped on 15 Nov and again at 21:03 today: the
   // clear entry stays patched for one short window and is then put back byte for
   // byte, so the page is clean for the rest of the session.  Without the restore
   // the 12-byte jump sits in ClearDepthStencilView for the whole run and the client
   // ends about ten seconds in (20:49, pid 141416, no `window restored` line at all;
   // 22:25, pid 146328, same).  One window, never repeated: five windows at 21:41 and
   // a single twenty second window at 22:15 both ended the session.
   let hold = std::env::var("PRISMSHADE_LAUNCHER_HOLD_MS")
      .unwrap_or_else(|_| "2000".to_string());
   let _ = std::fs::write(temp.join("prismshade-code-patch.flag"), b"1");
   // The OM entry is NOT armed.  Measured 21:32: patching d3d11s
   // OMSetRenderTargets while it is hot on the render thread took the client down
   // inside four seconds (protect on the second cycle came back 0xc000010a).  The
   // clear entry is the cold one, so it is the one that gets patched.
   // Per-frame depth has to come from an entry the client calls every frame.
   // The clear entry is set up once per render target, so a window on it yields
   // three takes and then silence.  OMSetRenderTargets runs ~55 500 times a
   // minute; the 41 700-call death that made this look fatal was our own second
   // patch landing on our first jump (publish_relay now refuses an entry that
   // already starts 48 B8), so a single window on it is the untried shape.
   // Measured 18:40: the OM entry patched on its own ran 24 300 calls with no
   // copy at all and the client still ended.  A per-frame entry is not available
   // on this client, so the launcher arms the clear entry only.
   let _ = std::fs::remove_file(temp.join("prismshade-om-relay.flag"));
   // stub when this file exists, so a session started from the GUI used to fall
   // back to the raster; the operator wants the game's own buffer and accepts
   // that the client's guard may end the process while that route is being
   // worked on.  Written every spawn so it cannot be lost between sessions.
   // Nothing is written into the client any more: the game loads ReShade as
   // its dxgi proxy and the addon beside it reads depth through ReShade.
   PATCH_ARMED.store(false, Ordering::SeqCst);
   if let Ok(mut guard) = LAST_LOG.lock() {
      *guard = Some(logs.join(format!("depth-{pid}.log")));
   }

   let mut command = Command::new(&executable);
   command
      .current_dir(kit_dir)
      .arg("external")
      .arg(pid.to_string())
      .arg("0")
      // Body stage 23 is the capture route: the depth view arrives on the
      // client's own OMSetRenderTargets, the shared surface is created and its
      // handle published, and nothing is asked of the immediate context.  The
      // swapchain clone is installed from this process, so the client's table
      // write and the Present entry both come from outside it.
      // 24, not 23: stage 23 is the capture-proof seam - it creates the shared
      // surface and publishes its handle but deliberately skips the blit, so the
      // overlay opens a surface that was never filled and shows nothing.  24 runs
      // the same copy the internal build does and publishes real depth.
      // The producer is mapped into the client and told which swapchain the
      // mapper already found; the client's own folder is never touched.
      .env("PRISMSHADE_RESTORE_MS", hold.clone())
      .env("PRISMSHADE_CYCLES",
         std::env::var("PRISMSHADE_LAUNCHER_CYCLES").unwrap_or_else(|_| "1".to_string()))
      .env("PRISMSHADE_CYCLE_IDLE_MS",
         std::env::var("PRISMSHADE_LAUNCHER_IDLE_MS").unwrap_or_else(|_| "1500".to_string()))
      .env("PRISMSHADE_LOAD_PROXY",
         kit_dir.join("PrismShadeProducer.dll").to_string_lossy().to_string())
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