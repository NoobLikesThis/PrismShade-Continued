import { RiFileCopyLine, RiFolderOpenLine } from "@remixicon/react";
import { useEffect, useRef, useState } from "react";

import { windowIsActive } from "../appearance";

import {
   chooseKitFolder,
   openOverlay,
   openPlace,
   readLog,
   readOverlayLog,
   setKitDir,
   startSession,
   type DepthDiagnosis,
   type KitStatus,
   type OffsetsStatus,
   type Place,
   type RobloxStatus,
   type SessionStatus,
} from "../api";
import { SetupList } from "../components/SetupList";
import { stepsFor, type Action } from "../status";

interface DiagnosticsProps {
   kit: KitStatus;
   roblox: RobloxStatus | null;
   session: SessionStatus;
   depth: DepthDiagnosis;
   offsets: OffsetsStatus | null;
   statusError?: string | null;
   onRefresh: () => void;
   onKitChanged: () => void;
}

const POLL_MS = 2000;
const LINES = 200;

type LineKind = "plain" | "status" | "bad" | "dim";

interface ParsedLine {
   text: string;
   kind: LineKind;
   raw: string;
}

// Pull a named key=value from a log line, e.g. kv("HRESULT=0x1234 foo=bar", "HRESULT") → "0x1234"
function kv(line: string, key: string): string {
   const match = new RegExp(`${key}=(\\S+)`).exec(line);
   return match?.[1] ?? "";
}

