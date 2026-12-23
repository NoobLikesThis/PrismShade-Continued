use std::path::Path;

use serde::Serialize;
use sysinfo::{ProcessRefreshKind, ProcessesToUpdate, RefreshKind, System, UpdateKind};

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct Running {
   pub injector: bool,
   pub overlay: bool,
   /// Where the running overlay lives. A second copy - an older install, a stale
   /// extraction - is what makes a session appear to do nothing: the launcher sees
   /// "an overlay is already running" and leaves it alone.
   pub overlay_path: Option<std::path::PathBuf>,
   /// Every running overlay, so a stale one can be closed by pid.
   pub overlay_pids: Vec<u32>,
   pub roblox: Vec<u32>,
}

fn same_name(left: &str, right: &str) -> bool {
   left.eq_ignore_ascii_case(right)
}

// The standard client, or a client a bootstrapper renamed to eurotrucks2.exe, which only counts
// when RobloxPlayerBeta.dll sits beside it so the kit's own overlay and the real game are skipped.
pub fn is_roblox_client(name: &str, beside_library: impl FnOnce() -> bool) -> bool {
   same_name(name, "RobloxPlayerBeta.exe") || (same_name(name, "eurotrucks2.exe") && beside_library())
}

/// How often the background refresher takes a snapshot. Enumerating every process
/// costs about eleven milliseconds on a machine with four hundred of them, and the
/// window asks for the answer on four different timers - so one thread pays that
/// price on a fixed beat and every caller reads the last answer.
const REFRESH_EVERY: std::time::Duration = std::time::Duration::from_millis(900);

/// The last snapshot, and who is refreshing it.
static LATEST: std::sync::Mutex<Option<Running>> = std::sync::Mutex::new(None);
static REFRESHER: std::sync::OnceLock<()> = std::sync::OnceLock::new();
// Read by the refresher on every cycle. The first caller can pass the fallback
// "overlay.exe" before the kit reports its spoofed name (eurotrucks2.exe);
// leaking that first string pinned the thread to the wrong process forever.
static OVERLAY_NAME: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());

fn current_overlay_name() -> String {
   OVERLAY_NAME
      .lock()
      .unwrap_or_else(|poisoned| poisoned.into_inner())
      .clone()
}

fn remember_overlay_name(overlay_name: &str) -> bool {
   let mut name = OVERLAY_NAME.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
   if *name == overlay_name {
      return false;
   }
   *name = overlay_name.to_string();
   true
}

// Consumers poll the snapshot from the launcher window.  While nobody has
// asked recently (window hidden or minimised), the refresher backs off instead
// of enumerating every process on the machine every 900 ms.
static LAST_REQUEST: std::sync::Mutex<Option<std::time::Instant>> =
   std::sync::Mutex::new(None);

fn note_request() {
   if let Ok(mut last) = LAST_REQUEST.lock() {
      *last = Some(std::time::Instant::now());
   }
}

fn idle_for_long() -> bool {
   LAST_REQUEST
      .lock()
      .ok()
      .and_then(|last| *last)
      .map_or(true, |at| at.elapsed() >= std::time::Duration::from_secs(4))
}

fn refresher() {
   std::thread::spawn(move || loop {
      let name = current_overlay_name();
      let fresh = snapshot_fresh(&name);
      if current_overlay_name() == name {
         if let Ok(mut latest) = LATEST.lock() {
            *latest = Some(fresh);
         }
      }
      std::thread::sleep(if idle_for_long() {
         std::time::Duration::from_secs(4)
      } else {
         REFRESH_EVERY
      });
   });
}

pub fn snapshot(overlay_name: &str) -> Running {
   note_request();
   if remember_overlay_name(overlay_name) {
      // The stored snapshot was taken against another name; drop it so this call
      // answers against the name it was given.
      if let Ok(mut latest) = LATEST.lock() {
         *latest = None;
      }
   }
   REFRESHER.get_or_init(refresher);

   if let Ok(latest) = LATEST.lock() {
      if let Some(running) = latest.as_ref() {
         return running.clone();
      }
   }

   // First call, before the thread has produced anything.
   snapshot_fresh(overlay_name)
}

/// Takes a new snapshot and replaces the cached one. Session start uses this after
/// killing an old controller so a cached "injector running" cannot skip the new one.
pub fn fresh(overlay_name: &str) -> Running {
   note_request();
   remember_overlay_name(overlay_name);
   let running = snapshot_fresh(overlay_name);
   if let Ok(mut latest) = LATEST.lock() {
      *latest = Some(running.clone());
   }
   running
}

