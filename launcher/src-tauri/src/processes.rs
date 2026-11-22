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

pub fn snapshot(overlay_name: &str) -> Running {
   let mut system = System::new_with_specifics(RefreshKind::nothing());

   // Name and executable path only.  `everything()` also gathers the command
   // line, environment, working directory and disk usage for every process on
   // the machine, which took seconds on a busy one and froze the window while
   // Start waited for it.
   system.refresh_processes_specifics(
      ProcessesToUpdate::All,
      true,
      ProcessRefreshKind::nothing().with_exe(UpdateKind::OnlyIfNotSet),
   );

   let mut running = Running { injector: false, overlay: false, roblox: Vec::new() };

   for process in system.processes().values() {
      let name = process.name().to_string_lossy().to_string();

      if same_name(&name, "injector.exe") {
         running.injector = true;
      } else if same_name(&name, overlay_name) && !is_roblox_client(&name, || beside_library(process.exe())) {
         running.overlay = true;
      } else if is_roblox_client(&name, || beside_library(process.exe())) {
         running.roblox.push(process.pid().as_u32());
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
