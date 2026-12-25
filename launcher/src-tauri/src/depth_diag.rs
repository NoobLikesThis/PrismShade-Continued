// Structured diagnosis for "no depth" reports.  Reads the supervisor, depth
// host, overlay log and bridge record defensively; every branch names the
// concrete cause, gives user steps when they exist, and keeps the raw evidence
// for a developer report when they do not.

use std::fs;
use std::path::{Path, PathBuf};
use std::time::SystemTime;

use serde::Serialize;

#[derive(Serialize, Clone, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct DepthDiagnosis {
   pub state: String,
   pub code: String,
   pub title: String,
   pub what: String,
   pub self_fix: Option<String>,
   pub report: Option<String>,
   pub evidence: Vec<String>,
}

pub struct Inputs<'a> {
   pub kit_dir: Option<&'a Path>,
   pub log_dirs: &'a [PathBuf],
   pub temp_dir: &'a Path,
   pub elevated: bool,
   pub roblox_running: bool,
   pub roblox_pid: Option<u32>,
   pub injector_running: bool,
   pub overlay_running: bool,
   pub bridge_live: bool,
   pub offsets_outdated: bool,
   pub offsets_installed: bool,
}

const MAX_EVIDENCE_LINES: usize = 8;
const MAX_EVIDENCE_CHARS: usize = 240;

const ADMIN_FIX: &str = "Fully close PrismShade (end any leftover injector.exe or overlay.exe in Task Manager). Right-click PrismShade and choose Run as administrator, accept the UAC prompt, and make sure Roblox is running under the same Windows account. Then start the session again.";
const AV_FIX: &str = "Add the PrismShade kit folder and your Roblox folder to Windows Security/antivirus exclusions (including Controlled folder access and Exploit protection), run PrismShade as administrator under the same Windows account as Roblox, then fully close and restart Roblox and PrismShade.";

fn make_diag(
   state: &str,
   code: &str,
   title: impl Into<String>,
   what: impl Into<String>,
   self_fix: Option<String>,
   report: Option<String>,
   evidence: Vec<String>,
) -> DepthDiagnosis {
   DepthDiagnosis {
      state: state.to_string(),
      code: code.to_string(),
      title: title.into(),
      what: what.into(),
      self_fix,
      report,
      evidence,
   }
}

struct Evidence {
   lines: Vec<String>,
}

impl Evidence {
   fn new() -> Self {
      Self { lines: Vec::new() }
   }

   fn add(&mut self, text: impl AsRef<str>) {
      if self.lines.len() >= MAX_EVIDENCE_LINES {
         return;
      }
      let flattened: String = text
         .as_ref()
         .trim()
         .chars()
         .map(|c| if c == '\r' || c == '\n' { ' ' } else { c })
         .collect();
      if flattened.is_empty() {
         return;
      }
      let capped: String = flattened.chars().take(MAX_EVIDENCE_CHARS).collect();
      if self.lines.iter().any(|existing| existing == &capped) {
         return;
      }
      self.lines.push(capped);
   }

   fn add_opt(&mut self, line: &Option<String>) {
      if let Some(line) = line {
         self.add(line);
      }
   }

   fn finish(self) -> Vec<String> {
      self.lines
   }
}

pub fn diagnose(input: &Inputs<'_>) -> DepthDiagnosis {
   let logs = Logs::load(input);
   let bridge_path = input
      .roblox_pid
      .map(|pid| input.temp_dir.join(format!("prismshade-bridge-{pid}.txt")));

   if let Some(diagnosis) = check_kit(input) {
      return diagnosis;
   }

   if !input.offsets_installed {
      let evidence = Evidence::new().finish();
      return make_diag(
         "error",
         "offsets_client_unsupported",
         "Roblox client not found or not supported",
         "PrismShade couldn't find a supported 64-bit Roblox client for this Windows account. Roblox may not be installed, or the detected client is 32-bit/unsupported, so there is no supported client for the depth host to arm.",
         None,
         Some(
            "Roblox install detection returned no supported 64-bit client (offsets.installed=false).\n\
             Supported client: standard 64-bit RobloxPlayerBeta. If Roblox is not installed, install the official 64-bit client from roblox.com/download and sign in once; if it is already installed, this client architecture/build is unsupported and needs a developer update.\n\
             Send this report if the client is already the standard 64-bit RobloxPlayerBeta."
               .to_string(),
         ),
         evidence,
      );
   }

   if input.offsets_outdated {
      return make_diag(
         "warning",
         "offsets_outdated",
         "Offsets are out of date for this Roblox build",
         "PrismShade's cached offsets don't match the Roblox client installed on this PC, so the depth route can't be patched reliably for the current client build.",
         Some(
            "Fully close Roblox, press Update offsets in PrismShade and wait for it to finish (it may reopen Roblox), then start the session again."
               .to_string(),
         ),
         Some(
            "Cached offsets are missing, older than the route format, or for a different Roblox build (offsets.outdated=true, offsets.installed=true).\n\
             If Update offsets still fails, send this report with the launcher's Diagnostics logs."
               .to_string(),
         ),
         vec![
            "offsets.installed=true".to_string(),
            "offsets.outdated=true".to_string(),
         ],
      );
   }

   if !input.roblox_running {
      let mut evidence = Evidence::new();
      evidence.add("Roblox process: not running");
      if input.injector_running {
         evidence.add("injector.exe: running without Roblox");
      }
      if input.overlay_running {
         evidence.add("overlay: running without Roblox");
      }
      return make_diag(
         "idle",
         "roblox_not_running",
         "Roblox isn't running",
         "There is no Roblox client process to arm right now. PrismShade only provides depth while Roblox is open and rendering a 3D scene.",
         Some(
            "Open Roblox, join a 3D experience, then press Start in PrismShade (or let Start launch Roblox for you). Keep the Roblox window open, visible and not minimized."
               .to_string(),
         ),
         None,
         evidence.finish(),
      );
   }

   if !input.elevated {
      return not_elevated(&logs);
   }

   if !input.injector_running {
      let pid_text = input
         .roblox_pid
         .map(|pid| format!("PID {pid}"))
         .unwrap_or_else(|| "an unknown PID".to_string());
      let mut evidence = Evidence::new();
      evidence.add(format!("Roblox: running ({pid_text})"));
      evidence.add("injector.exe: not running");
      if input.overlay_running {
         evidence.add("overlay: running");
      }
      return make_diag(
         "info",
         "session_not_started",
         "PrismShade session isn't started",
         format!(
            "Roblox is running ({pid_text}), but PrismShade's controller (injector.exe) isn't running, so depth hasn't been armed."
         ),
         Some(
            "Press Start in PrismShade and wait a few seconds for it to arm depth and open the overlay."
               .to_string(),
         ),
         None,
         evidence.finish(),
      );
   }

   let sup = Supervisor::parse(&logs.supervisor_text);
   if logs.supervisor_path.is_none() || !sup.started {
      return supervisor_not_started(input, &logs);
   }

   let pid = input.roblox_pid;

   if let (Some(armed), Some(current)) = (sup.armed_pid, pid) {
      if armed != current {
         return wrong_client(input, &logs, &sup, armed, current, true);
      }
   }

   if let Some(failure) = &sup.failure {
      let relevant = match (failure.pid, pid) {
         (_, None) => true,
         (None, _) => true,
         (Some(failed_pid), Some(current)) => failed_pid == current,
      };
      if relevant {
         return arm_failure(input, &logs, failure, bridge_path.as_deref());
      }
   }

   let Some(current_pid) = pid else {
      return unknown_fallback(input, &logs, &sup, &[], bridge_path.as_deref());
   };

   if sup.armed_pid == Some(current_pid) {
      if !input.bridge_live {
         return bridge_missing(
            &logs,
            &sup,
            current_pid,
            bridge_path.as_deref().unwrap_or_else(|| Path::new("prismshade-bridge.txt")),
         );
      }
      if !input.overlay_running {
         return overlay_not_running(input, &logs, &sup, current_pid, bridge_path.as_deref());
      }
      return diagnose_overlay(input, &logs, &sup, current_pid, bridge_path.as_deref());
   }

   if sup.armed_pid.is_some() {
      // Armed for a pid we couldn't compare above (roblox_pid was present and
      // mismatched) is returned earlier; keep the fallback explicit.
      return unknown_fallback(input, &logs, &sup, &[], bridge_path.as_deref());
   }

   match sup.last_client {
      Some(client) if client != current_pid => {
         wrong_client(input, &logs, &sup, client, current_pid, false)
      }
      Some(_) => arming(&logs, &sup, current_pid),
      None => {
         if sup.no_client_line.is_some() {
            client_not_recognized(input, &logs, &sup, current_pid)
         } else {
            arming_pending(&logs, &sup, current_pid)
         }
      }
   }
}

fn check_kit(input: &Inputs<'_>) -> Option<DepthDiagnosis> {
   let Some(kit) = input.kit_dir else {
      let mut evidence = Evidence::new();
      evidence.add("kit folder: not resolved");
      return Some(make_diag(
         "error",
         "kit_missing",
         "PrismShade kit folder not found",
         "PrismShade doesn't know where its kit folder is, so it has no depth host (prismshade-injector.exe) or graphics stub (graphics_cache.dll) to run.",
         Some(
            "Close PrismShade and reopen the downloaded PrismShade EXE so it extracts its kit, or use Choose kit folder and pick the folder you extracted the kit into. Add that folder to your antivirus exclusions."
               .to_string(),
         ),
         Some(
            "No kit folder was resolved (kit_dir=None). Reopening the downloaded EXE re-extracts the kit; manually selected folders must contain injector.exe, prismshade-injector.exe and graphics_cache.dll.\n\
             If the folder is already set, send this report."
               .to_string(),
         ),
         evidence.finish(),
      ));
   };

   let mut missing = Vec::new();
   if !kit.join("prismshade-injector.exe").is_file() {
      missing.push("prismshade-injector.exe");
   }
   if !kit.join("graphics_cache.dll").is_file() {
      missing.push("graphics_cache.dll");
   }
   if missing.is_empty() {
      return None;
   }

   let mut evidence = Evidence::new();
   for name in &missing {
      evidence.add(format!("missing: {}", kit.join(name).display()));
   }
   let list = missing.join(", ");
   Some(make_diag(
      "error",
      "kit_incomplete",
      "PrismShade kit files are missing",
      format!(
         "The kit folder `{}` is missing: {list}. PrismShade can't arm depth without these files.",
         kit.display()
      ),
      Some(
         "Close PrismShade and reopen the downloaded PrismShade EXE so it repairs/re-extracts the kit. If you extracted the kit manually, re-extract the whole archive. Add the kit folder to your antivirus exclusions so files aren't quarantined, then start again."
            .to_string(),
      ),
      Some(format!(
         "Kit folder: {}\nMissing: {}\nPrismShade needs prismshade-injector.exe and graphics_cache.dll to arm depth.\nIf the files keep disappearing, check antivirus quarantine and send this report.",
         kit.display(),
         list
      )),
      evidence.finish(),
   ))
}

fn not_elevated(logs: &Logs) -> DepthDiagnosis {
   let clues = elevation_clues(logs);
   let mut evidence = Evidence::new();
   evidence.add("PrismShade elevated: false");
   for clue in clues.iter().take(4) {
      evidence.add(clue);
   }
   let what = if let Some(clue) = clues.first() {
      format!(
         "PrismShade was launched without administrator rights, and the depth log shows the failure: `{clue}`. Without an elevated token the depth host can't open Roblox and arm scene depth."
      )
   } else {
      "PrismShade was launched without administrator rights. The depth host needs an elevated token to open Roblox and arm scene depth.".to_string()
   };
   let mut report = String::from(
      "Depth requires PrismShade to run as administrator under the same Windows account as Roblox.\n\
       State: elevated=false",
   );
   if let Some(pid) = logs.pid {
      report.push_str(&format!(", roblox_pid={pid}"));
   }
   report.push('\n');
   report.push_str(&format!(
      "Supervisor log: {}\nDepth host log: {}\n",
      display_optional(&logs.supervisor_path),
      display_optional(&logs.host_path)
   ));
   if !clues.is_empty() {
      report.push_str("Matched log lines:\n");
      for clue in &clues {
         report.push_str(&format!("  {clue}\n"));
      }
   }
   report.push_str("If depth still fails after starting PrismShade as administrator, send this report.");
   make_diag(
      "error",
      "not_elevated",
      "PrismShade is not running as administrator",
      what,
      Some(ADMIN_FIX.to_string()),
      Some(report),
      evidence.finish(),
   )
}

fn elevation_clues(logs: &Logs) -> Vec<String> {
   let needles = [
      "os error 740",
      "needs administrator",
      "requires elevation",
      "access is denied",
      "os error 5",
      "elevation",
   ];
   let mut clues = Vec::new();
   for text in [
      logs.supervisor_text.as_str(),
      logs.host_text.as_str(),
      logs.overlay_text.as_str(),
      logs.depth_record_text.as_str(),
   ] {
      for line in matching_lines(text, &needles, 4) {
         if !clues.contains(&line) {
            clues.push(line);
         }
      }
   }
   clues.truncate(8);
   clues
}

