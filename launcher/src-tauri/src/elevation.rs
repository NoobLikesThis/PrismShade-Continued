// The launcher is the root of the process tree.  The controller, the overlay and
// the external host that opens a handle to the client are all started from here
// with Command::new, so each one inherits this token.  Elevating once, before
// Tauri starts, is what stops those children from failing later with
// ERROR_ACCESS_DENIED several layers down.
#![cfg(windows)]

use std::ffi::{OsStr, OsString};
use std::os::windows::ffi::OsStrExt;

use windows_sys::Win32::UI::Shell::{IsUserAnAdmin, ShellExecuteW};
use windows_sys::Win32::UI::WindowsAndMessaging::SW_SHOWNORMAL;

fn wide(text: &OsStr) -> Vec<u16> {
   text.encode_wide().chain(std::iter::once(0)).collect()
}

// ShellExecuteW takes one parameter string, so arguments with spaces have to go
// back to the quoted form the shell expects.
fn quoted(argument: &OsString) -> String {
   let text = argument.to_string_lossy();
   if text.contains(' ') && !text.starts_with('"') {
      format!("\"{text}\"")
   } else {
      text.into_owned()
   }
}

/// Re-launches this executable through the shell's `runas` verb when it is not
/// already elevated, then exits the unelevated instance.  If the prompt is
/// declined or the relaunch fails, this instance keeps running: everything that
/// does not need a handle to another process still works.
/// Whether this process already holds an elevated token. Used by the session
/// start so a declined prompt becomes a sentence, not an access-denied several
/// layers down in the depth host.
pub fn is_elevated() -> bool {
   unsafe { IsUserAnAdmin() != 0 }
}

/// Whether the signed-in user could elevate at all. A standard account that
/// answers the prompt with another admin's credentials ends up running as that
/// account while the game runs as this one - the account mismatch that refused
/// every session. For those users there is no prompt to show: run as they are.
/// Declared here rather than through windows-sys so no crate feature changes.
#[link(name = "advapi32")]
extern "system" {
   fn AllocateAndInitializeSid(
      authority: *const u8, count: u8,
      a: u32, b: u32, c: u32, d: u32, e: u32, f: u32, g: u32, h: u32,
      sid: *mut *mut core::ffi::c_void,
   ) -> i32;
   fn FreeSid(sid: *mut core::ffi::c_void) -> *mut core::ffi::c_void;
   fn CheckTokenMembership(token: *mut core::ffi::c_void, sid: *mut core::ffi::c_void, member: *mut i32) -> i32;
}

fn can_elevate() -> bool {
   let authority = [0u8, 0, 0, 0, 0, 5];   // SECURITY_NT_AUTHORITY
   let mut sid: *mut core::ffi::c_void = std::ptr::null_mut();
   let created = unsafe {
      AllocateAndInitializeSid(authority.as_ptr(), 2, 32, 544, 0, 0, 0, 0, 0, 0, &mut sid)
   };
   if created == 0 || sid.is_null() {
      return true;   // unknown: keep the old behaviour
   }
   let mut member = 0;
   let result = unsafe { CheckTokenMembership(std::ptr::null_mut(), sid, &mut member) };
   unsafe { FreeSid(sid) };
   result != 0 && member != 0
}

pub fn relaunch_elevated_if_needed() {
   if unsafe { IsUserAnAdmin() } != 0 {
      return;
   }
   if !can_elevate() {
      return;
   }

   let executable = match std::env::current_exe() {
      Ok(path) => path,
      Err(_) => return,
   };

   let joined = std::env::args_os()
      .skip(1)
      .map(|argument| quoted(&argument))
      .collect::<Vec<_>>()
      .join(" ");
   let parameters = wide(OsStr::new(&joined));
   let verb = wide(OsStr::new("runas"));
   let file = wide(executable.as_os_str());

   let result = unsafe {
      ShellExecuteW(
         std::ptr::null_mut(),
         verb.as_ptr(),
         file.as_ptr(),
         parameters.as_ptr(),
         std::ptr::null(),
         SW_SHOWNORMAL,
      )
   };

   // The shell reports success as a value greater than 32; anything less is a
   // declined prompt or a launch failure.
   if result as isize > 32 {
      std::process::exit(0);
   }
}