export function parseOverlayLine(raw: string): ParsedLine {
   const line = raw.trim();

   if (line.startsWith("CRASH ")) {
      const exc = kv(line, "exception");
      const addr = kv(line, "address");
      const detail = kv(line, "detail");
      const target = kv(line, "target_address");
      if (exc) {
         const code = Number(exc) >>> 0;
         let name = `exception 0x${code.toString(16).toUpperCase().padStart(8, "0")}`;
         if (code === 0xc0000005) name = "access violation (0xC0000005)";
         else if (code === 0xc000001d) name = "illegal instruction (0xC000001D)";
         else if (code === 0xc0000096) name = "privileged instruction (0xC0000096)";
         else if (code === 0xc00000fd) name = "stack overflow (0xC00000FD)";
         const module = kv(line, "module");
         const offset = kv(line, "offset");
         const where = module && module !== "unknown" && offset
            ? ` in ${module}+${offset}${addr ? ` (${addr})` : ""}`
            : addr ? ` at ${addr}` : "";
         const op = detail && target ? ` (${detail} of ${target})` : "";
         return { text: `CRASH: ${name}${where}${op}`, kind: "bad", raw };
      }
      return { text: raw, kind: "bad", raw };
   }

   if (line.startsWith("ERROR ")) {
      const rest = line.slice(6);
      let text = rest;
      if (rest.startsWith("command line parsing")) text = `Failed to parse launch arguments (error ${kv(rest, "error")})`;
      else if (rest.startsWith("invalid launch")) text = "Invalid launch arguments";
      else if (rest.startsWith("CreateWindowEx")) text = `Failed to create overlay window (error ${kv(rest, "error")})`;
      else if (rest.startsWith("target identity")) text = `Failed to open Roblox process (error ${kv(rest, "error")})`;
      else if (rest.startsWith("control worker start")) text = `Failed to start controller thread (error ${kv(rest, "error")})`;
      else if (rest.startsWith("layered window configuration")) text = "Failed to configure transparent window";
      else if (rest.startsWith("feed startup")) text = `Failed to start frame feed (error ${kv(rest, "error")})`;
      else if (rest.startsWith("feed worker failure")) text = `Frame feed worker crashed (code ${kv(rest, "code")})`;
      else if (rest.startsWith("D3D11 overlay initialization")) text = `Direct3D 11 init failed — ${kv(rest, "HRESULT")}`;
      else if (rest.startsWith("draw/presentation")) text = `Render/present failed — ${kv(rest, "HRESULT")}`;
      else if (rest.startsWith("window alignment")) text = `Failed to align overlay window (error ${kv(rest, "error")})`;
      else if (rest.startsWith("swapchain resize")) text = `Failed to resize swapchain — ${kv(rest, "HRESULT")}`;
      else if (rest.startsWith("control worker exception:")) text = `Controller exception: ${rest.slice("control worker exception:".length).trim()}`;
      else if (rest.startsWith("control worker unknown exception")) text = "Unknown controller exception (crash)";
      else if (rest.startsWith("controller unavailable")) text = `Controller unavailable (error ${kv(rest, "error")})`;
      else if (rest.startsWith("COLOR import failed")) text = `Color frame import failed — ${kv(rest, "HRESULT")}`;
      return { text, kind: "bad", raw };
   }

   if (line.startsWith("START mode=")) {
      const mode = kv(line, "mode");
      const pid = kv(line, "target");
      if (mode === "manual" && pid === "0") return { text: "Overlay started, waiting for the prepared Roblox session", kind: "status", raw };
      if (mode === "game" || mode === "manual") return { text: `Overlay started, targeting Roblox (PID ${pid})`, kind: "status", raw };
      if (mode === "setup" || mode === "capture-check") return { text: "Overlay started in preview/check mode", kind: "status", raw };
      if (mode === "check") return { text: "Overlay started in compatibility check mode", kind: "status", raw };
      return { text: `Overlay started (mode: ${mode})`, kind: "status", raw };
   }

   if (line.startsWith("START backend=")) {
      const fq = kv(line, "frame-queue");
      return { text: `Direct3D 11 initialized (frame queue: ${fq === "1" ? "low-latency" : "default"})`, kind: "status", raw };
   }

   if (line.startsWith("TARGET pid=")) {
      return { text: `Attached to Roblox (PID ${kv(line, "pid")})`, kind: "status", raw };
   }

   if (line.startsWith("CAPTURE mode=")) {
      const supported = kv(line, "supported");
      const hr = kv(line, "HRESULT");
      if (supported === "1") return { text: "Window capture supported on this Windows", kind: "status", raw };
      return { text: `Window capture not supported on this Windows — ${hr}`, kind: "bad", raw };
   }

   if (line.startsWith("CAPTURE started")) {
      const backend = kv(line, "backend");
      const name = backend === "wgc" ? "WGC (Windows Graphics Capture)" : backend === "bitblt" ? "BitBlt (legacy)" : backend;
      return { text: `Capture started — ${name}`, kind: "status", raw };
   }

   if (line.startsWith("CAPTURE start failed")) {
      return { text: `Capture failed to start — ${kv(line, "HRESULT")}`, kind: "bad", raw };
   }

   if (line.startsWith("CAPTURE stopped:")) {
      return { text: "Capture stopped: Roblox window changed", kind: "plain", raw };
   }

   if (line.startsWith("CAPTURE")) {
      return { text: raw, kind: "dim", raw };
   }

   if (line.startsWith("PIPE ")) {
      const colorErr = kv(line, "color-error");
      const depthErr = kv(line, "depth-error");
      if (colorErr === "0" && depthErr === "0") return { text: "Connected to Roblox frame pipe", kind: "status", raw };
      const parts: string[] = [];
      if (colorErr !== "0") parts.push(`color: ${colorErr}`);
      if (depthErr !== "0") parts.push(`depth: ${depthErr}`);
      return { text: `Frame pipe disconnected (${parts.join(", ")})`, kind: "bad", raw };
   }

   if (line.startsWith("WINDOW ")) {
      if (line.includes("reason=waiting-for-color")) return { text: "Waiting for first frame from Roblox", kind: "plain", raw };
      const state = kv(line, "state");
      if (state === "shown") return { text: "Overlay window is visible", kind: "status", raw };
      if (state === "hidden") return { text: "Overlay window is hidden", kind: "plain", raw };
      return { text: raw, kind: "dim", raw };
   }

   if (line.startsWith("STOP ")) {
      const rest = line.slice(5);
      if (rest.startsWith("controller exited")) return { text: "Session stopped by controller", kind: "plain", raw };
      return { text: "Session stopped", kind: "plain", raw };
   }

   if (line.startsWith("STATUS ")) {
      return { text: line.slice(7), kind: "status", raw };
   }

   if (line.startsWith("CONTROL disconnected")) {
      return { text: `Controller disconnected (error ${kv(line, "error")})`, kind: "bad", raw };
   }

   // Noise: suppress with dim
   if (
      line.startsWith("ACTIVATE ")
      || line.startsWith("FOCUS ")
      || line.startsWith("PACING ")
      || line.startsWith("DEPTH ")
      || line.startsWith("INPUT ")
      || line.startsWith("FOREGROUND ")
   ) {
      return { text: raw, kind: "dim", raw };
   }

   return { text: raw, kind: "plain", raw };
}

