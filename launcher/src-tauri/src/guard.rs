// The launcher's half of the spoofed build.
//
// Compiled only with `--features spoof`, so a normal build carries none of it. The
// checks run once at startup and then on a thread that wakes at an uneven interval,
// because the thing this defends against is a person attaching after the window is
// already open.

use std::thread;
use std::time::Duration;

use sysinfo::{Pid, ProcessRefreshKind, ProcessesToUpdate, RefreshKind, System};

const NT_QUERY_INFORMATION_PROCESS: u32 = 7; // ProcessDebugPort
const NT_DEBUG_OBJECT: u32 = 30; // ProcessDebugObjectHandle

#[link(name = "ntdll")]
extern "system" {
   fn NtQueryInformationProcess(process: isize, class: u32, info: *mut u8, length: u32, returned: *mut u32) -> i32;
}

#[link(name = "kernel32")]
extern "system" {
   fn GetCurrentProcess() -> *mut core::ffi::c_void;
   fn IsDebuggerPresent() -> i32;
   fn CheckRemoteDebuggerPresent(process: isize, present: *mut i32) -> i32;
}

// Tools that hold a process open to look at it. A launcher started from one of
// these is started by someone reading it, not by someone playing.
const WATCHERS: [&str; 16] = [
   "x64dbg",
   "x32dbg",
   "windbg",
   "cdb",
   "ida",
   "ida64",
   "ida32",
   "ghidra",
   "processhacker",
   "process hacker",
   "systeminformer",
   "dnspy",
   "cheatengine",
   "frida",
   "ollydbg",
   "immunitydebugger",
];

fn debugger_attached() -> bool {
   unsafe {
      if IsDebuggerPresent() != 0 {
         return true;
      }

      // These take a process handle, not a pid. An integer that is not a handle
      // makes every call fail, and a failed call reads exactly like "clean".
      let process = GetCurrentProcess() as isize;

      let mut remote = 0i32;
      if CheckRemoteDebuggerPresent(process, &mut remote) != 0 && remote != 0 {
         return true;
      }

      let mut port: usize = 0;
      let mut returned = 0u32;
      let status = NtQueryInformationProcess(
         process,
         NT_QUERY_INFORMATION_PROCESS,
         (&mut port as *mut usize).cast(),
         std::mem::size_of::<usize>() as u32,
         &mut returned,
      );
      // A failed query leaves the output buffer untouched; only NTSTATUS
      // success makes the value evidence.
      if status == 0 && port != 0 {
         return true;
      }

      let mut object: isize = 0;
      let status = NtQueryInformationProcess(
         process,
         NT_DEBUG_OBJECT,
         (&mut object as *mut isize).cast(),
         std::mem::size_of::<isize>() as u32,
         &mut returned,
      );
      status == 0 && object != 0
   }
}

// Which process started this one. sysinfo reads the parent's name for us, so the
// check costs one snapshot rather than a walk through the toolhelp API.
fn started_by_a_watcher() -> bool {
   let mut system = System::new_with_specifics(RefreshKind::nothing());
   // Names and parents come from the process snapshot itself; asking for memory,
   // CPU, disk and image paths opens every process on the machine at startup.
   system.refresh_processes_specifics(ProcessesToUpdate::All, true, ProcessRefreshKind::nothing());

   let Some(me) = system.process(Pid::from_u32(std::process::id())) else {
      return false;
   };
   let Some(parent) = me.parent().and_then(|pid| system.process(pid)) else {
      return false;
   };

   let name = parent.name().to_string_lossy().to_ascii_lowercase();
   let stem = name.trim_end_matches(".exe");
   WATCHERS.iter().any(|watcher| stem == *watcher)
}

fn refuse() -> ! {
   // Nothing is said and nothing is logged: a message names the thing being tested
   // for, and the log is the first file anyone reads.
   std::process::exit(0);
}

// The parent's name is read once: a system-wide process list is not something to
// walk every couple of seconds, and a process cannot change its parent.
static STARTED_BY_WATCHER: std::sync::OnceLock<bool> = std::sync::OnceLock::new();

// Called once, as early as the arguments allow.
pub fn start() {
   if *STARTED_BY_WATCHER.get_or_init(started_by_a_watcher) || debugger_attached() {
      refuse();
   }

   thread::spawn(|| loop {
      // Uneven on purpose: a patch that waits a fixed interval for the watcher to
      // come round is waiting on a clock that is not there.
      let pause = 1400 + (std::time::SystemTime::now()
         .duration_since(std::time::UNIX_EPOCH)
         .map(|since| since.subsec_millis())
         .unwrap_or(0)
         % 900);
      thread::sleep(Duration::from_millis(u64::from(pause)));

      if debugger_attached() {
         refuse();
      }
   });
}
