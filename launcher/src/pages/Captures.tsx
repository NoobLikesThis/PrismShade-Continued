import { useCallback, useEffect, useRef, useState } from "react";
import { RiDeleteBin6Line, RiFilmLine, RiFolderOpenLine, RiMovie2Line, RiPlayFill, RiRefreshLine, RiSparklingLine } from "@remixicon/react";

import { captureDelete, captureOpen, capturePresets, captureRender, captureReveal, captureSetPreset, capturesList, type CaptureEntry } from "../api";
import { Dropdown } from "../components/Dropdown";

// The Windows take folder, listed. One card per take with human-readable
// timestamps, clip duration, preset selector, and clear action hierarchy.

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

function formatDuration(frames: number, fps: number): string | null {
   if (frames <= 0 || fps <= 0) return null;
   const totalSeconds = Math.max(1, Math.round(frames / fps));
   const minutes = Math.floor(totalSeconds / 60);
   const seconds = totalSeconds % 60;
   if (minutes === 0) return `${seconds}s`;
   return `${minutes}m ${String(seconds).padStart(2, "0")}s`;
}

const MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];

function formatTakeTitle(name: string): { primary: string; secondary: string | null } {
   const match = /^take-(\d{4})(\d{2})(\d{2})-(\d{2})(\d{2})(\d{2})$/i.exec(name.trim());
   if (!match) return { primary: name, secondary: null };
   const year = Number(match[1]);
   const month = Number(match[2]) - 1;
   const day = Number(match[3]);
   const hour24 = Number(match[4]);
   const minute = match[5];
   if (month < 0 || month > 11 || day < 1 || day > 31 || hour24 > 23) {
      return { primary: name, secondary: null };
   }
   const period = hour24 >= 12 ? "PM" : "AM";
   const hour12 = hour24 % 12 === 0 ? 12 : hour24 % 12;
   return {
      primary: `${MONTHS[month]} ${day}, ${year} · ${hour12}:${minute} ${period}`,
      secondary: name,
   };
}

function caption(capture: CaptureEntry): string {
   const parts: string[] = [];
   const duration = formatDuration(capture.frames, capture.fps);
   if (duration !== null) parts.push(duration);
   parts.push(`${capture.frames.toLocaleString()} frames`);
   parts.push(`${capture.fps} FPS`);
   parts.push(formatBytes(capture.bytes));
   if (!capture.hasVideo) parts.push("depth only");
   if (!capture.complete) parts.push("unfinished");
   return parts.join(" · ");
}