export function parseInjectorLine(raw: string): ParsedLine {
   const line = raw.trim();

   if (line.startsWith("STATUS ")) {
      const msg = line.slice(7);
      return { text: msg, kind: msg.startsWith("Failed") ? "bad" : "status", raw };
   }

   if (line.startsWith("ERROR ")) return { text: line.slice(6), kind: "bad", raw };

   if (line.startsWith("TARGET selected pid=")) {
      return { text: `Selected Roblox process (PID ${kv(line, "pid")})`, kind: "status", raw };
   }

   if (line.startsWith("TARGET exited")) {
      const exitCode = kv(line, "exit-code");
      const numeric = Number(exitCode);
      const code = Number.isFinite(numeric) ? numeric >>> 0 : NaN;
      const hex = Number.isFinite(code) ? code.toString(16).toUpperCase().padStart(8, "0") : "????????";
      return { text: `Roblox exited (code 0x${hex})`, kind: "plain", raw };
   }

   if (line.startsWith("OVERLAY exited")) {
      const exitCode = kv(line, "exit-code");
      const numeric = Number(exitCode);
      const code = Number.isFinite(numeric) ? numeric >>> 0 : NaN;
      const hex = Number.isFinite(code) ? code.toString(16).toUpperCase().padStart(8, "0") : "????????";
      const pid = kv(line, "renderer");
      let text = `Overlay (PID ${pid}) exited with code 0x${hex}`;
      if (code === 0xc0000005) text = `Overlay crashed: access violation (0xC0000005) — check overlay log`;
      else if (code === 0xc000001d) text = `Overlay crashed: illegal instruction (0xC000001D)`;
      else if (code === 0xc0000096) text = `Overlay crashed: privileged instruction (0xC0000096)`;
      else if (code === 0xc00000fd) text = `Overlay crashed: stack overflow (0xC00000FD)`;
      else if (code === 1) text = `Overlay exited with error — check overlay log`;
      else if (code === 0) text = `Overlay exited cleanly (PID ${pid})`;
      return { text, kind: code === 0 ? "plain" : "bad", raw };
   }

   if (line.startsWith("OVERLAY started")) {
      return { text: `Overlay launched (PID ${kv(line, "pid")}, targeting Roblox PID ${kv(line, "target")})`, kind: "status", raw };
   }

   if (line.startsWith("CAPTURE ready")) {
      return { text: `Capture ready for Roblox PID ${kv(line, "target")}`, kind: "status", raw };
   }

   if (line.startsWith("LOAD ")) return { text: raw, kind: "dim", raw };

   return { text: raw, kind: "plain", raw };
}

export function parseOverlayLines(lines: string[]): ParsedLine[] {
   const parsed: ParsedLine[] = [];
   for (let index = 0; index < lines.length; index += 1) {
      let raw = lines[index];
      // The native handler writes one exception followed by its memory access.
      // Keep them together so the banner retains both the cause and operation.
      if (raw.trim().startsWith("CRASH exception=") && lines[index + 1]?.trim().startsWith("CRASH detail=")) {
         raw += `\n${lines[++index]}`;
      }
      parsed.push(parseOverlayLine(raw));
   }
   return parsed;
}

export function topError(parsed: ParsedLine[]): string | null {
   const last = [...parsed].reverse().find((p) => p.kind === "bad");
   return last?.text ?? null;
}

// A fresh install has no logs until a session runs once; those are not errors.
function isExpectedLogAbsent(reason: unknown): boolean {
   const text = String(reason);
   return text.includes("no injector log yet") || text.includes("no overlay log yet") || text.includes("Choose the kit folder first.");
}

