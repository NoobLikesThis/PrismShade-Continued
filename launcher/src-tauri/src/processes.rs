use std::path::Path;

use serde::Serialize;
use sysinfo::{ProcessRefreshKind, ProcessesToUpdate, RefreshKind, System, UpdateKind};

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct Running {
   pub injector: bool,
   pub overlay: bool,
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

/// A snapshot is shared for this long. The window asks for one on its own timer and
/// again whenever a page mounts, and enumerating every process costs about twelve
/// milliseconds on a machine with four hundred of them - so two callers a second
/// apart were paying twice for the same answer.
const SHARED_FOR: std::time::Duration = std::time::Duration::from_millis(750);

pub fn snapshot(overlay_name: &str) -> Running {
   static SHARED: std::sync::Mutex<Option<(std::time::Instant, Running)>> = std::sync::Mutex::new(None);

   if let Ok(guard) = SHARED.lock() {
      if let Some((taken, running)) = guard.as_ref() {
         if taken.elapsed() < SHARED_FOR {
            return running.clone();
         }
      }
   }

   let fresh = snapshot_fresh(overlay_name);

   if let Ok(mut guard) = SHARED.lock() {
      *guard = Some((std::time::Instant::now(), fresh.clone()));
   }

   fresh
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

   let mut running = Running { injector: false, overlay: false, roblox: Vec::new() };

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
      const ROUNDS: u32 = 20;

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
}