export function Captures() {
   const [captures, setCaptures] = useState<CaptureEntry[] | null>(null);
   const [presets, setPresets] = useState<string[]>([]);
   const [problem, setProblem] = useState<string | null>(null);
   const [renderedNotice, setRenderedNotice] = useState<{ name: string; folder: string } | null>(null);
   const [rendering, setRendering] = useState<string | null>(null);
   const [deleting, setDeleting] = useState<string | null>(null);
   const [refreshing, setRefreshing] = useState(false);
   const [confirming, setConfirming] = useState<string | null>(null);
   // What a render resamples to. 0 keeps the take's own size.
   const [height, setHeight] = useState(0);
   // Offline GPU frame interpolation multiplier (1 = off, 2 = 2x, 3 = 3x, 4 = 4x).
   const [interp, setInterp] = useState(1);
   const renderingRef = useRef(false);
   const deletingRef = useRef(false);
   const refreshingRef = useRef(false);

   const refresh = useCallback(async () => {
      if (refreshingRef.current) return;
      refreshingRef.current = true;
      setRefreshing(true);
      try {
         const [nextCaptures, nextPresets] = await Promise.all([capturesList(), capturePresets()]);
         setCaptures(nextCaptures);
         setPresets(nextPresets);
         setProblem(null);
      } catch (failure) {
         setProblem(String(failure));
      } finally {
         refreshingRef.current = false;
         setRefreshing(false);
      }
   }, []);

   useEffect(() => {
      void refresh();
   }, [refresh]);

   const remove = useCallback(
      async (capture: CaptureEntry) => {
         if (deletingRef.current || renderingRef.current || refreshingRef.current) return;
         deletingRef.current = true;
         setDeleting(capture.path);
         setProblem(null);
         try {
            await captureDelete(capture.path);
            setConfirming(null);
            await refresh();
         } catch (failure) {
            setProblem(String(failure));
         } finally {
            deletingRef.current = false;
            setDeleting(null);
         }
      },
      [refresh],
   );

   const render = useCallback(
      async (capture: CaptureEntry) => {
         if (renderingRef.current || deletingRef.current || refreshingRef.current) return;
         renderingRef.current = true;
         setProblem(null);
         setRendering(capture.path);

         try {
            const folder = await captureRender(capture.path, height, interp);
            setRenderedNotice({ name: capture.name, folder });
            // Show the result rather than leaving a person to guess where it went:
            // the render lands in `rendered` inside the take's own folder.
            await captureReveal(folder).catch(() => undefined);
            await refresh();
         } catch (failure) {
            setProblem(String(failure));
         } finally {
            renderingRef.current = false;
            setRendering(null);
         }
      },
      [height, interp, refresh],
   );

   const choose = useCallback(
      async (capture: CaptureEntry, preset: string) => {
         setProblem(null);
         try {
            await captureSetPreset(capture.path, preset);
            await refresh();
         } catch (failure) {
            setProblem(String(failure));
         }
      },
      [refresh],
   );

   const open = useCallback(async (action: () => Promise<void>) => {
      setProblem(null);
      try {
         await action();
      } catch (failure) {
         setProblem(String(failure));
      }
   }, []);

   return (
      <div className="page-frame captures-page">
         <header className="page-header">
            <div className="page-header__text">
               <h1 className="page-title">Captures</h1>
               <p className="page-subtitle">
                  Takes recorded from the in-game Record button hold color video and a depth sidecar. Re-render any take
                  with a preset, higher resolution, or offline frame interpolation.
               </p>
            </div>
            <div className="page-header__actions">
               {captures !== null ? (
                  <span className="section-meta">{captures.length.toLocaleString()} {captures.length === 1 ? "take" : "takes"}</span>
               ) : null}
               <button
                  type="button"
                  className="button"
                  disabled={refreshing || rendering !== null || deleting !== null}
                  onClick={() => void refresh()}
               >
                  <RiRefreshLine size={14} aria-hidden="true" />
                  Refresh
               </button>
            </div>
         </header>

         <div className="captures-bar" role="region" aria-label="Options for new renders">
            <span className="captures-bar__label">New render settings</span>
            <div className="captures-bar__controls">
               <label className="captures__height">
                  <span className="muted">Resolution</span>
                  <Dropdown
                     label="Render resolution"
                     value={String(height)}
                     options={[
                        { value: "0", label: "Original size" },
                        { value: "1080", label: "1080p" },
                        { value: "1440", label: "1440p" },
                        { value: "2160", label: "2160p" },
                     ]}
                     onChange={(next) => setHeight(Number(next))}
                  />
               </label>
               <label className="captures__height">
                  <span className="muted">Frame gen</span>
                  <Dropdown
                     label="Offline frame generation"
                     value={String(interp)}
                     options={[
                        { value: "1", label: "Off (1×)" },
                        { value: "2", label: "2×" },
                        { value: "3", label: "3×" },
                        { value: "4", label: "4×" },
                     ]}
                     onChange={(next) => setInterp(Number(next))}
                  />
               </label>
            </div>
         </div>

         {problem !== null ? (
            <p className="banner banner--bad" role="alert">
               <span style={{ minWidth: 0, whiteSpace: "pre-wrap", overflowWrap: "anywhere" }}>{problem}</span>
            </p>
         ) : null}

         {renderedNotice !== null ? (
            <div className="banner banner--good" role="status" style={{ justifyContent: "space-between", flexWrap: "wrap", gap: "10px" }}>
               <span style={{ minWidth: 0, overflowWrap: "anywhere" }}>
                  Rendered <strong>{renderedNotice.name}</strong> into <code>{renderedNotice.folder}</code>
               </span>
               <span style={{ display: "inline-flex", gap: "8px" }}>
                  <button type="button" className="button button--small button--tonal" onClick={() => void open(() => captureOpen(renderedNotice.folder))}>
                     <RiPlayFill size={12} aria-hidden="true" />
                     Play render
                  </button>
                  <button type="button" className="button button--small" onClick={() => void open(() => captureReveal(renderedNotice.folder))}>
                     Show folder
                  </button>
               </span>
            </div>
         ) : null}

         {captures === null ? (
            <div className="captures-empty" role="status">
               <span className="captures-empty__icon" aria-hidden="true">
                  <span className="spinner spinner--lg" />
               </span>
               <p className="muted">Reading the captures folder...</p>
            </div>
         ) : captures.length === 0 ? (
            <div className="captures-empty">
               <span className="captures-empty__icon" aria-hidden="true">
                  <RiMovie2Line size={22} />
               </span>
               <div>
                  <strong>No takes yet</strong>
                  <p className="muted">Turn on Record in the in-game menu; a take appears here when you stop.</p>
               </div>
            </div>
         ) : (
            <div className="captures">
               {captures.map((capture) => {
                  const busy = rendering === capture.path;
                  const isConfirming = confirming === capture.path;
                  const hasRender = capture.renderedPath !== null;
                  const title = formatTakeTitle(capture.name);
                  const iconTone = !capture.complete
                     ? " capture-card__icon--warn"
                     : hasRender
                        ? " capture-card__icon--done"
                        : "";
                  return (
                     <article className="capture-card" key={capture.path}>
                        <div className="capture-card__main">
                           <span className={`capture-card__icon${iconTone}`} aria-hidden="true">
                              {hasRender ? <RiFilmLine size={18} /> : <RiMovie2Line size={18} />}
                           </span>
                           <div className="capture-card__text">
                              <div className="capture-card__title-row">
                                 <h2 className="capture-card__name" title={capture.name}>{title.primary}</h2>
                                 {title.secondary !== null ? <span className="capture-card__raw">{title.secondary}</span> : null}
                              </div>
                              <p className="capture-card__meta">{caption(capture)}</p>
                           </div>
                           {hasRender ? <span className="pill pill--good">Rendered</span> : null}
                           {!capture.complete ? <span className="pill pill--warn">Unfinished</span> : null}
                        </div>

                        <div className="capture-card__controls">
                           <Dropdown
                              label={`Preset for ${capture.name}`}
                              value={capture.preset ?? ""}
                              placeholder="No preset"
                              disabled={rendering !== null || deleting !== null || refreshing}
                              options={[
                                 { value: "", label: "No preset" },
                                 ...presets.map((name) => ({ value: name, label: name })),
                              ]}
                              onChange={(next) => void choose(capture, next)}
                           />
                           <div className="capture-card__actions">
                              {hasRender ? (
                                 <button
                                    type="button"
                                    className="button button--small button--tonal"
                                    disabled={busy || deleting !== null}
                                    title="Play the rendered shader video"
                                    onClick={() => void open(() => captureOpen(capture.renderedPath!))}
                                 >
                                    <RiPlayFill size={12} aria-hidden="true" />
                                    Play render
                                 </button>
                              ) : null}
                              <button
                                 type="button"
                                 className={`button button--small${hasRender ? "" : " button--tonal"}`}
                                 disabled={!capture.hasVideo || rendering !== null || deleting !== null || refreshing}
                                 title="Render this take with the selected preset and render settings above"
                                 onClick={() => void render(capture)}
                              >
                                 {busy ? <span className="spinner" aria-hidden="true" /> : <RiSparklingLine size={13} aria-hidden="true" />}
                                 {busy ? "Rendering…" : hasRender ? "Re-render" : "Render"}
                              </button>
                              <button
                                 type="button"
                                 className="button button--ghost button--small"
                                 disabled={busy || deleting !== null}
                                 title="Play the raw unshaded recording"
                                 onClick={() => void open(() => captureOpen(capture.path))}
                              >
                                 Open raw
                              </button>
                              <button
                                 type="button"
                                 className="icon-button icon-button--small"
                                 disabled={busy || deleting !== null}
                                 title="Show take folder in Explorer"
                                 aria-label={`Show ${capture.name} folder`}
                                 onClick={() => void open(() => captureReveal(capture.path))}
                              >
                                 <RiFolderOpenLine size={15} aria-hidden="true" />
                              </button>
                              <span className="capture-card__sep" aria-hidden="true" />
                              {isConfirming ? (
                                 <span className="capture-card__confirm" role="group" aria-label={`Confirm deleting ${capture.name}`}>
                                    <button
                                       type="button"
                                       className="button button--danger button--small"
                                       disabled={rendering !== null || deleting !== null || refreshing}
                                       onClick={() => void remove(capture)}
                                    >
                                       <RiDeleteBin6Line size={13} aria-hidden="true" />
                                       Delete take
                                    </button>
                                    <button
                                       type="button"
                                       className="button button--ghost button--small"
                                       disabled={deleting !== null}
                                       onClick={() => setConfirming(null)}
                                    >
                                       Cancel
                                    </button>
                                 </span>
                              ) : (
                                 <button
                                    type="button"
                                    className="icon-button icon-button--small icon-button--danger"
                                    disabled={rendering !== null || deleting !== null || refreshing}
                                    onClick={() => setConfirming(capture.path)}
                                    title="Delete this take"
                                    aria-label={`Delete ${capture.name}`}
                                 >
                                    <RiDeleteBin6Line size={15} aria-hidden="true" />
                                 </button>
                              )}
                           </div>
                        </div>
                     </article>
                  );
               })}
            </div>
         )}
      </div>
   );
}