export function Diagnostics({ kit, roblox, session, depth, offsets, statusError = null, onRefresh, onKitChanged }: DiagnosticsProps) {
   const [lines, setLines] = useState<string[]>([]);
   const [overlayLines, setOverlayLines] = useState<string[]>([]);
   const [problem, setProblem] = useState<string | null>(null);
   const [loadError, setLoadError] = useState<string | null>(null);
   const [copied, setCopied] = useState(false);
   const follow = useRef(false);
   const loadSeq = useRef(0);
   const copiedTimer = useRef(0);

   useEffect(() => {
      let current = true;

      const load = () => {
         const request = ++loadSeq.current;
         void Promise.allSettled([readLog(LINES), readOverlayLog(LINES)]).then(([injector, overlay]) => {
            if (!current || request !== loadSeq.current) return;
            setLines(injector.status === "fulfilled" ? injector.value : []);
            setOverlayLines(overlay.status === "fulfilled" ? overlay.value : []);
            const failure =
               [injector, overlay]
                  .filter((result): result is PromiseRejectedResult => result.status === "rejected" && !isExpectedLogAbsent(result.reason))
                  .map((result) => String(result.reason))[0] ?? null;
            setLoadError(failure);
         });
      };

      void load();

      // Backgrounded windows keep their last log lines and resume on focus.
      const tick = () => {
         if (windowIsActive()) void load();
      };
      const timer = window.setInterval(tick, POLL_MS);
      document.addEventListener("visibilitychange", tick);
      window.addEventListener("focus", tick);

      return () => {
         current = false;
         loadSeq.current += 1;
         window.clearInterval(timer);
         document.removeEventListener("visibilitychange", tick);
         window.removeEventListener("focus", tick);
      };
   }, []);

   useEffect(() => () => window.clearTimeout(copiedTimer.current), []);

   // The log lives in the page's scroll pane, so the tail is followed by moving
   // that pane - and only while the reader is already at its bottom.
   useEffect(() => {
      const pane = document.querySelector<HTMLElement>(".main");

      if (pane !== null && follow.current) pane.scrollTop = pane.scrollHeight;
   }, [lines, overlayLines]);

   useEffect(() => {
      const pane = document.querySelector<HTMLElement>(".main");

      if (pane === null) return;

      const track = () => {
         follow.current = pane.scrollHeight - pane.scrollTop - pane.clientHeight < 64;
      };

      track();
      pane.addEventListener("scroll", track, { passive: true });

      return () => pane.removeEventListener("scroll", track);
   }, []);

   async function open(place: Place) {
      try {
         setProblem(null);
         await openPlace(place);
      } catch (failure) {
         setProblem(String(failure));
      }
   }

   async function runSetup(action: Action) {
      try {
         setProblem(null);
         if (action.kind === "chooseKit") {
            const folder = await chooseKitFolder();
            if (folder !== null) {
               await setKitDir(folder);
               onKitChanged();
            }
         } else if (action.kind === "start") {
            const started = await startSession();
            if (!started) setProblem("Offsets are out of date. Update them before starting a session.");
         } else if (action.kind === "openOverlay") {
            await openOverlay();
         }
      } catch (failure) {
         setProblem(String(failure));
      } finally {
         onRefresh();
      }
   }

   async function copy() {
      const depthReport = [
         "--- depth diagnosis ---",
         `state=${depth.state} code=${depth.code}`,
         `title=${depth.title}`,
         `what=${depth.what}`,
         depth.selfFix !== null ? `self_fix=${depth.selfFix}` : null,
         depth.report !== null ? `report=${depth.report}` : null,
         ...depth.evidence.map((line) => `evidence: ${line}`),
      ].filter(Boolean).join("\n");
      const all = [
         depthReport,
         overlayLines.length > 0 ? "--- overlay ---" : null,
         ...overlayLines,
         lines.length > 0 ? "--- injector ---" : null,
         ...lines,
      ].filter(Boolean).join("\n");
      try {
         try {
            await navigator.clipboard.writeText(all);
         } catch {
            // WebView2 can deny the async clipboard API when the window lost focus;
            // the textarea selection path still copies inside the page.
            const area = document.createElement("textarea");
            area.value = all;
            area.setAttribute("readonly", "");
            area.style.position = "fixed";
            area.style.opacity = "0";
            document.body.appendChild(area);
            area.focus();
            area.select();
            const ok = document.execCommand("copy");
            area.remove();
            if (!ok) throw new Error("the clipboard is not available");
         }
         setCopied(true);
         window.clearTimeout(copiedTimer.current);
         copiedTimer.current = window.setTimeout(() => setCopied(false), 1400);
      } catch (failure) {
         setProblem(`Could not copy the log: ${String(failure)}`);
      }
   }

   const parsedOverlay = parseOverlayLines(overlayLines);
   const parsedInjector = lines.map(parseInjectorLine);
   const overlayError = topError(parsedOverlay);
   const injectorError = topError(parsedInjector);

   const reading = session.reading;
   const steps = stepsFor(kit, roblox, session, offsets?.outdated === true);
   const readyCount = steps.filter((step) => step.state === "ok").length;

   return (
      <div className="page-frame diag">
         <header className="page-header">
            <div className="page-header__text">
               <h1 className="page-title">Diagnostics</h1>
               <p className="page-subtitle">Setup checks, live controller and overlay logs, and the folders behind this session.</p>
            </div>
            <div className="page-header__actions">
               <span className={readyCount === steps.length ? "pill pill--good" : "pill"}>
                  {readyCount === steps.length ? "All ready" : `${readyCount} of ${steps.length} ready`}
               </span>
            </div>
         </header>

         <section className="side-card diag__setup" aria-label="Setup status">
            <div className="side-card__head">
               <span className="side-card__title">Setup</span>
               <span className="side-card__meta">
                  {readyCount} of {steps.length} ready
               </span>
            </div>
            <SetupList steps={steps} onAction={(action) => void runSetup(action)} />
         </section>

         <section className="side-card diag__depth" aria-label="Depth health" data-state={depth.state}>
            <div className="side-card__head">
               <span className="side-card__title">Depth health</span>
               <span className="side-card__meta">{depth.state} · {depth.code}</span>
            </div>
            <div className="depth-health__body">
               <strong>{depth.title}</strong>
               <p>{depth.what}</p>
               {depth.selfFix !== null ? (
                  <div className="depth-health__block">
                     <span className="label">How to fix</span>
                     <p>{depth.selfFix}</p>
                  </div>
               ) : null}
               {depth.report !== null ? (
                  <div className="depth-health__block depth-health__block--report">
                     <span className="label">{depth.selfFix === null ? "For the developer" : "If it still fails, send this"}</span>
                     <p>{depth.report}</p>
                  </div>
               ) : null}
               {depth.evidence.length > 0 ? (
                  <details className="depth-health__evidence">
                     <summary>Evidence ({depth.evidence.length})</summary>
                     {depth.evidence.map((line, index) => (
                        <p key={`${index}:${line}`}>{line}</p>
                     ))}
                  </details>
               ) : null}
            </div>
         </section>

         <div className="diag__now">
            <span className="label">Now</span>
            <p className="diag__state">{reading.message ?? (session.running.injector ? "Running" : "Not running")}</p>
         </div>

         <div className="diag__tools">
            <button type="button" className="button" onClick={() => void open("logs")}>
               <RiFolderOpenLine size={14} aria-hidden="true" />
               Logs folder
            </button>
            <button type="button" className="button" onClick={() => void open("kit")}>
               Kit folder
            </button>
            <button type="button" className="button" disabled={lines.length === 0 && overlayLines.length === 0} onClick={() => void copy()}>
               <RiFileCopyLine size={14} aria-hidden="true" />
               {copied ? "Copied" : "Copy log"}
            </button>
         </div>

         {problem !== null ? <p className="banner banner--bad" role="alert">{problem}</p> : null}
         {loadError !== null ? <p className="banner banner--bad" role="alert">Could not read logs: {loadError}</p> : null}
         {statusError !== null ? <p className="banner banner--bad" role="alert">Status check failed: {statusError}</p> : null}
         {overlayError !== null && !session.running.overlay ? (
            <p className="banner banner--bad">Overlay error: {overlayError}</p>
         ) : null}
         {injectorError !== null && !session.running.injector ? (
            <p className="banner banner--bad">Session error: {injectorError}</p>
         ) : null}

         {parsedOverlay.length > 0 ? (
            <div className="log" role="log" aria-label="Overlay log">
               <p className="log__section">overlay</p>
               {parsedOverlay.map((entry, index) => (
                  <p key={`o:${index}:${entry.raw}`} className="log__line" data-kind={entry.kind} title={entry.raw !== entry.text ? entry.raw : undefined}>
                     {entry.text}
                  </p>
               ))}
            </div>
         ) : null}

         <div className="log" role="log" aria-label="Controller log">
            {parsedOverlay.length > 0 ? <p className="log__section">injector</p> : null}
            {parsedInjector.length === 0 && parsedOverlay.length === 0 && problem === null ? <p className="muted">Nothing logged yet.</p> : null}
            {parsedInjector.map((entry, index) => (
               <p key={`${index}:${entry.raw}`} className="log__line" data-kind={entry.kind} title={entry.raw !== entry.text ? entry.raw : undefined}>
                  {entry.text}
               </p>
            ))}
         </div>
      </div>
   );
}