fn supervisor_not_started(input: &Inputs<'_>, logs: &Logs) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   match &logs.supervisor_path {
      Some(path) => {
         evidence.add(format!("supervisor log: {}", path.display()));
         evidence.add("supervisor: started line missing");
      }
      None => {
         evidence.add("supervisor log: not found");
      }
   }
   let dirs = input
      .log_dirs
      .iter()
      .map(|dir| dir.display().to_string())
      .collect::<Vec<_>>()
      .join("; ");
   evidence.add(format!("searched log folders: {dirs}"));
   if let Some(pid) = input.roblox_pid {
      evidence.add(format!("Roblox PID: {pid}"));
   }
   let what = match &logs.supervisor_path {
      Some(path) => format!(
         "PrismShade's controller is running, but the depth supervisor hasn't written `supervisor: started` to `{}`. Nothing is mapping the depth stub into Roblox.",
         path.display()
      ),
      None => "PrismShade's controller is running, but no depth-supervisor.log exists in the kit or PrismShade log folders. The supervisor either never started or couldn't write its log, so nothing is mapping the depth stub into Roblox.".to_string(),
   };
   let mut report = String::from("Supervisor did not record `supervisor: started`.\n");
   report.push_str(&format!(
      "Supervisor log: {}\nSearched folders: {dirs}\n",
      display_optional(&logs.supervisor_path)
   ));
   report.push_str(&format!(
      "Controller running: injector_running={}, Roblox running: {} pid={}\n",
      input.injector_running,
      input.roblox_running,
      input
         .roblox_pid
         .map(|pid| pid.to_string())
         .unwrap_or_else(|| "none".to_string())
   ));
   report.push_str("The supervisor thread didn't start or the logs folder isn't writable. If restarting as administrator and allowing write access to the logs folder doesn't fix it, send this report.");
   make_diag(
      "error",
      "supervisor_not_started",
      "Depth supervisor never started",
      what,
      Some(
         "Fully close PrismShade (end any leftover injector.exe or overlay.exe in Task Manager), right-click PrismShade and choose Run as administrator, then press Start again. If the kit is in a read-only folder such as Program Files, move the kit to a writable folder or allow PrismShade to write to its logs folder."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn wrong_client(
   _input: &Inputs<'_>,
   logs: &Logs,
   sup: &Supervisor,
   other_pid: u32,
   current_pid: u32,
   armed: bool,
) -> DepthDiagnosis {
   let what = if armed {
      format!(
         "The depth supervisor armed Roblox PID {other_pid}, but the Roblox client PrismShade sees now is PID {current_pid}. This usually means an extra Roblox client is still running or a previous client is exiting, so depth was mapped into the wrong process."
      )
   } else {
      format!(
         "The depth supervisor is watching Roblox PID {other_pid}, while the launcher sees Roblox PID {current_pid}. Multiple Roblox clients or an old exiting process can make the supervisor target the wrong one."
      )
   };
   let mut evidence = Evidence::new();
   evidence.add_opt(&sup.armed_line);
   evidence.add_opt(&sup.last_client_line);
   evidence.add_opt(&sup.arming_line);
   evidence.add(format!("launcher sees Roblox PID {current_pid}"));
   let mut report = format!(
      "Supervisor and launcher disagree on the Roblox process (supervisor PID {other_pid}, launcher PID {current_pid}, armed={armed}).\n"
   );
   report.push_str(&format!(
      "Supervisor log: {}\nDepth host log: {}\n",
      display_optional(&logs.supervisor_path),
      display_optional(&logs.host_path)
   ));
   if let Some(line) = &sup.armed_line {
      report.push_str(&format!("Supervisor: {line}\n"));
   }
   if let Some(line) = &sup.last_client_line {
      report.push_str(&format!("Supervisor: {line}\n"));
   }
   report.push_str("If only one Roblox client was open, send this report — a stale process ID or multiple client mismatch needs a developer look.");
   make_diag(
      "error",
      "wrong_client",
      "PrismShade is attached to a different Roblox process",
      what,
      Some(
         "Close every Roblox window, then open Task Manager and end any extra RobloxPlayerBeta processes. Fully close PrismShade and start again with only one Roblox client running."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn arming(logs: &Logs, sup: &Supervisor, pid: u32) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add_opt(&sup.last_client_line);
   evidence.add_opt(&sup.arming_line);
   evidence.add(format!("Roblox PID: {pid}"));
   if let Some(path) = &logs.supervisor_path {
      evidence.add(format!("supervisor log: {}", path.display()));
   }
   let what = match &sup.arming_line {
      Some(line) => format!(
         "The depth supervisor sees Roblox PID {pid} and is still arming it (`{line}`): mapping the depth stub and patching the context slot. This normally takes a few seconds."
      ),
      None => format!(
         "The depth supervisor sees Roblox PID {pid} but hasn't logged an arm result yet. It is about to map the depth stub and patch the context slot, which normally takes a few seconds."
      ),
   };
   let mut report = format!("Supervisor has seen Roblox PID {pid} but hasn't reported armed/failure yet.\n");
   if let Some(line) = &sup.arming_line {
      report.push_str(&format!("Supervisor: {line}\n"));
   }
   report.push_str(&format!(
      "Supervisor log: {}\nDepth host log: {}\n",
      display_optional(&logs.supervisor_path),
      display_optional(&logs.host_path)
   ));
   report.push_str("If arming stays pending for more than 30 seconds, send this report.");
   make_diag(
      "info",
      "arming",
      "PrismShade is still arming depth",
      what,
      Some(
         "Wait a few seconds and run the diagnosis again. If it stays like this for more than 30 seconds, fully close Roblox and PrismShade, run PrismShade as administrator, then start again."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn arming_pending(logs: &Logs, sup: &Supervisor, pid: u32) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add_opt(&sup.started_line);
   evidence.add(format!("supervisor hasn't logged client pid {pid} yet"));
   if let Some(path) = &logs.supervisor_path {
      evidence.add(format!("supervisor log: {}", path.display()));
   }
   let what = format!(
      "The depth supervisor has started and is waiting to see Roblox PID {pid}. It polls for the client every couple of seconds, so this can be a short startup delay."
   );
   let report = format!(
      "Supervisor started but hasn't logged a client pid yet while Roblox PID {pid} is running.\n\
       Supervisor log: {}\nIf it stays here for more than 30 seconds, send this report.",
      display_optional(&logs.supervisor_path)
   );
   make_diag(
      "info",
      "arming",
      "Depth supervisor is still starting",
      what,
      Some(
         "Wait a few seconds and run the diagnosis again. If it stays like this, close Roblox and PrismShade, run PrismShade as administrator, then start again."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn client_not_recognized(
   _input: &Inputs<'_>,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add_opt(&sup.no_client_line);
   evidence.add(format!("launcher sees Roblox PID {pid}"));
   if let Some(path) = &logs.supervisor_path {
      evidence.add(format!("supervisor log: {}", path.display()));
   }
   let what = format!(
      "Roblox is running (PrismShade's scan sees PID {pid}), but the depth supervisor's log says no client. The supervisor only recognizes the standard 64-bit RobloxPlayerBeta.exe process (a bootstrapper rename counts only when RobloxPlayerBeta.dll sits beside it). A renamed, Microsoft Store, or third-party client won't be armed."
   );
   let mut report = format!(
      "Supervisor reports no client while the launcher process scan sees Roblox PID {pid}.\n\
       Supported client: standard 64-bit RobloxPlayerBeta.exe.\n"
   );
   if let Some(line) = &sup.no_client_line {
      report.push_str(&format!("Supervisor: {line}\n"));
   }
   report.push_str(&format!(
      "Supervisor log: {}\nIf the running client really is the standard 64-bit RobloxPlayerBeta, send this report.",
      display_optional(&logs.supervisor_path)
   ));
   make_diag(
      "error",
      "client_not_recognized",
      "Depth supervisor doesn't see your Roblox client",
      what,
      Some(
         "Use the standard 64-bit Roblox Player (RobloxPlayerBeta) from roblox.com, not a renamed, Microsoft Store, or third-party client. Close all Roblox processes and third-party bootstrappers, start Roblox, then run PrismShade as administrator and press Start."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn bridge_missing(
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: &Path,
) -> DepthDiagnosis {
   let fact = bridge_fact(bridge_path);
   let mut evidence = Evidence::new();
   evidence.add_opt(&sup.armed_line);
   evidence.add(format!("bridge file: {} ({fact})", bridge_path.display()));
   if let Some(path) = &logs.host_path {
      evidence.add(format!("depth host log: {}", path.display()));
   }
   let what = format!(
      "The depth supervisor reports Roblox PID {pid} as armed, but the bridge handoff file `{}` {fact}. The mapped stub writes this file so the client can publish depth; without a fresh file no depth can flow.",
      bridge_path.display()
   );
   let report = format!(
      "Supervisor reported armed PID {pid} but bridge_is_live=false.\n\
       Bridge file: {} ({fact})\n\
       Supervisor: {}\n\
       Supervisor log: {}\nDepth host log: {}\n\
       If it recurs after restarting with Temp and kit exclusions, send this report.",
      bridge_path.display(),
      sup.armed_line.as_deref().unwrap_or("(no armed line)"),
      display_optional(&logs.supervisor_path),
      display_optional(&logs.host_path)
   );
   make_diag(
      "error",
      "bridge_missing",
      "Depth bridge file is missing or stale",
      what,
      Some(
         "Fully close Roblox and PrismShade. Add the PrismShade kit folder and your Temp folder to your antivirus exclusions, delete the old prismshade-bridge file from Temp if present, run PrismShade as administrator, then start Roblox and PrismShade again."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn overlay_not_running(
   _input: &Inputs<'_>,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add("injector.exe: running");
   evidence.add("overlay: not running");
   evidence.add_opt(&sup.armed_line);
   evidence.add(format!("bridge_live=true ({})", display_path(bridge_path)));
   let what = format!(
      "The controller (injector.exe) is running and Roblox PID {pid} is armed, but the overlay process isn't running. Nothing is drawing depth effects on screen."
   );
   let report = format!(
      "Controller running and depth armed for PID {pid}, but no overlay process was found.\n\
       Supervisor: {}\nBridge file: {}\nOverlay log: {}\n\
       If the overlay exits on launch, send the newest overlay-*.log and the Diagnostics logs.",
      sup.armed_line.as_deref().unwrap_or("(no armed line)"),
      display_path(bridge_path),
      display_optional(&logs.overlay_path)
   );
   make_diag(
      "warning",
      "overlay_not_running",
      "Overlay isn't running",
      what,
      Some(
         "In PrismShade press Start again or Open overlay and wait a few seconds for the overlay to appear. If it closes immediately, run PrismShade as administrator and add the kit folder to your antivirus exclusions."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn diagnose_overlay(
   input: &Inputs<'_>,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let overlay_log_usable = logs
      .overlay_path
      .as_ref()
      .is_some_and(|_| !logs.overlay_text.trim().is_empty());
   if !overlay_log_usable {
      return overlay_log_missing(input, logs, sup, pid, bridge_path);
   }

   let ev = OverlayEvents::parse(&logs.overlay_text);
   let status_good = ev.depth_status.as_ref().is_some_and(|s| {
      s.reason == "Scene depth available" && (s.uploaded || s.validated || s.shared)
   });
   let depthstatus_good = ev
      .depthstatus
      .as_ref()
      .is_some_and(|d| d.value == Some(4) && (d.validated || d.shared));
   let current_source_shared = match (&ev.source_shared, &ev.source_rejected) {
      (Some((shared, _)), Some((rejected, _))) => shared > rejected,
      (Some(_), None) => true,
      _ => false,
   };
   let current_source_rejected = match (&ev.source_rejected, &ev.source_shared) {
      (Some((rejected, _)), Some((shared, _))) => rejected >= shared,
      (Some(_), None) => true,
      _ => false,
   };

   let mut negative_idx: Option<usize> = None;
   let mut mark_negative = |idx: usize| {
      negative_idx = Some(negative_idx.map_or(idx, |current| current.max(idx)));
   };
   if current_source_rejected {
      if let Some((idx, _)) = &ev.source_rejected {
         mark_negative(*idx);
      }
   }
   if let Some((idx, _)) = &ev.depth_none {
      mark_negative(*idx);
   }
   if let Some(status) = &ev.depth_status {
      if !status_good {
         mark_negative(status.idx);
      }
   }
   if let Some(summary) = &ev.depthstatus {
      if !depthstatus_good {
         mark_negative(summary.idx);
      }
   }

   let working_idx: Option<usize> = if current_source_shared {
      ev.source_shared.as_ref().map(|(idx, _)| *idx)
   } else {
      let mut best: Option<usize> = None;
      if status_good {
         if let Some(status) = &ev.depth_status {
            best = Some(best.map_or(status.idx, |current| current.max(status.idx)));
         }
      }
      if depthstatus_good {
         if let Some(summary) = &ev.depthstatus {
            best = Some(best.map_or(summary.idx, |current| current.max(summary.idx)));
         }
      }
      best.filter(|idx| negative_idx.map_or(true, |negative| *idx > negative))
   };

   if let Some((_, line)) = &ev.init_error {
      return overlay_init_failed(line, logs, sup, bridge_path);
   }

   if let Some((idx, line)) = &ev.bridge_fallback {
      let fallback_current = ev
         .bridge_active
         .as_ref()
         .is_none_or(|(active, _)| idx > active);
      if fallback_current && working_idx.is_none_or(|working| *idx >= working) {
         return bridge_fallback(line, logs, sup, bridge_path);
      }
   }

   if let Some((idx, line)) = &ev.draw_error {
      if working_idx.is_none_or(|working| *idx >= working) {
         return overlay_present_failed(line, logs, sup, bridge_path);
      }
   }

   if let Some((idx, line)) = &ev.underui_mismatch {
      let resolved = ev.underui_serviced.is_some_and(|serviced| serviced > *idx);
      if !resolved {
         return underui_size_mismatch(line, logs, sup, bridge_path);
      }
   }

   if working_idx.is_some() {
      return working_diagnosis(&ev);
   }

   if current_source_rejected {
      if let Some((_, line)) = &ev.source_rejected {
         return depth_source_rejected(line, logs, sup, pid, bridge_path);
      }
   }

   if ev.depthstatus.as_ref().is_some_and(|d| d.value == Some(3)) {
      return depth_preview(&ev);
   }

   if let Some(status) = &ev.depth_status {
      match status.reason.as_str() {
         "No depth candidate in observed draws" => return no_depth_candidate(status, &ev, logs, sup, pid, bridge_path),
         "MSAA depth requires a validated resolve" => return msaa_required(status, logs, sup, pid, bridge_path),
         "Depth format or dimensions unsupported" => return depth_format_unsupported(status, logs, sup, pid, bridge_path),
         "Depth readback failed" => return depth_readback_failed(status, logs, sup, pid, bridge_path),
         "Capture stopped" => return depth_capture_stopped(status, logs, sup, pid, bridge_path),
         "GPU readback pending" => return depth_readback_pending(status, logs, sup, pid, bridge_path),
         "Candidate depth (scene ownership unverified)" => {
            return external_depth_candidate(status.line.as_str(), logs, sup, pid, bridge_path)
         }
         "Depth bytes read back on the client" => {
            return depth_readback_unvalidated(status, logs, sup, pid, bridge_path)
         }
         _ => {}
      }
   }

   if ev.depthstatus.as_ref().is_some_and(|d| d.value == Some(2)) {
      if let Some(summary) = &ev.depthstatus {
         return external_depth_candidate(summary.line.as_str(), logs, sup, pid, bridge_path);
      }
   }

   let explicit_none = ev.depth_none.is_some()
      || ev.depthstatus.as_ref().is_some_and(|d| d.value == Some(1));
   if explicit_none {
      return no_shared_depth(&ev, logs, sup, pid, bridge_path);
   }

   if !ev.any_depth_line {
      return no_shared_depth(&ev, logs, sup, pid, bridge_path);
   }

   let mut extra = Vec::new();
   if let Some(summary) = &ev.depthstatus {
      extra.push(summary.line.clone());
   }
   if let Some(status) = &ev.depth_status {
      extra.push(status.line.clone());
   }
   if let Some((_, line)) = &ev.source_shared {
      extra.push(line.clone());
   }
   if let Some((_, line)) = &ev.source_rejected {
      extra.push(line.clone());
   }
   if let Some((_, line)) = &ev.depth_none {
      extra.push(line.clone());
   }
   unknown_fallback(input, logs, sup, &extra, bridge_path)
}

fn overlay_log_missing(
   input: &Inputs<'_>,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add("overlay process: running");
   let searched = input
      .log_dirs
      .iter()
      .map(|dir| dir.display().to_string())
      .collect::<Vec<_>>()
      .join("; ");
   match &logs.overlay_path {
      Some(path) => evidence.add(format!("overlay log: {} is empty", path.display())),
      None => evidence.add(format!("overlay log: not found in {searched}")),
   }
   evidence.add_opt(&sup.armed_line);
   if let Some(bridge) = bridge_path {
      evidence.add(format!("bridge_live=true ({})", bridge.display()));
   }
   let what = match &logs.overlay_path {
      Some(path) => format!(
         "The overlay process is running, but its log file `{}` is empty. The overlay likely failed during graphics/engine startup before it could write anything.",
         path.display()
      ),
      None => "The overlay process is running, but no overlay-*.log exists in the kit logs or %LOCALAPPDATA%/PrismShade/Logs. The overlay likely failed during graphics startup or couldn't write its log.".to_string(),
   };
   let mut report = format!(
      "Overlay process is running but no usable overlay-*.log was found (PID {pid}).\n\
       Overlay log: {}\nSearched folders: {searched}\n\
       Supervisor: {}\nBridge file: {}\n",
      display_optional(&logs.overlay_path),
      sup.armed_line.as_deref().unwrap_or("(no armed line)"),
      display_path(bridge_path)
   );
   report.push_str("Overlay startup/graphics failure suspected. If it keeps happening, send this report and check the Windows Application event log for the overlay crash.");
   make_diag(
      "error",
      "overlay_log_missing",
      "Overlay is running without a usable log",
      what,
      Some(
         "Close PrismShade and end any leftover overlay/eurotrucks2 overlay processes in Task Manager. Add the PrismShade kit folder to your antivirus exclusions, update your GPU driver, run PrismShade as administrator, then press Start again. If it keeps closing, send this report."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn working_diagnosis(ev: &OverlayEvents) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   if let Some((_, line)) = &ev.source_shared {
      evidence.add(line);
   }
   if let Some(status) = &ev.depth_status {
      if status.reason == "Scene depth available" {
         evidence.add(&status.line);
      }
   }
   if let Some(summary) = &ev.depthstatus {
      if summary.value == Some(4) {
         evidence.add(&summary.line);
      }
   }
   let what = if let Some(summary) = &ev.depthstatus {
      if summary.value == Some(4) && (summary.validated || summary.shared) {
         format!(
            "Roblox's scene depth is reaching the overlay and is validated/shared (DEPTHSTATUS value=4, validated={}, shared={}). Depth-reading effects can run.",
            if summary.validated { 1 } else { 0 },
            if summary.shared { 1 } else { 0 }
         )
      } else if ev.source_shared.is_some() {
         "The overlay has opened Roblox's shared scene depth surface (`DEPTH source=shared`), so depth-reading effects can run.".to_string()
      } else {
         "Roblox's scene depth is reaching the overlay and the latest depth status is Scene depth available; depth-reading effects can run.".to_string()
      }
   } else if let Some(status) = &ev.depth_status {
      format!(
         "Roblox's scene depth is reaching the overlay (`{}`), so depth-reading effects can run.",
         status.line
      )
   } else {
      "The overlay has opened Roblox's shared scene depth surface (`DEPTH source=shared`), so depth-reading effects can run.".to_string()
   };
   make_diag("ok", "working", "Scene depth is working", what, None, None, evidence.finish())
}

fn bridge_fallback(
   line: &str,
   logs: &Logs,
   sup: &Supervisor,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let error = line
      .splitn(2, "error=")
      .nth(1)
      .map(str::trim)
      .filter(|text| !text.is_empty())
      .unwrap_or("unknown error");
   let mut evidence = Evidence::new();
   evidence.add(line);
   evidence.add_opt(&sup.armed_line);
   let what = format!(
      "The overlay couldn't start its Direct3D 12 shared-depth bridge and fell back to Direct3D 11 (`{line}`). Shared scene depth won't reach the overlay on the fallback path."
   );
   let report = format!(
      "Overlay D3D12 bridge initialization failed and fell back to D3D11.\n\
       Line: {line}\nError: {error}\n\
       Supervisor: {}\nBridge file: {}\nOverlay log: {}\n\
       If updating the GPU driver and matching the GPU for Roblox and PrismShade doesn't fix D3D12 bridge startup, send this report.",
      sup.armed_line.as_deref().unwrap_or("(no armed line)"),
      display_path(bridge_path),
      display_optional(&logs.overlay_path)
   );
   make_diag(
      "error",
      "bridge_fallback",
      "D3D12 depth bridge failed (fell back to D3D11)",
      what,
      Some(
         "Update your GPU driver (NVIDIA/AMD/Intel) and Windows, close other overlays/recording tools, then restart PrismShade. The bridge needs Direct3D 12 on the GPU PrismShade uses; on a hybrid-GPU laptop set Roblox and PrismShade to the same GPU in Windows Settings > System > Display > Graphics."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn overlay_init_failed(
   line: &str,
   logs: &Logs,
   sup: &Supervisor,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let raw = hresult_from(line, "HRESULT");
   let meaning = decode_hresult(&raw);
   let mut evidence = Evidence::new();
   evidence.add(line);
   evidence.add_opt(&sup.armed_line);
   let what = format!(
      "The overlay couldn't initialize Direct3D 11 (ERROR D3D11 overlay initialization HRESULT={raw}: {meaning}), so it can't draw or read depth on this machine."
   );
   let report = format!(
      "Overlay D3D11 initialization failed.\n\
       Line: {line}\nHRESULT {raw}: {meaning}\n\
       Overlay log: {}\nSupervisor: {}\nBridge file: {}\n\
       If it persists after updating the GPU driver and matching the GPU, send this report.",
      display_optional(&logs.overlay_path),
      sup.armed_line.as_deref().unwrap_or("(no armed line)"),
      display_path(bridge_path)
   );
   make_diag(
      "error",
      "overlay_init_failed",
      "Overlay graphics initialization failed",
      what,
      Some(
         "Update your GPU driver (NVIDIA/AMD/Intel) and Windows, close other overlays/recording tools, then restart PrismShade. On a hybrid-GPU laptop set Roblox and PrismShade to the same GPU in Windows Settings > System > Display > Graphics. Run PrismShade as administrator and start again."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn overlay_present_failed(
   line: &str,
   logs: &Logs,
   sup: &Supervisor,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let raw = hresult_from(line, "HRESULT");
   let meaning = decode_hresult(&raw);
   let mut evidence = Evidence::new();
   evidence.add(line);
   evidence.add_opt(&sup.armed_line);
   let what = format!(
      "The overlay's Direct3D 11 draw/present call failed (ERROR draw/presentation HRESULT={raw}: {meaning}). The overlay window may freeze, flash, or stop showing effects."
   );
   let report = format!(
      "Overlay draw/presentation failed.\n\
       Line: {line}\nHRESULT {raw}: {meaning}\n\
       Overlay log: {}\nSupervisor: {}\nBridge file: {}\n\
       If it persists after a driver update and closing other overlays, send this report.",
      display_optional(&logs.overlay_path),
      sup.armed_line.as_deref().unwrap_or("(no armed line)"),
      display_path(bridge_path)
   );
   make_diag(
      "error",
      "overlay_present_failed",
      "Overlay failed while drawing or presenting",
      what,
      Some(
         "Update your GPU driver, close other overlay/recording apps, and restart PrismShade. On hybrid-GPU laptops set Roblox and PrismShade to the same GPU in Windows Settings > System > Display > Graphics. If Roblox is fullscreen, switch it to windowed or borderless."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn underui_size_mismatch(
   line: &str,
   logs: &Logs,
   sup: &Supervisor,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let request = field_value(line, "request").unwrap_or("unknown");
   let swap = field_value(line, "swap").unwrap_or("unknown");
   let mut evidence = Evidence::new();
   evidence.add(line);
   evidence.add_opt(&sup.armed_line);
   let what = format!(
      "The under-UI scene requested a {request} render size while the overlay swap chain is {swap}. PrismShade skips under-UI scene processing while those sizes differ, so effects can freeze or stop updating."
   );
   let report = format!(
      "Under-UI scene size mismatch.\n\
       Line: {line}\nRequested size: {request}; overlay swap-chain size: {swap}\n\
       Supervisor: {}\nBridge file: {}\nOverlay log: {}\n\
       If the sizes already match and this persists, send this report.",
      sup.armed_line.as_deref().unwrap_or("(no armed line)"),
      display_path(bridge_path),
      display_optional(&logs.overlay_path)
   );
   make_diag(
      "warning",
      "underui_size_mismatch",
      "Under-UI render size mismatch",
      what,
      Some(
         "Make Roblox and the PrismShade overlay the same size: run Roblox in windowed or borderless mode at your display resolution, turn off display scaling/DPI overrides for Roblox, or change the output height/scale in PrismShade Settings. Then restart Roblox and PrismShade."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn depth_source_rejected(
   line: &str,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let raw = field_value(line, "error")
      .unwrap_or("unknown")
      .trim()
      .trim_end_matches(';')
      .to_string();
   let meaning = decode_hresult(&raw);
   let size = field_value(line, "size").unwrap_or("unknown size");
   let handle = field_value(line, "handle").unwrap_or("?");
   let mut evidence = Evidence::new();
   evidence.add(line);
   evidence.add(format!("HRESULT {raw}: {meaning}"));
   evidence.add_opt(&sup.armed_line);
   let what = format!(
      "The overlay found Roblox's shared depth texture (handle {handle}, size {size}) but couldn't open it on its own graphics device: HRESULT {raw} — {meaning}. This is usually different GPUs for Roblox and PrismShade, a GPU driver limitation, or an access problem between the two processes."
   );
   let report = format!(
      "Overlay rejected the shared depth texture for Roblox PID {pid}.\n\
       Line: {line}\nHRESULT {raw}: {meaning}\nSize: {size}, handle: {handle}\n\
       Supervisor: {}\nBridge file: {}\nOverlay log: {}\n\
       If matching the GPU for Roblox and PrismShade, running elevated under the same account, and updating the GPU driver doesn't fix it, send this report.",
      sup.armed_line.as_deref().unwrap_or("(no armed line)"),
      display_path(bridge_path),
      display_optional(&logs.overlay_path)
   );
   make_diag(
      "error",
      "depth_source_rejected",
      "Overlay couldn't open Roblox's shared depth texture",
      what,
      Some(
         "On laptops with two GPUs (hybrid graphics), set both Roblox and PrismShade to the same GPU: open Windows Settings > System > Display > Graphics, add RobloxPlayerBeta.exe and the PrismShade launcher/overlay, and choose the same GPU for both. Run PrismShade as administrator under the same Windows account as Roblox, update your GPU driver, then fully restart Roblox and PrismShade."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn shared_report_tail(logs: &Logs, sup: &Supervisor, pid: u32, bridge_path: Option<&Path>) -> String {
   format!(
      "Supervisor: armed PID {pid} ({})\nBridge: live at {}\nDepth host log: {}\nSupervisor log: {}\nOverlay log: {}",
      sup.armed_line.as_deref().unwrap_or("(no armed line)"),
      display_path(bridge_path),
      display_optional(&logs.host_path),
      display_optional(&logs.supervisor_path),
      display_optional(&logs.overlay_path)
   )
}

fn no_depth_candidate(
   status: &DepthStatusEvent,
   ev: &OverlayEvents,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add(&status.line);
   if let Some(summary) = &ev.depthstatus {
      evidence.add(&summary.line);
   }
   let what = "Roblox is running, but the overlay sees no scene depth candidate in the draws it observes. This is normal on the Roblox menu, loading screens, 2D/UI-only places, or while the Roblox window is minimized.".to_string();
   let report = format!(
      "Depth status reason: No depth candidate in observed draws.\n\
       Line: {}\n{}\n\
       If you are already in a 3D experience with the Roblox window visible and this persists, send this report.",
      status.line,
      shared_report_tail(logs, sup, pid, bridge_path)
   );
   make_diag(
      "warning",
      "no_depth_candidate",
      "No 3D scene depth is being drawn yet",
      what,
      Some(
         "Join a 3D experience (one with a visible 3D world), keep the Roblox window open, visible and not minimized, then wait a few seconds for depth to appear."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn msaa_required(
   status: &DepthStatusEvent,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add(&status.line);
   let what = "Roblox is rendering with MSAA (multisampled anti-aliasing), so its depth buffer is multisampled. PrismShade needs a validated resolve before it can use that depth, and none succeeded.".to_string();
   let report = format!(
      "Depth status reason: MSAA depth requires a validated resolve.\n\
       Line: {}\n{}\n\
       If lowering Graphics Quality / disabling MSAA doesn't clear it, send this report.",
      status.line,
      shared_report_tail(logs, sup, pid, bridge_path)
   );
   make_diag(
      "warning",
      "msaa_depth_requires_resolve",
      "MSAA depth needs a resolve PrismShade can't validate",
      what,
      Some(
         "In Roblox open Settings > Video, lower Graphics Quality or turn off MSAA/anti-aliasing (set it to 1x), then fully restart Roblox and PrismShade."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn depth_format_unsupported(
   status: &DepthStatusEvent,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add(&status.line);
   let size = status.size.as_deref().unwrap_or("an unknown size");
   let what = format!(
      "Roblox is publishing depth at {size} in a format or dimensions the overlay's Direct3D 11 device can't accept (Depth format or dimensions unsupported)."
   );
   let report = format!(
      "Depth status reason: Depth format or dimensions unsupported.\n\
       Line: {}\nSize: {size}\n{}\n\
       The overlay's D3D11 device can't handle Roblox's depth format/dimensions; a developer change may be needed to support this format. Send this report with the line above.",
      status.line,
      shared_report_tail(logs, sup, pid, bridge_path)
   );
   make_diag(
      "warning",
      "depth_format_unsupported",
      "Roblox's depth format isn't supported",
      what,
      Some(
         "In Roblox open Settings > Video, lower Graphics Quality, turn off MSAA/anti-aliasing, and try windowed mode at a standard resolution such as 1920x1080 or 1280x720. Then restart Roblox and PrismShade."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn depth_readback_failed(
   status: &DepthStatusEvent,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add(&status.line);
   let what = "Roblox's GPU readback of scene depth failed (Depth status reason: Depth readback failed), so no depth frame reached the overlay.".to_string();
   let report = format!(
      "Depth status reason: Depth readback failed.\n\
       Line: {}\n{}\n\
       If it repeats after restarting Roblox and PrismShade, send this report.",
      status.line,
      shared_report_tail(logs, sup, pid, bridge_path)
   );
   make_diag(
      "error",
      "depth_readback_failed",
      "Depth readback failed",
      what,
      Some(
         "Fully restart Roblox and PrismShade. Lower Roblox Graphics Quality and turn off MSAA/anti-aliasing; close GPU overclocking or recording overlays, and update your GPU driver if it repeats."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn depth_capture_stopped(
   status: &DepthStatusEvent,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add(&status.line);
   let what = "The client stopped publishing depth (Depth status reason: Capture stopped). This usually means the 3D scene ended, a loading screen or teleport replaced it, or depth capture was torn down.".to_string();
   let report = format!(
      "Depth status reason: Capture stopped.\n\
       Line: {}\n{}\n\
       If it stays stopped in an active 3D scene, send this report.",
      status.line,
      shared_report_tail(logs, sup, pid, bridge_path)
   );
   make_diag(
      "warning",
      "depth_capture_stopped",
      "Depth capture stopped",
      what,
      Some(
         "Wait for the experience to finish loading. If it stays stopped, leave and rejoin the experience, or fully restart Roblox and PrismShade."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn depth_readback_pending(
   status: &DepthStatusEvent,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add(&status.line);
   let what = "Roblox requested a scene-depth readback from the GPU and it hasn't returned yet (Depth status reason: GPU readback pending). This can be a normal first-frame delay.".to_string();
   let report = format!(
      "Depth status reason: GPU readback pending.\n\
       Line: {}\n{}\n\
       If it stays pending for more than a few seconds, send this report.",
      status.line,
      shared_report_tail(logs, sup, pid, bridge_path)
   );
   make_diag(
      "info",
      "depth_readback_pending",
      "Depth is still waiting on GPU readback",
      what,
      Some(
         "Wait a few seconds in the 3D scene. If it stays pending, lower Roblox Graphics Quality, restart Roblox and PrismShade, or update your GPU driver."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn depth_readback_unvalidated(
   status: &DepthStatusEvent,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add(&status.line);
   let what = "Depth bytes were read back on the client and uploaded to the overlay, but scene-depth validation hasn't completed yet (Depth status reason: Depth bytes read back on the client).".to_string();
   let report = format!(
      "Depth bytes were read back on the client but not validated yet.\n\
       Line: {}\n{}\n\
       If it persists in a 3D scene, send this report.",
      status.line,
      shared_report_tail(logs, sup, pid, bridge_path)
   );
   make_diag(
      "warning",
      "depth_readback_unvalidated",
      "Depth readback isn't validated yet",
      what,
      Some(
         "Wait a few seconds in a 3D scene with the Roblox window visible. If it persists, lower Roblox Graphics Quality, fully restart Roblox and PrismShade, and update your GPU driver."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn external_depth_candidate(
   line: &str,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   evidence.add(line);
   let what = format!(
      "The depth reaching the overlay is a candidate/reconstructed surface whose scene ownership hasn't been validated, rather than Roblox's validated shared scene depth (`{line}`). Depth effects may be approximate or unstable."
   );
   let report = format!(
      "Overlay is using unverified candidate/external depth.\n\
       Line: {line}\n{}\n\
       If candidate depth persists in a 3D scene, send this report.",
      shared_report_tail(logs, sup, pid, bridge_path)
   );
   make_diag(
      "warning",
      "external_depth_candidate",
      "PrismShade is using unverified candidate depth",
      what,
      Some(
         "Join a 3D experience and keep the Roblox window visible and not minimized. Close extra Roblox clients, fully restart Roblox and PrismShade, and on hybrid-GPU laptops set both to the same GPU in Windows Settings > System > Display > Graphics. If you changed game settings, press Update offsets."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn depth_preview(ev: &OverlayEvents) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   if let Some(summary) = &ev.depthstatus {
      evidence.add(&summary.line);
   }
   make_diag(
      "info",
      "depth_preview",
      "Depth preview mode is active",
      "PrismShade/the overlay is in depth preview mode (DEPTHSTATUS value=3). Preview shows a depth view for inspection rather than live validated scene depth.",
      Some(
         "Open the PrismShade overlay menu and turn off depth preview (or restart PrismShade with preview disabled), then check the diagnosis again."
            .to_string(),
      ),
      None,
      evidence.finish(),
   )
}

fn no_shared_depth(
   ev: &OverlayEvents,
   logs: &Logs,
   sup: &Supervisor,
   pid: u32,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   let what;
   if let Some((_, line)) = &ev.depth_none {
      evidence.add(line);
      what = format!(
         "The overlay reports no shared client depth surface after startup: `{line}` Depth-reading effects can't run without it."
      );
   } else if ev.depthstatus.as_ref().is_some_and(|d| d.value == Some(1)) {
      let summary = ev.depthstatus.as_ref().expect("checked above");
      evidence.add(&summary.line);
      what = format!(
         "The overlay's depth status is none (DEPTHSTATUS value=1, validated={}, shared={}): Roblox's shared depth surface isn't reaching it.",
         if summary.validated { 1 } else { 0 },
         if summary.shared { 1 } else { 0 }
      );
   } else {
      evidence.add(format!("overlay log: {}", display_optional(&logs.overlay_path)));
      what = "The overlay is running, but its log has no depth status yet: no shared depth surface from Roblox is reaching it.".to_string();
   }
   if let Some(summary) = &ev.depthstatus {
      evidence.add(&summary.line);
   }
   if let Some(status) = &ev.depth_status {
      evidence.add(&status.line);
   }
   evidence.add_opt(&sup.armed_line);
   evidence.add(format!("bridge_live=true ({})", display_path(bridge_path)));

   let mut report = String::from("No shared scene depth reached the overlay.\n");
   if let Some((_, line)) = &ev.depth_none {
      report.push_str(&format!("Overlay: {line}\n"));
   }
   if let Some(summary) = &ev.depthstatus {
      report.push_str(&format!("Overlay: {}\n", summary.line));
   }
   if let Some(status) = &ev.depth_status {
      report.push_str(&format!("Last depth status: {}\n", status.line));
   }
   report.push_str(&format!("{}\n", shared_report_tail(logs, sup, pid, bridge_path)));
   report.push_str("If it persists after keeping Roblox visible in a 3D scene, running elevated under the same account, and matching the GPU for both apps, send this report with the logs from Diagnostics.");
   make_diag(
      "error",
      "no_shared_depth",
      "No shared depth is reaching the overlay",
      what,
      Some(
         "Keep Roblox in a 3D experience with the window visible and not minimized. Run PrismShade as administrator under the same Windows account as Roblox. On a laptop with two GPUs, set both Roblox and PrismShade to the same GPU in Windows Settings > System > Display > Graphics. Then fully restart Roblox and PrismShade and start the session again."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn unknown_fallback(
   input: &Inputs<'_>,
   logs: &Logs,
   sup: &Supervisor,
   extra_evidence: &[String],
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let mut evidence = Evidence::new();
   for line in extra_evidence {
      evidence.add(line);
   }
   if evidence.lines.is_empty() {
      evidence.add_opt(&sup.armed_line);
      evidence.add_opt(&sup.started_line);
      if let Some(bridge) = bridge_path {
         evidence.add(format!("bridge file: {} ({})", bridge.display(), bridge_fact(bridge)));
      }
   }
   if evidence.lines.is_empty() {
      evidence.add(format!(
         "elevated={} roblox_pid={} injector_running={} overlay_running={} bridge_live={}",
         input.elevated,
         input
            .roblox_pid
            .map(|pid| pid.to_string())
            .unwrap_or_else(|| "none".to_string()),
         input.injector_running,
         input.overlay_running,
         input.bridge_live
      ));
   }

   let mut report = String::from("Depth is not confirmed and logs didn't match a known cause.\n");
   report.push_str(&format!(
      "State: elevated={}, roblox_running={}, roblox_pid={}, injector_running={}, overlay_running={}, bridge_live={}, offsets_outdated={}, offsets_installed={}\n",
      input.elevated,
      input.roblox_running,
      input
         .roblox_pid
         .map(|pid| pid.to_string())
         .unwrap_or_else(|| "none".to_string()),
      input.injector_running,
      input.overlay_running,
      input.bridge_live,
      input.offsets_outdated,
      input.offsets_installed
   ));
   report.push_str(&format!(
      "Supervisor log: {}\nDepth host log: {}\nOverlay log: {}\ndepth.txt: {}\n",
      display_optional(&logs.supervisor_path),
      display_optional(&logs.host_path),
      display_optional(&logs.overlay_path),
      display_optional(&logs.depth_record_path)
   ));
   if let Some(bridge) = bridge_path {
      report.push_str(&format!("Bridge file: {} ({})\n", bridge.display(), bridge_fact(bridge)));
   }
   for line in extra_evidence {
      report.push_str(&format!("Evidence: {line}\n"));
   }
   if !sup.recent_lines.is_empty() {
      let start = sup.recent_lines.len().saturating_sub(4);
      report.push_str("Supervisor tail:\n");
      for line in &sup.recent_lines[start..] {
         report.push_str(&format!("  {line}\n"));
      }
   }
   report.push_str("Send this report with the logs from Diagnostics.");

   make_diag(
      "error",
      "unknown",
      "Depth isn't confirmed and the cause is unknown",
      "Depth is not confirmed and logs didn't match a known cause.",
      Some(
         "Copy the logs from Diagnostics. Fully close PrismShade and Roblox, restart PrismShade as administrator, then start Roblox and the session again. If depth still isn't working, send the copied logs and this report."
            .to_string(),
      ),
      Some(report),
      evidence.finish(),
   )
}

fn arm_failure(
   input: &Inputs<'_>,
   logs: &Logs,
   failure: &ArmFailure,
   bridge_path: Option<&Path>,
) -> DepthDiagnosis {
   let error = failure.error.as_str();
   let lower = error.to_ascii_lowercase();
   let pid = failure.pid.or(input.roblox_pid);
   let pid_text = pid
      .map(|pid| format!("PID {pid}"))
      .unwrap_or_else(|| "the Roblox client".to_string());
   let host_path = display_optional(&logs.host_path);
   let sup_path = display_optional(&logs.supervisor_path);
   let bridge_text = display_path(bridge_path);

   let missing_marker = lower.contains("is missing from the kit folder") || lower.contains("missing from the kit");
   if missing_marker {
      let mut evidence = Evidence::new();
      evidence.add(&failure.line);
      let report = format!(
         "Depth host reported a missing kit file for {pid_text}: {error}\n\
          Supervisor: {}\nSupervisor log: {sup_path}\nDepth host log: {host_path}\n\
          The kit is incomplete or antivirus removed a file. Re-extract/reopen and send this report if files vanish again.",
         failure.line
      );
      return make_diag(
         "error",
         "kit_incomplete",
         "A kit file required for depth is missing",
         format!("The depth host couldn't arm {pid_text} because a kit file is missing: {error}."),
         Some(
            "Close PrismShade and reopen the downloaded PrismShade EXE so it repairs/re-extracts the kit (or re-extract the whole archive). Add the kit folder to your antivirus exclusions, then start again."
               .to_string(),
         ),
         Some(report),
         evidence.finish(),
      );
   }

   let elevation_marker = lower.contains("os error 740")
      || lower.contains("needs administrator")
      || lower.contains("requires elevation");
   if elevation_marker {
      let mut evidence = Evidence::new();
      evidence.add(&failure.line);
      for clue in elevation_clues(logs).iter().take(4) {
         evidence.add(clue);
      }
      let mut report = format!(
         "Depth host failed to start/arm because elevation was required ({error}).\n\
          Supervisor: {}\nSupervisor log: {sup_path}\nDepth host log: {host_path}\nBridge file: {bridge_text}\n",
         failure.line
      );
      for clue in elevation_clues(logs) {
         report.push_str(&format!("  {clue}\n"));
      }
      report.push_str("If starting PrismShade as administrator under the same account as Roblox doesn't clear it, send this report.");
      return make_diag(
         "error",
         "not_elevated",
         "Depth host needs administrator rights",
         format!(
            "The depth host reported an elevation failure while arming {pid_text}: {error}. It could not open Roblox without administrator rights."
         ),
         Some(ADMIN_FIX.to_string()),
         Some(report),
         evidence.finish(),
      );
   }

   let access_marker = lower.contains("access is denied")
      || lower.contains("access denied")
      || lower.contains("os error 5")
      || lower.contains("status_access_denied")
      || lower.contains("0x80070005");
   if access_marker {
      let host_access = access_denied_hint(&logs.host_text);
      let mut evidence = Evidence::new();
      evidence.add(&failure.line);
      if let Some(clue) = &host_access {
         evidence.add(clue);
      }
      let mut report = format!(
         "Depth host was denied access while arming {pid_text}: {error}\n\
          Supervisor: {}\nSupervisor log: {sup_path}\nDepth host log: {host_path}\nBridge file: {bridge_text}\n",
         failure.line
      );
      if let Some(clue) = &host_access {
         report.push_str(&format!("Host log: {clue}\n"));
      }
      report.push_str("Access was denied to the Roblox process; elevation/account mismatch or antivirus blocking is suspected. Send this report if the steps above don't fix it.");
      return make_diag(
         "error",
         "arm_access_denied",
         "Windows denied the depth host access to Roblox",
         format!(
            "The depth host was denied access to Roblox ({pid_text}): {error}. This is usually an elevation/account mismatch between PrismShade and Roblox or antivirus blocking the kit."
         ),
         Some(format!(
            "{ADMIN_FIX} Also add the PrismShade kit folder and your Roblox folder to Windows Security/antivirus exclusions, including Controlled folder access and Exploit protection."
         )),
         Some(report),
         evidence.finish(),
      );
   }

   if lower.contains("timed out after") || lower.contains("timed out") {
      let clues = host_clues(&logs.host_text);
      let mut evidence = Evidence::new();
      evidence.add(&failure.line);
      for clue in clues.iter().take(4) {
         evidence.add(clue);
      }
      let mut report = format!(
         "Depth host timed out while arming {pid_text}: {error}\n\
          Supervisor: {}\nSupervisor log: {sup_path}\nDepth host log: {host_path}\nBridge file: {bridge_text}\n",
         failure.line
      );
      for clue in &clues {
         report.push_str(&format!("Host log: {clue}\n"));
      }
      report.push_str("The host did not return before the timeout (hung on Roblox or blocked by security software). Send this report if the steps above don't fix it.");
      return make_diag(
         "error",
         "arm_timeout",
         "Depth host timed out while arming Roblox",
         format!(
            "The depth host (prismshade-injector.exe) hung while arming {pid_text} and was stopped: {error}."
         ),
         Some(format!(
            "Fully close Roblox and PrismShade. {AV_FIX} Then start Roblox and PrismShade again."
         )),
         Some(report),
         evidence.finish(),
      );
   }

   if let Some(clue) = architecture_hint(&format!("{error}\n{}", logs.host_text)) {
      let mut evidence = Evidence::new();
      evidence.add(&failure.line);
      evidence.add(&clue);
      let report = format!(
         "Depth host reported an unsupported client architecture for {pid_text}: {error}\n\
          Host log: {clue}\nSupervisor: {}\nSupervisor log: {sup_path}\nDepth host log: {host_path}\n\
          The depth host is x64 and supports the standard 64-bit Roblox client only; this client architecture needs developer support. Send this report.",
         failure.line
      );
      return make_diag(
         "error",
         "client_architecture",
         "Roblox client architecture isn't supported",
         format!(
            "The depth host can't arm {pid_text} because the client architecture doesn't match the x64 depth host: {error}. Host log: `{clue}`."
         ),
         None,
         Some(report),
         evidence.finish(),
      );
   }

   if lower.contains("error code 69") || lower.contains("they detected us again") {
      let mut evidence = Evidence::new();
      evidence.add(&failure.line);
      if let Some(record) = first_nonempty_line(&logs.depth_record_text) {
         evidence.add(record);
      }
      let report = format!(
         "Depth host detection guard tripped for {pid_text}: {error}\n\
          Supervisor: {}\nSupervisor log: {sup_path}\nDepth host log: {host_path}\n\
          The stub image had an executable section at or above Hyperion's 0xA000 scan floor, so the loader shut off before the client could be scanned. Send this report to the devs.",
         failure.line
      );
      return make_diag(
         "error",
         "detection_guard",
         "They detected us again",
         crate::depth::DETECTION_MESSAGE,
         None,
         Some(report),
         evidence.finish(),
      );
   }

   let map_failure = lower.contains("mapdisguised failed")
      || (lower.contains("mapdisguised") && lower.contains("failed"));
   if map_failure {
      let clues = host_clues(&logs.host_text);
      let access_clue = access_denied_hint(&logs.host_text);
      let mut evidence = Evidence::new();
      evidence.add(&failure.line);
      for clue in clues.iter().take(5) {
         evidence.add(clue);
      }
      if let Some(record) = first_nonempty_line(&logs.depth_record_text) {
         evidence.add(record);
      }
      let mut report = format!(
         "Depth host couldn't map its stub into Roblox {pid_text}: {error}\n\
          Supervisor: {}\nSupervisor log: {sup_path}\nDepth host log: {host_path}\nBridge file: {bridge_text}\n",
         failure.line
      );
      if let Some(record) = first_nonempty_line(&logs.depth_record_text) {
         report.push_str(&format!("depth.txt: {record}\n"));
      }
      for clue in &clues {
         report.push_str(&format!("Host log: {clue}\n"));
      }
      if let Some(clue) = &access_clue {
         report.push_str(&format!("Access clue: {clue}\n"));
      }
      report.push_str("Mapping is blocked. Generic map failures are usually antivirus/anti-cheat blocking manual mapping or an integrity mismatch; if the exclusion steps above don't clear it, send this report.");
      let what = if let Some(clue) = &access_clue {
         format!(
            "The depth host couldn't map its stub into {pid_text}: mapdisguised failed. The host log shows an access/integrity clue: `{clue}`. Antivirus, Windows Security, or an elevation/account mismatch is blocking the mapping."
         )
      } else {
         format!(
            "The depth host couldn't map its stub into {pid_text}: mapdisguised failed. The mapping was blocked, usually by antivirus/anti-cheat or a protected Roblox process."
         )
      };
      return make_diag(
         "error",
         "map_failed",
         "Depth host couldn't map into Roblox",
         what,
         Some(format!(
            "Add the PrismShade kit folder and your Roblox folder to Windows Security/antivirus exclusions (including Controlled folder access and Exploit protection), close other overlays/anti-cheat tools, run PrismShade as administrator under the same Windows account as Roblox, then fully restart Roblox and PrismShade."
         )),
         Some(report),
         evidence.finish(),
      );
   }

   let patch_failure = lower.contains("patchom")
      || lower.contains("patch failed")
      || lower.contains("slot write");
   if patch_failure {
      let clues = patch_clues(&logs.host_text);
      let mut evidence = Evidence::new();
      evidence.add(&failure.line);
      for clue in clues.iter().take(5) {
         evidence.add(clue);
      }
      if let Some(record) = first_nonempty_line(&logs.depth_record_text) {
         evidence.add(record);
      }
      let mut report = format!(
         "Depth host mapped the stub but couldn't patch the Roblox context table for {pid_text}: {error}\n\
          Supervisor: {}\nSupervisor log: {sup_path}\nDepth host log: {host_path}\nBridge file: {bridge_text}\n",
         failure.line
      );
      if let Some(record) = first_nonempty_line(&logs.depth_record_text) {
         report.push_str(&format!("depth.txt: {record}\n"));
      }
      for clue in &clues {
         report.push_str(&format!("Host log: {clue}\n"));
      }
      report.push_str("PATCHOM 33 failed after the stub mapped. This is usually a Roblox update changing the context table, a table-scan race, or stale offsets; it is not reliably user-fixable. Send this report with the PATCHOM/host lines above.");
      return make_diag(
         "error",
         "patch_failed",
         "Depth host couldn't patch Roblox's context table",
         format!(
            "The stub was mapped into {pid_text}, but writing the depth context slot (patchom 33) failed: {error}. This usually means Roblox updated, the context table scan raced startup, or the cached offsets need refreshing."
         ),
         Some(
            "Fully close Roblox, press Update offsets in PrismShade and wait for it to finish, then start Roblox and PrismShade again. If it still fails, send this report — the context patch needs a developer update."
               .to_string(),
         ),
         Some(report),
         evidence.finish(),
      );
   }

   let clues = host_clues(&logs.host_text);
   let mut evidence = Evidence::new();
   evidence.add(&failure.line);
   for clue in clues.iter().take(5) {
      evidence.add(clue);
   }
   if let Some(record) = first_nonempty_line(&logs.depth_record_text) {
      evidence.add(record);
   }
   let mut report = format!(
      "Depth host failed to arm {pid_text}: {error}\n\
       Supervisor: {}\nSupervisor log: {sup_path}\nDepth host log: {host_path}\nBridge file: {bridge_text}\n",
      failure.line
   );
   if let Some(record) = first_nonempty_line(&logs.depth_record_text) {
      report.push_str(&format!("depth.txt: {record}\n"));
   }
   for clue in &clues {
      report.push_str(&format!("Host log: {clue}\n"));
   }
   report.push_str("Send this report if restarting as administrator doesn't clear the arm failure.");
   make_diag(
      "error",
      "arm_failed",
      "Depth host failed to arm Roblox",
      format!(
         "The depth supervisor tried to arm {pid_text} but prismshade-injector.exe failed: {error}."
      ),
      Some(format!(
         "Fully close Roblox and PrismShade, run PrismShade as administrator under the same Windows account as Roblox, check antivirus isn't blocking the kit folder, then start again."
      )),
      Some(report),
      evidence.finish(),
   )
}

#[derive(Default)]
struct Logs {
   pid: Option<u32>,
   supervisor_path: Option<PathBuf>,
   supervisor_text: String,
   host_path: Option<PathBuf>,
   host_text: String,
   depth_record_path: Option<PathBuf>,
   depth_record_text: String,
   overlay_path: Option<PathBuf>,
   overlay_text: String,
}

impl Logs {
   fn load(input: &Inputs<'_>) -> Self {
      let supervisor_path = newest_across(input.log_dirs, "depth-supervisor");
      let host_path = newest_depth_host(input.log_dirs, input.roblox_pid);
      let depth_record_path = newest_named(input.log_dirs, "depth.txt");
      let overlay_path = newest_across(input.log_dirs, "overlay-");
      let supervisor_text = read_tail(&supervisor_path);
      let host_text = read_tail(&host_path);
      let depth_record_text = read_tail(&depth_record_path);
      let overlay_text = read_tail(&overlay_path);
      Self {
         pid: input.roblox_pid,
         supervisor_path,
         supervisor_text,
         host_path,
         host_text,
         depth_record_path,
         depth_record_text,
         overlay_path,
         overlay_text,
      }
   }
}

fn read_tail(path: &Option<PathBuf>) -> String {
   path.as_deref()
      .map(crate::logs::tail_text)
      .unwrap_or_default()
}

fn modified_at(path: &Path) -> SystemTime {
   fs::metadata(path)
      .and_then(|meta| meta.modified())
      .unwrap_or(SystemTime::UNIX_EPOCH)
}

fn newest_across(dirs: &[PathBuf], prefix: &str) -> Option<PathBuf> {
   dirs.iter()
      .filter_map(|dir| crate::logs::newest(dir, prefix))
      .max_by_key(|path| modified_at(path))
}

fn newest_named(dirs: &[PathBuf], name: &str) -> Option<PathBuf> {
   dirs.iter()
      .map(|dir| dir.join(name))
      .filter(|path| path.is_file())
      .max_by_key(|path| modified_at(path))
}

// depth-<pid>.log for the current client when it exists, otherwise the newest
// numeric depth host log across the log folders.  depth-supervisor.log and
// depth.txt share the prefix but are read separately.
fn newest_depth_host(dirs: &[PathBuf], pid: Option<u32>) -> Option<PathBuf> {
   if let Some(pid) = pid {
      if let Some(path) = newest_named(dirs, &format!("depth-{pid}.log")) {
         return Some(path);
      }
   }
   let mut best: Option<(SystemTime, PathBuf)> = None;
   for dir in dirs {
      let Ok(entries) = fs::read_dir(dir) else {
         continue;
      };
      for entry in entries.flatten() {
         let name = entry.file_name().to_string_lossy().to_string();
         if !name.starts_with("depth-") || !name.ends_with(".log") || name == "depth-supervisor.log" {
            continue;
         }
         let middle = &name["depth-".len()..name.len() - ".log".len()];
         if middle.is_empty() || !middle.chars().all(|c| c.is_ascii_digit()) {
            continue;
         }
         let path = entry.path();
         let modified = modified_at(&path);
         if best.as_ref().is_none_or(|(current, _)| modified > *current) {
            best = Some((modified, path));
         }
      }
   }
   best.map(|(_, path)| path)
}

#[derive(Default)]
struct Supervisor {
   started: bool,
   started_line: Option<String>,
   last_client: Option<u32>,
   last_client_line: Option<String>,
   no_client_line: Option<String>,
   arming_pid: Option<u32>,
   arming_line: Option<String>,
   armed_pid: Option<u32>,
   armed_line: Option<String>,
   failure: Option<ArmFailure>,
   recent_lines: Vec<String>,
}

#[derive(Clone)]
struct ArmFailure {
   pid: Option<u32>,
   error: String,
   line: String,
}

impl Supervisor {
   fn parse(text: &str) -> Self {
      let mut sup = Self::default();
      for raw in text.lines() {
         let line = raw.trim();
         if !line.starts_with("supervisor:") {
            continue;
         }
         if sup.recent_lines.len() == 12 {
            sup.recent_lines.remove(0);
         }
         sup.recent_lines.push(line.to_string());
         if line.starts_with("supervisor: started") {
            sup.started = true;
            sup.started_line = Some(line.to_string());
         } else if let Some(rest) = line.strip_prefix("supervisor: client pid ") {
            if let Ok(pid) = rest.trim().parse::<u32>() {
               if sup.last_client != Some(pid) {
                  sup.armed_pid = None;
                  sup.armed_line = None;
                  sup.arming_pid = None;
                  sup.arming_line = None;
                  sup.failure = None;
               }
               sup.last_client = Some(pid);
               sup.last_client_line = Some(line.to_string());
               sup.no_client_line = None;
            }
         } else if line.starts_with("supervisor: no client") {
            sup.last_client = None;
            sup.last_client_line = None;
            sup.no_client_line = Some(line.to_string());
            sup.armed_pid = None;
            sup.armed_line = None;
            sup.arming_pid = None;
            sup.arming_line = None;
            sup.failure = None;
         } else if let Some(rest) = line.strip_prefix("supervisor: arming depth for pid ") {
            if let Ok(pid) = rest.trim().parse::<u32>() {
               sup.arming_pid = Some(pid);
               sup.arming_line = Some(line.to_string());
               sup.armed_pid = None;
               sup.armed_line = None;
               sup.failure = None;
            }
         } else if let Some(rest) = line.strip_prefix("supervisor: armed pid ") {
            if let Ok(pid) = rest.trim().parse::<u32>() {
               sup.armed_pid = Some(pid);
               sup.armed_line = Some(line.to_string());
               if sup
                  .failure
                  .as_ref()
                  .is_some_and(|failure| failure.pid.is_none() || failure.pid == Some(pid))
               {
                  sup.failure = None;
               }
            }
         } else if let Some(rest) = line.strip_prefix("supervisor: arm failed: ") {
            let error = rest
               .split("; retrying in ")
               .next()
               .unwrap_or(rest)
               .trim()
               .to_string();
            sup.failure = Some(ArmFailure {
               pid: sup.arming_pid,
               error,
               line: line.to_string(),
            });
            sup.armed_pid = None;
            sup.armed_line = None;
         }
         // `supervisor: arm stopped: ...` is a manual Stop, not an arm failure.
      }
      sup
   }
}

struct DepthStatusEvent {
   idx: usize,
   line: String,
   reason: String,
   uploaded: bool,
   validated: bool,
   shared: bool,
   size: Option<String>,
}

struct DepthSummaryEvent {
   idx: usize,
   line: String,
   value: Option<u32>,
   validated: bool,
   shared: bool,
}

#[derive(Default)]
struct OverlayEvents {
   init_error: Option<(usize, String)>,
   draw_error: Option<(usize, String)>,
   bridge_active: Option<(usize, String)>,
   bridge_fallback: Option<(usize, String)>,
   source_shared: Option<(usize, String)>,
   source_rejected: Option<(usize, String)>,
   depth_status: Option<DepthStatusEvent>,
   depthstatus: Option<DepthSummaryEvent>,
   depth_none: Option<(usize, String)>,
   underui_mismatch: Option<(usize, String)>,
   underui_serviced: Option<usize>,
   any_depth_line: bool,
}

impl OverlayEvents {
   fn parse(text: &str) -> Self {
      let mut ev = Self::default();
      for (idx, raw) in text.lines().enumerate() {
         let line = raw.trim();
         if line.is_empty() {
            continue;
         }
         if line.contains("ERROR D3D11 overlay initialization") {
            ev.init_error = Some((idx, line.to_string()));
         }
         if line.contains("ERROR draw/presentation") {
            ev.draw_error = Some((idx, line.to_string()));
         }
         if line.starts_with("BRIDGE active") {
            ev.bridge_active = Some((idx, line.to_string()));
         }
         if line.starts_with("BRIDGE fallback=d3d11") {
            ev.bridge_fallback = Some((idx, line.to_string()));
         }
         if line.starts_with("DEPTH source=") {
            ev.any_depth_line = true;
            match field_value(line, "source") {
               Some("shared") => ev.source_shared = Some((idx, line.to_string())),
               Some("rejected") => ev.source_rejected = Some((idx, line.to_string())),
               _ => {}
            }
         } else if line.starts_with("DEPTH status=") {
            ev.any_depth_line = true;
            ev.depth_status = Some(DepthStatusEvent {
               idx,
               line: line.to_string(),
               reason: reason_text(line).unwrap_or_default(),
               uploaded: parse_u32(field_value(line, "uploaded")).unwrap_or(0) != 0,
               validated: parse_u32(field_value(line, "validated")).unwrap_or(0) != 0,
               shared: parse_u32(field_value(line, "shared")).unwrap_or(0) != 0,
               size: field_value(line, "size").map(str::to_string),
            });
         } else if line.starts_with("DEPTHSTATUS ") {
            ev.any_depth_line = true;
            ev.depthstatus = Some(DepthSummaryEvent {
               idx,
               line: line.to_string(),
               value: parse_u32(field_value(line, "value")),
               validated: parse_u32(field_value(line, "validated")).unwrap_or(0) != 0,
               shared: parse_u32(field_value(line, "shared")).unwrap_or(0) != 0,
            });
         } else if line.starts_with("DEPTH none:") {
            ev.any_depth_line = true;
            ev.depth_none = Some((idx, line.to_string()));
         } else if line.starts_with("UNDERUI scene size mismatch") {
            ev.underui_mismatch = Some((idx, line.to_string()));
         } else if line.starts_with("UNDERUI scene first serviced") {
            ev.underui_serviced = Some(idx);
         }
      }
      ev
   }
}

// Matches `key=value` either at the start of the line or after a space; values
// end at the next whitespace.
fn field_value<'a>(line: &'a str, key: &str) -> Option<&'a str> {
   let marker = format!("{key}=");
   let start = if let Some(rest) = line.strip_prefix(&marker) {
      line.len() - rest.len()
   } else {
      let spaced = format!(" {marker}");
      line.find(&spaced)? + spaced.len()
   };
   let rest = &line[start..];
   let end = rest
      .find(|c: char| c == ' ' || c == '\t' || c == '\r' || c == '\n')
      .unwrap_or(rest.len());
   Some(&rest[..end])
}

fn parse_u32(value: Option<&str>) -> Option<u32> {
   value?.trim().parse().ok()
}

fn reason_text(line: &str) -> Option<String> {
   let start = line.find("reason=")? + "reason=".len();
   let rest = &line[start..];
   let end = rest.find(" frame=").unwrap_or(rest.len());
   Some(rest[..end].trim().to_string())
}

fn hresult_from(line: &str, key: &str) -> String {
   field_value(line, key)
      .map(|value| value.trim().trim_end_matches(';').to_string())
      .filter(|value| !value.is_empty())
      .unwrap_or_else(|| "unknown".to_string())
}

fn decode_hresult(raw: &str) -> &'static str {
   let trimmed = raw.trim().trim_end_matches(';').to_ascii_lowercase();
   let hex = trimmed.strip_prefix("0x").unwrap_or(&trimmed);
   match hex {
      "80070005" => "E_ACCESSDENIED (access denied)",
      "80070057" => "E_INVALIDARG (invalid argument)",
      "887a0005" => "DXGI_ERROR_DEVICE_REMOVED (GPU device was removed or reset)",
      "887a0004" => "DXGI_ERROR_UNSUPPORTED (unsupported format or feature)",
      "80004005" => "E_FAIL (unspecified Direct3D failure)",
      "887a0006" => "DXGI_ERROR_DEVICE_HUNG (GPU stopped responding)",
      "887a0007" => "DXGI_ERROR_DEVICE_RESET (GPU device was reset)",
      "887a0001" => "DXGI_ERROR_INVALID_CALL (invalid Direct3D call)",
      "8007000e" => "E_OUTOFMEMORY (out of memory)",
      _ => "unrecognized HRESULT",
   }
}

fn matching_lines(text: &str, needles: &[&str], limit: usize) -> Vec<String> {
   if limit == 0 {
      return Vec::new();
   }
   let mut found: Vec<String> = text
      .lines()
      .map(str::trim)
      .filter(|line| !line.is_empty())
      .filter(|line| {
         let lower = line.to_ascii_lowercase();
         needles.iter().any(|needle| lower.contains(needle))
      })
      .map(str::to_string)
      .collect();
   if found.len() > limit {
      found = found.split_off(found.len() - limit);
   }
   found
}

fn host_clues(text: &str) -> Vec<String> {
   let needles = [
      "query-denied",
      "open failed",
      "openprocess failed",
      "access is denied",
      "access denied",
      "error=5",
      "integrity=",
      "architecture",
      "32-bit",
      "wow64",
      "arm64",
      "manualmap",
      "mapdisguised",
      "patchom",
      "bringup",
      "denied",
      "anti-cheat",
      "anticheat",
      "failed",
   ];
   matching_lines(text, &needles, 6)
}

fn patch_clues(text: &str) -> Vec<String> {
   let needles = ["patchom", "patch", "slot", "manualmap", "failed", "error"];
   matching_lines(text, &needles, 6)
}

fn access_denied_hint(text: &str) -> Option<String> {
   let clues = matching_lines(
      text,
      &[
         "query-denied",
         "open failed",
         "openprocess failed",
         "access is denied",
         "access denied",
         "error=5",
         "integrity=",
      ],
      24,
   );
   for line in clues.into_iter().rev() {
      let lower = line.to_ascii_lowercase();
      if let Some(rest) = lower.split("integrity=").nth(1) {
         if let Some((target, rest)) = rest.split_once("self=") {
            let target = target.trim().split_whitespace().next().unwrap_or("");
            let current = rest.trim().split_whitespace().next().unwrap_or("");
            if !target.is_empty() && !current.is_empty() && target != current {
               return Some(line);
            }
         }
         continue;
      }
      return Some(line);
   }
   None
}

fn architecture_hint(text: &str) -> Option<String> {
   matching_lines(
      text,
      &[
         "architecture",
         "32-bit",
         "wow64",
         "arm64",
         "bad image",
         "machine type",
         "pe32",
         "not a valid win32",
         "wrong architecture",
      ],
      1,
   )
   .into_iter()
   .next()
}

fn first_nonempty_line(text: &str) -> Option<&str> {
   text.lines().map(str::trim).find(|line| !line.is_empty())
}

fn bridge_fact(path: &Path) -> &'static str {
   match fs::metadata(path) {
      Ok(_) => "exists but is stale or older than the Roblox process",
      Err(_) => "is missing",
   }
}

fn display_path(path: Option<&Path>) -> String {
   path.map(|path| path.display().to_string())
      .unwrap_or_else(|| "(no bridge file path: Roblox PID unknown)".to_string())
}

fn display_optional(path: &Option<PathBuf>) -> String {
   path.as_ref()
      .map(|path| path.display().to_string())
      .unwrap_or_else(|| "(not found)".to_string())
}

#[cfg(test)]
mod tests {
   use super::*;

   struct Scratch {
      root: PathBuf,
      kit: PathBuf,
      logs: PathBuf,
      temp: PathBuf,
   }

   impl Scratch {
      fn new(name: &str) -> Self {
         let root = std::env::temp_dir().join(format!(
            "prismshade-depth-diag-test-{name}-{}",
            std::process::id()
         ));
         let _ = fs::remove_dir_all(&root);
         let kit = root.join("kit");
         let logs = kit.join("logs");
         let temp = root.join("temp");
         fs::create_dir_all(&logs).unwrap();
         fs::create_dir_all(&temp).unwrap();
         fs::write(kit.join("prismshade-injector.exe"), b"x").unwrap();
         fs::write(kit.join("graphics_cache.dll"), b"x").unwrap();
         Self { root, kit, logs, temp }
      }

      fn write_log(&self, name: &str, text: &str) -> PathBuf {
         let path = self.logs.join(name);
         fs::write(&path, text).unwrap();
         path
      }

      fn log_dirs(&self) -> Vec<PathBuf> {
         vec![self.logs.clone()]
      }

      fn inputs<'a>(&'a self, log_dirs: &'a [PathBuf]) -> Inputs<'a> {
         Inputs {
            kit_dir: Some(&self.kit),
            log_dirs,
            temp_dir: &self.temp,
            elevated: true,
            roblox_running: true,
            roblox_pid: Some(4321),
            injector_running: true,
            overlay_running: true,
            bridge_live: true,
            offsets_outdated: false,
            offsets_installed: true,
         }
      }

      fn armed_logs(&self) {
         self.write_log(
            "depth-supervisor.log",
            "supervisor: started\n\
             supervisor: client pid 4321\n\
             supervisor: arming depth for pid 4321\n\
             supervisor: armed pid 4321\n",
         );
         self.write_log("depth-4321.log", "host mapdisguised elapsed=10ms status=exit status: 0\n");
      }

      fn arm_failed_log(&self, error: &str) {
         self.write_log(
            "depth-supervisor.log",
            &format!(
               "supervisor: started\n\
                supervisor: client pid 4321\n\
                supervisor: arming depth for pid 4321\n\
                supervisor: arm failed: {error}; retrying in 5s\n"
            ),
         );
      }

      fn overlay_log(&self, text: &str) {
         self.write_log("overlay-1.log", text);
      }
   }

   impl Drop for Scratch {
      fn drop(&mut self) {
         let _ = fs::remove_dir_all(&self.root);
      }
   }

   fn diagnose_with(scratch: &Scratch, edit: impl FnOnce(&mut Inputs<'_>)) -> DepthDiagnosis {
      let dirs = scratch.log_dirs();
      let mut input = scratch.inputs(&dirs);
      edit(&mut input);
      diagnose(&input)
   }

   #[test]
   fn missing_kit_files_are_named() {
      let scratch = Scratch::new("kit-missing");
      fs::remove_file(scratch.kit.join("prismshade-injector.exe")).unwrap();
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "kit_incomplete");
      assert_eq!(d.state, "error");
      assert!(d.what.contains("prismshade-injector.exe"), "{}", d.what);
      assert!(!d.what.contains("graphics_cache.dll"));
      assert!(d.self_fix.as_deref().unwrap_or("").contains("re-extract"));
      assert!(d.report.as_deref().unwrap_or("").contains("prismshade-injector.exe"));

      let scratch = Scratch::new("kit-missing-stub");
      fs::remove_file(scratch.kit.join("graphics_cache.dll")).unwrap();
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "kit_incomplete");
      assert!(d.what.contains("graphics_cache.dll"), "{}", d.what);
      assert!(d.self_fix.as_deref().unwrap_or("").to_lowercase().contains("antivirus"));
   }

   #[test]
   fn not_elevated_explains_admin_steps_and_quotes_log() {
      let scratch = Scratch::new("not-elevated");
      scratch.write_log(
         "depth-supervisor.log",
         "supervisor: started\nsupervisor: arm failed: could not start prismshade-injector.exe: The requested operation requires elevation. (os error 740) (the depth host needs administrator; the launcher must run elevated); retrying in 5s\n",
      );
      let d = diagnose_with(&scratch, |input| input.elevated = false);
      assert_eq!(d.code, "not_elevated");
      assert_eq!(d.state, "error");
      assert!(d.what.contains("740"), "{}", d.what);
      let fix = d.self_fix.as_deref().unwrap_or("");
      assert!(fix.contains("Run as administrator"), "{fix}");
      assert!(fix.contains("same Windows account"), "{fix}");
      assert!(d.report.as_deref().unwrap_or("").contains("740"));
      assert!(d.evidence.iter().any(|line| line.contains("740")));
   }

   #[test]
   fn outdated_offsets_asks_for_update_offsets() {
      let scratch = Scratch::new("offsets-outdated");
      let d = diagnose_with(&scratch, |input| input.offsets_outdated = true);
      assert_eq!(d.code, "offsets_outdated");
      assert_eq!(d.state, "warning");
      assert!(d.self_fix.as_deref().unwrap_or("").contains("Update offsets"));
   }

   #[test]
   fn unsupported_or_missing_client_has_report_and_no_self_fix() {
      let scratch = Scratch::new("client-unsupported");
      let d = diagnose_with(&scratch, |input| input.offsets_installed = false);
      assert_eq!(d.code, "offsets_client_unsupported");
      assert_eq!(d.state, "error");
      assert!(d.self_fix.is_none());
      assert!(d.report.as_deref().unwrap_or("").contains("64-bit"));
   }

   #[test]
   fn no_roblox_is_idle_not_an_error() {
      let scratch = Scratch::new("idle");
      let d = diagnose_with(&scratch, |input| {
         input.roblox_running = false;
         input.roblox_pid = None;
      });
      assert_eq!(d.code, "roblox_not_running");
      assert_eq!(d.state, "idle");
      assert!(d.self_fix.as_deref().unwrap_or("").contains("press Start"));
   }

   #[test]
   fn roblox_running_without_controller_asks_to_start_session() {
      let scratch = Scratch::new("session-not-started");
      let d = diagnose_with(&scratch, |input| {
         input.injector_running = false;
         input.overlay_running = false;
      });
      assert_eq!(d.code, "session_not_started");
      assert_eq!(d.state, "info");
      assert!(d.self_fix.as_deref().unwrap_or("").contains("Press Start"));
      assert!(d.what.contains("4321"));
   }

   #[test]
   fn supervisor_without_started_line_is_reported() {
      let scratch = Scratch::new("supervisor-missing");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "supervisor_not_started");
      assert_eq!(d.state, "error");
      assert!(d.self_fix.as_deref().unwrap_or("").contains("administrator"));
      assert!(d.report.is_some());
   }

   #[test]
   fn sealed_plog_beside_supervisor_log_does_not_mask_started_supervisor() {
      let scratch = Scratch::new("supervisor-with-plog");
      scratch.armed_logs();
      scratch.overlay_log("DEPTHSTATUS value=4 validated=1 shared=1\n");
      scratch.write_log("depth-supervisor.plog", "PSL2\x00\x01encrypted-supervisor");
      scratch.write_log("overlay-9999.plog", "PSL2\x00\x01encrypted-overlay");
      let d = diagnose_with(&scratch, |_| {});
      assert_ne!(d.code, "supervisor_not_started");
      assert_eq!(d.state, "ok");
   }

   #[test]
   fn arm_failed_os_error_740_is_elevation_failure() {
      let scratch = Scratch::new("arm-740");
      scratch.arm_failed_log(
         "could not start prismshade-injector.exe: The requested operation requires elevation. (os error 740) (the depth host needs administrator; the launcher must run elevated)",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "not_elevated");
      assert!(d.what.contains("740"), "{}", d.what);
      assert!(d.self_fix.as_deref().unwrap_or("").contains("Run as administrator"));
      assert!(d.report.as_deref().unwrap_or("").contains("elevation"));
   }

   #[test]
   fn arm_failed_access_denied_is_specific() {
      let scratch = Scratch::new("arm-access-denied");
      scratch.arm_failed_log("could not start prismshade-injector.exe: Access is denied. (os error 5)");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "arm_access_denied");
      assert!(d.what.contains("Access is denied") || d.what.contains("access"));
      assert!(d.self_fix.as_deref().unwrap_or("").to_lowercase().contains("antivirus"));
   }

   #[test]
   fn mapdisguised_failure_inspects_host_log_access_denied() {
      let scratch = Scratch::new("map-access-denied");
      scratch.arm_failed_log("mapdisguised failed (exit code: 1) for pid 4321");
      scratch.write_log(
         "depth-4321.log",
         "TARGET path=C:\\Program Files\\Roblox\\RobloxPlayerBeta.exe\nTARGET query-denied error=5\nmapdisguised failed\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "map_failed");
      assert_eq!(d.state, "error");
      assert!(d.what.contains("query-denied error=5"), "{}", d.what);
      let report = d.report.as_deref().unwrap_or("");
      assert!(report.contains("TARGET query-denied error=5"), "{report}");
      assert!(d.self_fix.as_deref().unwrap_or("").to_lowercase().contains("antivirus"));
      assert!(d.evidence.iter().any(|line| line.contains("query-denied error=5")));
   }

   #[test]
   fn detection_guard_reports_the_exact_message() {
      let scratch = Scratch::new("detection-guard");
      scratch.arm_failed_log(crate::depth::DETECTION_MESSAGE);
      scratch.write_log(
         "depth-4321.log",
         "DETECTED disguised widest=0xa000 floor=0xa000 rva=0x1000\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "detection_guard");
      assert_eq!(d.state, "error");
      assert_eq!(d.what, crate::depth::DETECTION_MESSAGE);
      assert!(d.report.as_deref().unwrap_or("").contains("0xA000"));
   }

   #[test]
   fn mapdisguised_generic_failure_has_av_steps_and_host_line() {
      let scratch = Scratch::new("map-generic");
      scratch.arm_failed_log("mapdisguised failed (exit code: 1) for pid 4321");
      scratch.write_log("depth-4321.log", "MANUALMAP map failed status=0xc0000005\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "map_failed");
      assert!(d.report.as_deref().unwrap_or("").contains("MANUALMAP map failed status=0xc0000005"));
      assert!(d.self_fix.as_deref().unwrap_or("").to_lowercase().contains("windows security"));
   }

   #[test]
   fn patchom_failure_reports_patch_lines_and_update_offsets() {
      let scratch = Scratch::new("patch-failed");
      scratch.arm_failed_log("patchom 33 failed (exit code: 1) for pid 4321");
      scratch.write_log("depth-4321.log", "patchom=0 slot=33\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "patch_failed");
      assert_eq!(d.state, "error");
      assert!(d.self_fix.as_deref().unwrap_or("").contains("Update offsets"));
      let report = d.report.as_deref().unwrap_or("");
      assert!(report.contains("patchom=0 slot=33"), "{report}");
      assert!(report.contains("patchom 33 failed"), "{report}");
   }

   #[test]
   fn arm_timeout_reports_hung_host() {
      let scratch = Scratch::new("arm-timeout");
      scratch.arm_failed_log("prismshade-injector.exe mapdisguised: timed out after 120s");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "arm_timeout");
      assert!(d.what.contains("120s"), "{}", d.what);
      assert!(d.report.as_deref().unwrap_or("").contains("timeout") || d.report.as_deref().unwrap_or("").contains("timed out"));
      assert!(d.self_fix.as_deref().unwrap_or("").to_lowercase().contains("exclusions"));
   }

   #[test]
   fn client_architecture_mismatch_needs_developer() {
      let scratch = Scratch::new("arch");
      scratch.arm_failed_log("mapdisguised failed (exit code: 1) for pid 4321");
      scratch.write_log("depth-4321.log", "map failed: unsupported architecture x86 client\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "client_architecture");
      assert!(d.self_fix.is_none());
      assert!(d.what.contains("architecture"));
   }

   #[test]
   fn supervisor_no_client_despite_roblox_explains_standard_client() {
      let scratch = Scratch::new("no-client");
      scratch.write_log(
         "depth-supervisor.log",
         "supervisor: started\nsupervisor: no client\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "client_not_recognized");
      assert!(d.what.contains("no client"), "{}", d.what);
      assert!(d.what.contains("standard 64-bit RobloxPlayerBeta"));
      assert!(d.self_fix.as_deref().unwrap_or("").contains("standard 64-bit"));
      assert!(d.report.is_some());
   }

   #[test]
   fn still_arming_is_info_pending() {
      let scratch = Scratch::new("arming");
      scratch.write_log(
         "depth-supervisor.log",
         "supervisor: started\nsupervisor: client pid 4321\nsupervisor: arming depth for pid 4321\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "arming");
      assert_eq!(d.state, "info");
      assert!(d.self_fix.as_deref().unwrap_or("").contains("Wait a few seconds"));
   }

   #[test]
   fn armed_for_other_pid_explains_extra_roblox() {
      let scratch = Scratch::new("wrong-pid");
      scratch.write_log(
         "depth-supervisor.log",
         "supervisor: started\nsupervisor: client pid 4321\nsupervisor: arming depth for pid 4321\nsupervisor: armed pid 9999\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "wrong_client");
      assert!(d.what.contains("9999") && d.what.contains("4321"), "{}", d.what);
      assert!(d.self_fix.as_deref().unwrap_or("").contains("Task Manager"));
   }

   #[test]
   fn armed_but_missing_bridge_names_temp_path() {
      let scratch = Scratch::new("bridge-missing");
      scratch.armed_logs();
      let d = diagnose_with(&scratch, |input| input.bridge_live = false);
      assert_eq!(d.code, "bridge_missing");
      assert!(d.what.contains("prismshade-bridge-4321.txt"), "{}", d.what);
      assert!(d.what.contains("missing"));
      let report = d.report.as_deref().unwrap_or("");
      assert!(report.contains("prismshade-bridge-4321.txt"), "{report}");
      assert!(d.self_fix.as_deref().unwrap_or("").contains("Temp"));
   }

   #[test]
   fn controller_running_without_overlay_asks_to_open_overlay() {
      let scratch = Scratch::new("overlay-missing");
      scratch.armed_logs();
      let d = diagnose_with(&scratch, |input| input.overlay_running = false);
      assert_eq!(d.code, "overlay_not_running");
      assert_eq!(d.state, "warning");
      assert!(d.self_fix.as_deref().unwrap_or("").contains("Open overlay"));
      assert!(d.report.is_some());
   }

   #[test]
   fn bridge_fallback_is_d3d12_graphics_failure() {
      let scratch = Scratch::new("bridge-fallback");
      scratch.armed_logs();
      scratch.overlay_log("BRIDGE fallback=d3d11 error=CreateSwapChainForHwnd failed\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "bridge_fallback");
      let report = d.report.as_deref().unwrap_or("");
      assert!(report.contains("BRIDGE fallback=d3d11 error=CreateSwapChainForHwnd failed"), "{report}");
      let fix = d.self_fix.as_deref().unwrap_or("");
      assert!(fix.contains("GPU driver") && fix.contains("Direct3D 12"), "{fix}");
   }

   #[test]
   fn rejected_shared_depth_decodes_hresult_and_mentions_same_gpu() {
      let scratch = Scratch::new("source-rejected");
      scratch.armed_logs();
      scratch.overlay_log(
         "DEPTH source=rejected handle=1234 size=1920x1080 error=0x80070005\nDEPTHSTATUS value=1 validated=0 shared=0\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "depth_source_rejected");
      assert!(d.what.contains("0x80070005"), "{}", d.what);
      assert!(d.what.contains("access denied"), "{}", d.what);
      let fix = d.self_fix.as_deref().unwrap_or("");
      assert!(fix.contains("same GPU"), "{fix}");
      assert!(fix.contains("Graphics"), "{fix}");
      assert!(d.report.as_deref().unwrap_or("").contains("DEPTH source=rejected"));
   }

   #[test]
   fn depth_none_means_no_shared_depth_reaching_overlay() {
      let scratch = Scratch::new("depth-none");
      scratch.armed_logs();
      scratch.overlay_log(
         "DEPTH none: no shared client surface after 4s; depth-reading effects will not run. The client must be Direct3D 11 and its shared handle must open on this adapter.\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "no_shared_depth");
      assert!(d.what.contains("no shared client surface"), "{}", d.what);
      assert!(d.report.as_deref().unwrap_or("").contains("DEPTH none:"));
      assert!(d.self_fix.as_deref().unwrap_or("").contains("same GPU"));
   }

   #[test]
   fn depthstatus_value_one_is_no_shared_depth() {
      let scratch = Scratch::new("depthstatus-1");
      scratch.armed_logs();
      scratch.overlay_log("DEPTHSTATUS value=1 validated=0 shared=0\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "no_shared_depth");
      assert!(d.what.contains("value=1"), "{}", d.what);
      assert!(d.evidence.iter().any(|line| line.contains("DEPTHSTATUS value=1")));
   }

   #[test]
   fn overlay_log_with_no_depth_lines_is_no_shared_depth() {
      let scratch = Scratch::new("no-depth-lines");
      scratch.armed_logs();
      scratch.overlay_log("WINDOW t=100ms state=ready input=click-through bounds=0,0,100,100\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "no_shared_depth");
      assert!(d.what.contains("no depth status"), "{}", d.what);
   }

   #[test]
   fn no_depth_candidate_explains_menu_or_loading_scene() {
      let scratch = Scratch::new("no-candidate");
      scratch.armed_logs();
      scratch.overlay_log(
         "DEPTH status=1 reason=No depth candidate in observed draws frame=10 colour-frame=10 size=1920x1080 uploaded=0 validated=0 shared=0 age=20ms\nDEPTHSTATUS value=1 validated=0 shared=0\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "no_depth_candidate");
      assert!(d.what.contains("menu") || d.what.contains("loading"));
      assert!(d.report.as_deref().unwrap_or("").contains("No depth candidate in observed draws"));
      assert!(d.self_fix.as_deref().unwrap_or("").contains("3D experience"));
   }

   #[test]
   fn unsupported_format_reports_reason_and_suggests_lower_quality() {
      let scratch = Scratch::new("format");
      scratch.armed_logs();
      scratch.overlay_log(
         "DEPTH status=3 reason=Depth format or dimensions unsupported frame=10 colour-frame=10 size=1920x1080 uploaded=0 validated=0 shared=0 age=20ms\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "depth_format_unsupported");
      let fix = d.self_fix.as_deref().unwrap_or("");
      assert!(fix.contains("Graphics Quality") && fix.contains("MSAA"), "{fix}");
      let report = d.report.as_deref().unwrap_or("");
      assert!(report.contains("Depth format or dimensions unsupported"), "{report}");
   }

   #[test]
   fn msaa_and_readback_failures_have_specific_messages() {
      let cases = [
         ("MSAA depth requires a validated resolve", "msaa_depth_requires_resolve"),
         ("Depth readback failed", "depth_readback_failed"),
         ("Capture stopped", "depth_capture_stopped"),
         ("GPU readback pending", "depth_readback_pending"),
      ];
      for (reason, code) in cases {
         let scratch = Scratch::new(code);
         scratch.armed_logs();
         scratch.overlay_log(&format!(
            "DEPTH status=2 reason={reason} frame=10 colour-frame=10 size=1920x1080 uploaded=1 validated=0 shared=0 age=20ms\n"
         ));
         let d = diagnose_with(&scratch, |_| {});
         assert_eq!(d.code, code, "reason {reason}: {}", d.what);
         assert!(d.what.to_lowercase().contains("depth") || d.what.contains("MSAA"), "{}", d.what);
         assert!(d.self_fix.is_some());
      }
   }

   #[test]
   fn validated_shared_depth_is_working() {
      let scratch = Scratch::new("working");
      scratch.armed_logs();
      scratch.overlay_log(
         "DEPTH source=shared handle=99 size=1920x1080 error=0x00000000\n\
          DEPTH status=7 reason=Scene depth available frame=1 colour-frame=2 size=1920x1080 uploaded=1 validated=1 shared=1 age=12ms\n\
          DEPTHSTATUS value=4 validated=1 shared=1\n",
      );
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.state, "ok");
      assert_eq!(d.code, "working");
      assert_eq!(d.title, "Scene depth is working");
      assert!(d.self_fix.is_none());
      assert!(d.report.is_none());
      assert!(d.evidence.iter().any(|line| line.contains("DEPTHSTATUS value=4")));
   }

   #[test]
   fn preview_and_candidate_statuses_are_distinct() {
      let scratch = Scratch::new("preview");
      scratch.armed_logs();
      scratch.overlay_log("DEPTHSTATUS value=3 validated=0 shared=0\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "depth_preview");
      assert_eq!(d.state, "info");

      let scratch = Scratch::new("candidate");
      scratch.armed_logs();
      scratch.overlay_log("DEPTHSTATUS value=2 validated=0 shared=0\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "external_depth_candidate");
      assert_eq!(d.state, "warning");
      assert!(d.what.contains("candidate") || d.what.contains("reconstructed"));
   }

   #[test]
   fn underui_size_mismatch_names_both_sizes() {
      let scratch = Scratch::new("underui-mismatch");
      scratch.armed_logs();
      scratch.overlay_log("UNDERUI scene size mismatch request=1280x720 swap=1920x1080\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "underui_size_mismatch");
      assert_eq!(d.state, "warning");
      assert!(d.what.contains("1280x720") && d.what.contains("1920x1080"), "{}", d.what);
      assert!(d.self_fix.as_deref().unwrap_or("").contains("same size"));
      assert!(d.report.as_deref().unwrap_or("").contains("request=1280x720 swap=1920x1080"));
   }

   #[test]
   fn overlay_running_without_log_is_reported() {
      let scratch = Scratch::new("overlay-no-log");
      scratch.armed_logs();
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "overlay_log_missing");
      assert_eq!(d.state, "error");
      assert!(d.report.is_some());
      assert!(d.self_fix.as_deref().unwrap_or("").contains("antivirus"));
   }

   #[test]
   fn overlay_init_and_present_errors_decode_hresult() {
      let scratch = Scratch::new("overlay-init");
      scratch.armed_logs();
      scratch.overlay_log("ERROR D3D11 overlay initialization HRESULT=0x887a0004\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "overlay_init_failed");
      assert!(d.what.contains("0x887a0004"), "{}", d.what);
      assert!(d.what.contains("UNSUPPORTED"), "{}", d.what);
      assert!(d.report.as_deref().unwrap_or("").contains("ERROR D3D11 overlay initialization HRESULT=0x887a0004"));

      let scratch = Scratch::new("overlay-present");
      scratch.armed_logs();
      scratch.overlay_log("ERROR draw/presentation HRESULT=0x887a0005\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "overlay_present_failed");
      assert!(d.what.contains("DEVICE_REMOVED"), "{}", d.what);
      assert!(d.report.as_deref().unwrap_or("").contains("ERROR draw/presentation"));
   }

   #[test]
   fn unknown_fallback_has_paths_and_self_fix() {
      let scratch = Scratch::new("unknown");
      scratch.armed_logs();
      scratch.overlay_log("DEPTHSTATUS value=0 validated=0 shared=0\n");
      let d = diagnose_with(&scratch, |_| {});
      assert_eq!(d.code, "unknown");
      assert_eq!(d.state, "error");
      assert!(d.what.contains("Depth is not confirmed and logs didn't match a known cause"));
      let fix = d.self_fix.as_deref().unwrap_or("");
      assert!(fix.contains("Copy the logs from Diagnostics"));
      assert!(fix.contains("administrator"));
      let report = d.report.as_deref().unwrap_or("");
      assert!(report.contains("Supervisor log:"), "{report}");
      assert!(report.contains("Overlay log:"), "{report}");
      assert!(d.evidence.iter().any(|line| line.contains("DEPTHSTATUS value=0")));
   }

   #[test]
   fn newest_log_across_log_dirs_wins() {
      let scratch = Scratch::new("newest-across");
      scratch.armed_logs();
      let fallback_logs = scratch.root.join("localappdata-logs");
      fs::create_dir_all(&fallback_logs).unwrap();
      // Ensure the second file has a newer timestamp than the first.
      let first = scratch.logs.join("overlay-1.log");
      fs::write(&first, "DEPTHSTATUS value=4 validated=1 shared=1\n").unwrap();
      std::thread::sleep(std::time::Duration::from_millis(30));
      fs::write(
         fallback_logs.join("overlay-2.log"),
         "ERROR D3D11 overlay initialization HRESULT=0x887a0004\n",
      )
      .unwrap();
      let dirs = vec![scratch.logs.clone(), fallback_logs];
      let input = scratch.inputs(&dirs);
      let d = diagnose(&input);
      assert_eq!(d.code, "overlay_init_failed");
   }

   #[test]
   fn hresult_decoder_covers_common_codes() {
      assert!(decode_hresult("0x80070005").contains("E_ACCESSDENIED"));
      assert!(decode_hresult("0x80070057").contains("E_INVALIDARG"));
      assert!(decode_hresult("0x887a0005").contains("DEVICE_REMOVED"));
      assert!(decode_hresult("0x887a0004").contains("UNSUPPORTED"));
      assert!(decode_hresult("0x80004005").contains("E_FAIL"));
      assert!(decode_hresult("0xdeadbeef").contains("unrecognized"));
   }
}
