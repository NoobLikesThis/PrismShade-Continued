import { useCallback, useEffect, useState } from "react";
import { RiDeleteBin6Line, RiFolderOpenLine, RiMovie2Line, RiRefreshLine } from "@remixicon/react";

import { captureDelete, captureOpen, capturePresets, captureRender, captureReveal, captureSetPreset, capturesList, type CaptureEntry } from "../api";

// The Windows take folder, listed. Same shape as the macOS captures page: one row
// per take with what it holds, the preset it is set to, and the actions that are
// safe on someone else's recording - open, reveal, render, delete.
//
// Render runs the kit's own renderer over the take: decode, resample, encode. The
// preset recorded on a row is carried into the render, not executed - ReShade has
// no offline entry point, so a look that lives in a `.ini` needs the game.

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
   const parts = [`${capture.frames} frames`, `${capture.fps} fps`, formatBytes(capture.bytes)];
   if (!capture.hasVideo) parts.push("depth only");
   if (!capture.complete) parts.push("unfinished");
   return parts.join(" · ");
}

export function Captures() {
   const [captures, setCaptures] = useState<CaptureEntry[] | null>(null);
   const [presets, setPresets] = useState<string[]>([]);
   const [problem, setProblem] = useState<string | null>(null);
   const [rendering, setRendering] = useState<string | null>(null);
   // What a render resamples to. 0 keeps the take's own size.
   const [height, setHeight] = useState(0);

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

   const render = useCallback(
      async (capture: CaptureEntry) => {
         setProblem(null);
         setRendering(capture.path);

         try {
            const folder = await captureRender(capture.path, height);
            // Show the result rather than leaving a person to guess where it went:
            // the render lands in `rendered` inside the take's own folder.
            await captureReveal(folder).catch(() => undefined);
            await refresh();
         } catch (failure) {
            setProblem(String(failure));
         } finally {
            setRendering(null);
         }
      },
      [height, refresh],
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
            <div className="captures__tools">
               <label className="captures__height">
                  <span className="muted">Render at</span>
                  <select
                     className="select"
                     value={height}
                     aria-label="Render height"
                     onChange={(event) => setHeight(Number(event.target.value))}
                  >
                     <option value={0}>Take's size</option>
                     <option value={1080}>1080p</option>
                     <option value={1440}>1440p</option>
                     <option value={2160}>2160p</option>
                  </select>
               </label>
               <button type="button" className="button" onClick={() => void refresh()}>
                  <RiRefreshLine size={14} aria-hidden="true" />
                  Refresh
               </button>
            </div>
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
                     <button
                        type="button"
                        className="button"
                        disabled={!capture.hasVideo || rendering !== null}
                        title="Renders the take again into a folder beside it"
                        onClick={() => void render(capture)}
                     >
                        {rendering === capture.path ? "Rendering..." : "Render"}
                     </button>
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
