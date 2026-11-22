import { useCallback, useEffect, useState } from "react";
import { RiDeleteBin6Line, RiFolderOpenLine, RiMovie2Line, RiRefreshLine } from "@remixicon/react";

import { captureDelete, captureOpen, capturePresets, captureReveal, captureSetPreset, capturesList, type CaptureEntry } from "../api";

// The Windows take folder, listed. Same shape as the macOS captures page: one row
// per take with what it holds, and the three actions that are safe on someone
// else's recording - open, reveal, delete.

function formatBytes(bytes: number): string {
   if (bytes < 1024) return `${bytes} B`;
   const units = ["KB", "MB", "GB"];
   let value = bytes / 1024;
   let unit = 0;
   while (value >= 1024 && unit < units.length - 1) {
      value /= 1024;
      unit += 1;
   }
   return `${value.toFixed(value >= 10 ? 0 : 1)} ${units[unit]}`;
}

function caption(capture: CaptureEntry): string {
   const parts = [`${capture.frames} frames`, formatBytes(capture.bytes)];
   if (!capture.hasVideo) parts.push("depth only");
   if (!capture.complete) parts.push("unfinished");
   return parts.join(" · ");
}

export function Captures() {
   const [captures, setCaptures] = useState<CaptureEntry[] | null>(null);
   const [presets, setPresets] = useState<string[]>([]);
   const [problem, setProblem] = useState<string | null>(null);

   const refresh = useCallback(async () => {
      try {
         const [nextCaptures, nextPresets] = await Promise.all([capturesList(), capturePresets()]);
         setCaptures(nextCaptures);
         setPresets(nextPresets);
         setProblem(null);
      } catch (failure) {
         setProblem(String(failure));
      }
   }, []);

   useEffect(() => {
      void refresh();
   }, [refresh]);

   const remove = useCallback(
      async (capture: CaptureEntry) => {
         try {
            await captureDelete(capture.path);
            await refresh();
         } catch (failure) {
            setProblem(String(failure));
         }
      },
      [refresh],
   );

   const choose = useCallback(
      async (capture: CaptureEntry, preset: string) => {
         try {
            await captureSetPreset(capture.path, preset);
            await refresh();
         } catch (failure) {
            setProblem(String(failure));
         }
      },
      [refresh],
   );

   return (
      <div className="page">
         <header className="page__head">
            <div>
               <h1 className="page__title">Captures</h1>
               <p className="page__lede">
                  Takes recorded from the menu's Record switch. Each folder holds colour video and the depth sidecar
                  beside it.
               </p>
            </div>
            <button type="button" className="button" onClick={() => void refresh()}>
               <RiRefreshLine size={14} aria-hidden="true" />
               Refresh
            </button>
         </header>

         {problem !== null ? <p className="prefs__problem">{problem}</p> : null}

         {captures === null ? (
            <p className="muted">Reading the captures folder…</p>
         ) : captures.length === 0 ? (
            <p className="muted">
               No takes yet. Turn on Record in the in-game menu; a folder appears here when you stop.
            </p>
         ) : (
            <div className="captures">
               {captures.map((capture) => (
                  <div className="captures__row" key={capture.path}>
                     <span className="captures__icon" aria-hidden="true">
                        <RiMovie2Line size={18} />
                     </span>
                     <span className="captures__text">
                        <span className="captures__name">{capture.name}</span>
                        <span className="muted">{caption(capture)}</span>
                     </span>
                     <select
                        className="select"
                        aria-label={`Preset for ${capture.name}`}
                        value={capture.preset ?? ""}
                        onChange={(event) => void choose(capture, event.target.value)}
                     >
                        <option value="">No preset</option>
                        {presets.map((name) => (
                           <option key={name} value={name}>
                              {name}
                           </option>
                        ))}
                     </select>
                     <button type="button" className="button" onClick={() => void captureOpen(capture.path)}>
                        Open
                     </button>
                     <button type="button" className="button" onClick={() => void captureReveal(capture.path)}>
                        <RiFolderOpenLine size={14} aria-hidden="true" />
                        Folder
                     </button>
                     <button
                        type="button"
                        className="button button--danger"
                        onClick={() => void remove(capture)}
                        title="Delete this take's folder"
                     >
                        <RiDeleteBin6Line size={14} aria-hidden="true" />
                        Delete
                     </button>
                  </div>
               ))}
            </div>
         )}
      </div>
   );
}