fn snapshot_fresh(overlay_name: &str) -> Running {
   let mut system = System::new_with_specifics(RefreshKind::nothing());

   // Names first. Resolving every process's image path is the expensive half of a
   // snapshot - it opens each process - and it is only needed to tell our overlay
   // apart from a game that happens to share its name. So: one pass over names,
   // then the path for the handful of processes whose name is in question.
   system.refresh_processes_specifics(ProcessesToUpdate::All, true, ProcessRefreshKind::nothing());

   struct Named {
      pid: sysinfo::Pid,
      name: String,
   }

   let mut named: Vec<Named> = system
      .processes()
      .values()
      .map(|process| Named { pid: process.pid(), name: process.name().to_string_lossy().to_string() })
      .collect();

   let doubted: Vec<sysinfo::Pid> = named
      .iter()
      .filter(|entry| same_name(&entry.name, overlay_name) || same_name(&entry.name, "eurotrucks2.exe"))
      .map(|entry| entry.pid)
      .collect();

   if !doubted.is_empty() {
      system.refresh_processes_specifics(
         ProcessesToUpdate::Some(&doubted),
         false,
         ProcessRefreshKind::nothing().with_exe(UpdateKind::OnlyIfNotSet),
      );
   }

   let mut running = Running {
      injector: false,
      overlay: false,
      overlay_path: None,
      overlay_pids: Vec::new(),
      roblox: Vec::new(),
   };

   for entry in named.drain(..) {
      let beside = system.process(entry.pid).and_then(|process| {
         process.exe().map(Path::to_path_buf)
      });

      if same_name(&entry.name, "injector.exe") {
         running.injector = true;
      } else if same_name(&entry.name, overlay_name)
         && !is_roblox_client(&entry.name, || beside_library(beside.as_deref()))
      {
         running.overlay = true;
         if running.overlay_path.is_none() {
            running.overlay_path = beside.clone();
         }
         running.overlay_pids.push(entry.pid.as_u32());
      } else if is_roblox_client(&entry.name, || beside_library(beside.as_deref())) {
         running.roblox.push(entry.pid.as_u32());
      }
   }

   running.roblox.sort_unstable();

   running
}

fn beside_library(exe: Option<&Path>) -> bool {
   exe.and_then(Path::parent)
      .is_some_and(|folder| folder.join("RobloxPlayerBeta.dll").is_file())
}

// Name-only process state for the auto-boot wait: the full snapshot also resolves
// every process's image path, and this runs once a second for up to three minutes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Watching {
   pub client: bool,
   pub injector: bool,
}

pub fn watching() -> Watching {
   note_request();
   // The refresher already knows both answers, so the boot wait reads them instead
   // of walking the process list once a second of its own.
   if let Ok(latest) = LATEST.lock() {
      if let Some(running) = latest.as_ref() {
         return Watching { client: !running.roblox.is_empty(), injector: running.injector };
      }
   }

   let mut system = System::new_with_specifics(RefreshKind::nothing());
   system.refresh_processes_specifics(ProcessesToUpdate::All, true, ProcessRefreshKind::nothing());

   let mut state = Watching { client: false, injector: false };

   for process in system.processes().values() {
      let name = process.name().to_string_lossy();

      if same_name(&name, "RobloxPlayerBeta.exe") {
         state.client = true;
      } else if same_name(&name, "injector.exe") {
         state.injector = true;
      }
   }

   state
}

#[cfg(test)]
mod bench {
   use super::*;
   use std::time::Instant;

   // `cargo test --release bench_snapshot -- --ignored --nocapture`
   #[test]
   #[ignore]
   fn bench_snapshot() {
      const ROUNDS: u32 = 200;

      // One call starts the refresher; the numbers are the steady state.
      let _ = snapshot("eurotrucks2.exe");
      let _ = watching();

      let full = Instant::now();
      for _ in 0..ROUNDS {
         let _ = snapshot("eurotrucks2.exe");
      }
      let per_snapshot = full.elapsed() / ROUNDS;

      let names = Instant::now();
      for _ in 0..ROUNDS {
         let _ = watching();
      }
      let per_names = names.elapsed() / ROUNDS;

      println!("snapshot: {per_snapshot:?} per call");
      println!("names:    {per_names:?} per call");
   }
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn the_standard_client_is_always_roblox() {
      assert!(is_roblox_client("RobloxPlayerBeta.exe", || false));
      assert!(is_roblox_client("robloxplayerbeta.EXE", || false));
   }

   #[test]
   fn a_renamed_client_needs_its_library_beside_it() {
      assert!(is_roblox_client("eurotrucks2.exe", || true));
      assert!(!is_roblox_client("eurotrucks2.exe", || false));
   }

   #[test]
   fn other_names_are_never_roblox() {
      assert!(!is_roblox_client("overlay.exe", || true));
      assert!(!is_roblox_client("RobloxPlayerBeta.exe.bak", || true));
   }

   #[test]
   fn the_refresher_name_is_replaced_not_pinned() {
      assert!(remember_overlay_name("overlay.exe"));
      assert_eq!(current_overlay_name(), "overlay.exe");
      assert!(!remember_overlay_name("overlay.exe"));
      assert!(remember_overlay_name("eurotrucks2.exe"));
      assert_eq!(current_overlay_name(), "eurotrucks2.exe");

      let stale = Running {
         injector: true,
         overlay: true,
         overlay_path: None,
         overlay_pids: vec![999_999],
         roblox: vec![],
      };
      *LATEST.lock().unwrap() = Some(stale.clone());
      let now = fresh("eurotrucks2.exe");
      assert_ne!(now, stale);
      assert!(!now.overlay_pids.contains(&999_999));
      assert_eq!(LATEST.lock().unwrap().as_ref(), Some(&now));
   }
}
