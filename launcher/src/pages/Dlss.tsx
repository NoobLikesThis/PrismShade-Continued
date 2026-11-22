import {
   RiAlertLine,
   RiCheckLine,
   RiCloseCircleLine,
   RiDownloadLine,
   RiExternalLinkLine,
   RiFolderOpenLine,
   RiSparklingLine,
} from "@remixicon/react";
import { useCallback, useEffect, useState } from "react";

import {
   chooseRuntimeFiles,
   dlss5AddFiles,
   dlss5Download,
   dlss5DownloadNeural,
   dlss5DownloadRuntimes,
   dlss5Install,
   dlss5OpenFolder,
   dlss5Remove,
   dlss5SetEnabled,
   dlss5Status,
   type DlssStatus,
} from "../api";

// DLSS 5 in this product is a pipeline, not a switch: a feeder add-on, an effect,
// a neural consumer and two NVIDIA runtimes. The page says which pieces are here,
// fetches the redistributable ones, and installs into the kit behind a journal.
export function Dlss({ kitDir }: { kitDir: string | null }) {
   const [status, setStatus] = useState<DlssStatus | null>(null);
   const [busy, setBusy] = useState("");
   const [message, setMessage] = useState("");
   const [error, setError] = useState("");
   const [mode, setMode] = useState<"dlss45" | "dlss5">("dlss5");

   const load = useCallback(() => {
      void dlss5Status(kitDir)
         .then(setStatus)
         .catch((reason) => setError(String(reason)));
   }, [kitDir]);

   useEffect(() => {
      load();
   }, [load]);

   useEffect(() => {
      if (status) setMode(status.mode);
   }, [status?.mode, status?.installed]);

   async function run(label: string, action: () => Promise<DlssStatus>, done: string) {
      if (busy) return;
      setBusy(label);
      setError("");
      setMessage("");
      try {
         setStatus(await action());
         setMessage(done);
      } catch (reason) {
         setError(String(reason));
      } finally {
         setBusy("");
      }
   }

   async function addFiles() {
      const paths = await chooseRuntimeFiles();

      if (paths.length === 0) return;
      await run("Adding runtime files", () => dlss5AddFiles(paths, kitDir), "Runtime files added.");
   }

   if (status === null) {
      return (
         <div className="prefs">
            <h1 className="page-title">DLSS 5</h1>
            <p className="muted">{error || "Reading the install…"}</p>
         </div>
      );
   }

   const ready = status.feederDownloaded;

   return (
      <div className="prefs dlss-page">
         <div className="page-head">
            <div>
               <h1 className="page-title">DLSS 5</h1>
               <p className="page-meta">
                  Neural rendering for the frame PrismShade already presents, fed the depth the overlay already has.
               </p>
            </div>
            <span className={status.installed ? "pill pill--good" : "pill"}>{status.installed ? `Installed · ${status.mode === "dlss45" ? "DLSS 4.5" : "DLSS 5"}` : "Not installed"}</span>
         </div>

         {status.installed && kitDir ? (
            <button
               className="button button--danger dlss-off"
               type="button"
               disabled={busy !== ""}
               onClick={() => void run("Removing", () => dlss5Remove(kitDir), "DLSS removed. The kit is back to its previous files.")}
            >
               <RiCloseCircleLine size={20} aria-hidden="true" />
               {busy === "Removing" ? "Turning DLSS off…" : "Turn off DLSS and remove it from the kit"}
            </button>
         ) : null}

         {status.warning ? (
            <div className="banner banner--bad dlss-warning">
               <RiAlertLine size={16} aria-hidden="true" />
               <span>{status.warning}</span>
            </div>
         ) : (
            <div className="banner banner--good dlss-warning">
               <RiCheckLine size={16} aria-hidden="true" />
               <span>
                  {status.mode === "dlss45"
                     ? `${status.gpuName || "NVIDIA RTX"} — DLSS 4.5 Super Resolution is supported.`
                     : `${status.gpuName || "RTX 50 series"} — the card DLSS 5 was built for.`}
               </span>
            </div>
         )}

         <section className="prefs__section">
            <h2>Graphics card</h2>
            <div className="dlss-grid">
               <span>Adapter</span>
               <strong>{status.gpuName || "Not reported"}</strong>
               <span>Vendor</span>
               <strong>{status.gpuVendor}</strong>
               <span>Neural model</span>
               <strong>{status.series50 ? "RTX 50 — supported" : "RTX 50 only — DLSS 5 warning"}</strong>
            </div>
         </section>

         <section className="prefs__section">
            <h2>Pipeline</h2>
            <p className="muted">
               DLSS 4.5 Super Resolution runs the 310.9.1 runtime for DLAA on any RTX card. DLSS 5 adds the
               neural-rendering pass on top and needs an RTX 50 series GPU.
            </p>
            <div className="dlss-modes" role="radiogroup" aria-label="DLSS pipeline">
               <button
                  className={mode === "dlss45" ? "button button--primary" : "button"}
                  type="button"
                  role="radio"
                  aria-checked={mode === "dlss45"}
                  onClick={() => setMode("dlss45")}
               >
                  DLSS 4.5 · Super Resolution
               </button>
               <button
                  className={mode === "dlss5" ? "button button--primary" : "button"}
                  type="button"
                  role="radio"
                  aria-checked={mode === "dlss5"}
                  onClick={() => setMode("dlss5")}
               >
                  DLSS 5 · neural rendering
               </button>
            </div>
         </section>

         <section className="prefs__section">
            <h2>DLSS 5 feeder</h2>
            <p className="muted">
               DLSS5-Feeder by jlrouzies-fr, MIT. Downloaded from its GitHub release and checked against a
               pinned SHA-256. Nothing is bundled with PrismShade.
            </p>

            <div className="dlss-actions">
               {!ready ? (
                  <button className="button button--primary" type="button" disabled={busy !== ""} onClick={() => void run("Downloading DLSS 5", () => dlss5Download(kitDir), "Downloaded.")}>
                     <RiDownloadLine size={16} aria-hidden="true" />
                     {busy === "Downloading DLSS 5" ? "Downloading…" : "Download DLSS 5"}
                  </button>
               ) : (
                  <span className="dlss-state">
                     <RiCheckLine size={15} aria-hidden="true" />
                     Feeder {status.feederVersion} downloaded
                  </span>
               )}

               {ready && kitDir ? (
                  <button
                     className="button button--primary"
                     type="button"
                     disabled={busy !== ""}
                     onClick={() => void run(
                        "Installing",
                        () => dlss5Install(kitDir, mode),
                        `Installed ${mode === "dlss5" ? "DLSS 5" : "DLSS 4.5"}. Restart the overlay.`,
                     )}
                  >
                     {status.installed && status.mode === mode
                        ? "Reinstall"
                        : status.installed
                           ? `Switch to ${mode === "dlss5" ? "DLSS 5" : "DLSS 4.5"}`
                           : `Install ${mode === "dlss5" ? "DLSS 5" : "DLSS 4.5"} to PrismShade`}
                  </button>
               ) : null}

               {status.installed && kitDir ? (
                  <>
                     <button className="button" type="button" disabled={busy !== ""} onClick={() => void run("Changing", () => dlss5SetEnabled(kitDir, !status.enabled), status.enabled ? "DLSS 5 off." : "DLSS 5 on.")}>
                        {status.enabled ? "Turn DLSS 5 off" : "Turn DLSS 5 on"}
                     </button>
                     <button className="button button--ghost" type="button" disabled={busy !== ""} onClick={() => void run("Removing", () => dlss5Remove(kitDir), "Removed. The kit is back to its previous files.")}>
                        Remove
                     </button>
                  </>
               ) : null}

               <button className="button button--ghost" type="button" onClick={() => void dlss5OpenFolder()}>
                  <RiFolderOpenLine size={16} aria-hidden="true" />
                  Open downloads
               </button>
            </div>

            {!kitDir ? (
               <p className="muted">Start PrismShade once so the kit exists, then install.</p>
            ) : null}
         </section>

         <section className="prefs__section">
            <h2>Neural runtime</h2>
            <p className="muted">
               OptiScaler DLSS-NR (GPL-3.0), the neural pass the feeder drives. Downloaded from its release and verified
               against the published digest.
            </p>

            <div className="dlss-actions">
               {!status.neuralDownloaded ? (
                  <button className="button" type="button" disabled={busy !== ""} onClick={() => void run("Downloading the neural runtime", () => dlss5DownloadNeural(kitDir), "Neural runtime downloaded.")}>
                     <RiDownloadLine size={16} aria-hidden="true" />
                     {busy === "Downloading the neural runtime" ? "Downloading 130 MB…" : "Download neural runtime"}
                  </button>
               ) : (
                  <span className="dlss-state">
                     <RiCheckLine size={15} aria-hidden="true" />
                     Neural runtime downloaded
                  </span>
               )}

               {status.runtimes.some((file) => !file.present) ? (
                  <button
                     className="button"
                     type="button"
                     disabled={busy !== ""}
                     onClick={() => void run("Downloading the NVIDIA runtimes", () => dlss5DownloadRuntimes(kitDir), "NVIDIA runtimes downloaded.")}
                  >
                     <RiDownloadLine size={16} aria-hidden="true" />
                     {busy === "Downloading the NVIDIA runtimes" ? "Downloading 139 MB…" : "Download NVIDIA DLLs"}
                  </button>
               ) : null}

               <button className="button button--ghost" type="button" disabled={busy !== ""} onClick={() => void addFiles()}>
                  Use DLLs I already have
               </button>
            </div>

            <div className="dlss-grid">
               {status.runtimes.map((file) => (
                  <span key={file.name} className="dlss-file">
                     {file.present ? <RiCheckLine size={14} aria-hidden="true" /> : <RiAlertLine size={14} aria-hidden="true" />}
                     <code>{file.name}</code>
                     <em>{file.detail}</em>
                  </span>
               ))}
            </div>

            <p className="muted">
               The two NVIDIA DLLs are not redistributable with PrismShade, so they are fetched at install time from
               the same RHI release archives the feeder's installer uses, each checked against a pinned SHA-256.
               The neural build is the RTX 50 one (<code>310.8.Lecram</code>); on a 40-series or older card use{" "}
               <strong>Use DLLs I already have</strong> with the build from the RenoDX Discord.
            </p>
            {status.missing.length > 0 && ready ? (
               <p className="muted">Still missing: {status.missing.join(", ")}.</p>
            ) : null}
         </section>

         <section className="prefs__section">
            <h2>In game</h2>
            <p className="muted">
               Once installed, the overlay's Home menu grows a <strong>DLSS 5</strong> page. It is hidden while the
               feeder is not on disk, so a session without it never shows a dead page. The feeder's own panel is{" "}
               <kbd>Alt</kbd> + <kbd>C</kbd>: neural on/off, preset, style, intensity and the rest.
            </p>
            <p className="muted">
               Motion vectors come from the effect's own estimator (<code>DLSS5_MV_PROVIDER=5</code>), which is written
               into the kit's <code>ReShade.ini</code> on install. The technique is added to the preset as{" "}
               <code>DLSS5_Feed@DLSS5_Feed.fx</code>.
            </p>
         </section>

         {message ? (
            <p className="dlss-notice" role="status">
               {message}
            </p>
         ) : null}
         {error ? (
            <p className="banner banner--bad" role="alert">
               {error}
            </p>
         ) : null}

         <p className="muted dlss-links">
            <button className="link" type="button" onClick={() => void dlss5OpenFolder()}>
               {status.dir}
            </button>
            <a className="link" href="https://github.com/jlrouzies-fr/DLSS5-Feeder/releases/latest" target="_blank" rel="noreferrer">
               Feeder releases <RiExternalLinkLine size={12} aria-hidden="true" />
            </a>
            <span>
               <RiSparklingLine size={13} aria-hidden="true" /> The neural pass runs on RTX 50 series.
            </span>
         </p>
      </div>
   );
}
