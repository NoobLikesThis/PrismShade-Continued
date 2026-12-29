import {
   RiAlertLine,
   RiArrowRightLine,
   RiCheckLine,
   RiDownloadLine,
   RiExternalLinkLine,
   RiFolderOpenLine,
   RiRefreshLine,
   RiSparklingLine,
} from "@remixicon/react";
import { useCallback, useEffect, useRef, useState } from "react";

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
   openUrl,
   type DlssStatus,
} from "../api";

// DLSS 5 in this product is a pipeline, not a switch: a feeder add-on, an effect,
// a neural consumer and two NVIDIA runtimes. The page says which pieces are here,
// fetches the redistributable ones, and installs into the kit behind a journal.
export function Dlss({ kitDir, onOpenFrameGen }: { kitDir: string | null; onOpenFrameGen?: () => void }) {
   const [status, setStatus] = useState<DlssStatus | null>(null);
   const [busy, setBusy] = useState("");
   const [message, setMessage] = useState("");
   const [error, setError] = useState("");
   const busyRef = useRef(false);

   const load = useCallback(() => {
      void dlss5Status(kitDir).then(
         (next) => {
            setStatus(next);
            setError("");
         },
         (reason) => setError(String(reason)),
      );
   }, [kitDir]);

   useEffect(() => {
      load();
   }, [load]);

   async function run(label: string, action: () => Promise<DlssStatus>, done: string) {
      if (busyRef.current) return;
      busyRef.current = true;
      setBusy(label);
      setError("");
      setMessage("");
      try {
         setStatus(await action());
         setMessage(done);
      } catch (reason) {
         setError(String(reason));
      } finally {
         busyRef.current = false;
         setBusy("");
      }
   }

   async function addFiles() {
      if (busyRef.current) return;
      let paths: string[];
      try {
         paths = await chooseRuntimeFiles();
      } catch (reason) {
         setError(String(reason));
         return;
      }

      if (paths.length === 0) return;
      await run("Adding runtime files", () => dlss5AddFiles(paths, kitDir), "Runtime files added.");
   }

   async function openFolder() {
      try {
         await dlss5OpenFolder();
      } catch (reason) {
         setError(String(reason));
      }
   }

   if (status === null) {
      return (
         <div className="page-frame upscale">
            <header className="page-header">
               <div className="page-header__text">
                  <h1 className="page-title">AI Upscaling</h1>
                  <p className="page-subtitle">DLSS 5, DLSS &amp; DLAA, or OptiScaler for AMD cards.</p>
               </div>
            </header>
            {error ? (
               <>
                  <div className="banner banner--bad" role="alert">{error}</div>
                  <button type="button" className="button" onClick={load}>
                     <RiRefreshLine size={14} aria-hidden="true" />
                     Try again
                  </button>
               </>
            ) : (
               <p className="muted" role="status">Reading the install…</p>
            )}
         </div>
      );
   }

   const ready = status.feederDownloaded;
   const runtimesReady = status.neuralDownloaded && status.runtimes.every((file) => file.present);
   const compatibility =
      status.supportLevel === "dlss5"
         ? "RTX 50 — Full DLSS 5 neural rendering & DLAA"
         : status.supportLevel === "dlss"
            ? "NVIDIA RTX — DLSS & DLAA supported"
            : status.supportLevel === "amd"
               ? "AMD Radeon — OptiScaler FSR / XeSS"
               : "Not supported";
   const statusLabel = status.installed ? (status.enabled ? "Installed & enabled" : "Installed (off)") : "Not installed";
   const dotTone = status.warning ? " device-card__dot--bad" : status.supportLevel === "unsupported" ? " device-card__dot--warn" : "";

   return (
      <div className="page-frame upscale">
         <header className="page-header">
            <div className="page-header__text">
               <h1 className="page-title">AI Upscaling</h1>
               <p className="page-subtitle">
                  Sharper image and cleaner anti-aliasing powered by your graphics card. Components are downloaded on
                  demand and installed into your kit.
               </p>
            </div>
         </header>

         {status.warning ? (
            <div className="banner banner--bad upscale__banner" role="alert">
               <RiAlertLine size={15} aria-hidden="true" />
               <span>{status.warning}</span>
            </div>
         ) : null}

         <section className="device-card" aria-label="Your graphics card">
            <div className="device-card__head">
               <div className="device-card__title-group">
                  <span className={`device-card__dot${dotTone}`} aria-hidden="true" />
                  <h2 className="device-card__name">{status.gpuName || "Graphics card not detected"}</h2>
               </div>
               <div className="device-card__tags">
                  {status.gpuVendor ? <span className="pill">{status.gpuVendor}</span> : null}
                  <span className={status.installed ? "pill pill--good" : "pill"}>{statusLabel}</span>
               </div>
            </div>
            <dl className="device-grid">
               <div>
                  <dt>Support level</dt>
                  <dd>{compatibility}</dd>
               </div>
               <div>
                  <dt>DLSS 5 pipeline</dt>
                  <dd>{statusLabel}</dd>
               </div>
               <div>
                  <dt>Runtime DLLs</dt>
                  <dd>
                     {status.runtimes.filter((file) => file.present).length} of {status.runtimes.length} present
                  </dd>
               </div>
            </dl>
         </section>

         <section className="upscale__section" aria-label="DLSS 5 installation">
            <div className="section-head">
               <div className="section-head__text">
                  <h2 className="section-title">DLSS 5 setup</h2>
                  <span className="section-meta">2-step install into your PrismShade kit</span>
               </div>
            </div>

            <div className="upscale__grid">
               <section className="upscale-card" aria-label="Step 1: DLSS 5 feeder">
                  <div className="upscale-card__head">
                     <div className="upscale-card__heading">
                        <span className={`upscale-card__step${ready ? " upscale-card__step--done" : " upscale-card__step--active"}`} aria-hidden="true">
                           {ready ? <RiCheckLine size={13} /> : "1"}
                        </span>
                        <h3 className="upscale-card__title">DLSS 5 feeder</h3>
                     </div>
                     {ready ? (
                        <span className="dlss-state">
                           <RiCheckLine size={14} aria-hidden="true" />
                           v{status.feederVersion} ready
                        </span>
                     ) : null}
                  </div>
                  <p className="upscale-card__text">
                     DLSS5-Feeder by jlrouzies-fr (MIT). Downloaded from its GitHub release and verified against a pinned
                     SHA-256. Nothing is bundled with PrismShade.
                  </p>
                  {!kitDir ? <p className="upscale-card__text">Start PrismShade once so the kit folder exists, then install.</p> : null}
                  <div className="upscale-card__footer">
                     {!ready ? (
                        <button className="button button--primary" type="button" disabled={busy !== ""} onClick={() => void run("Downloading DLSS 5", () => dlss5Download(kitDir), "Downloaded.")}>
                           <RiDownloadLine size={15} aria-hidden="true" />
                           {busy === "Downloading DLSS 5" ? "Downloading…" : "Download feeder"}
                        </button>
                     ) : null}

                     {ready && kitDir && !status.installed ? (
                        <button className="button button--primary" type="button" disabled={busy !== ""} onClick={() => void run("Installing", () => dlss5Install(kitDir), "Installed into the kit. Restart the overlay.")}>
                           {busy === "Installing" ? <span className="spinner" aria-hidden="true" /> : null}
                           {busy === "Installing" ? "Installing…" : "Install to PrismShade"}
                        </button>
                     ) : null}

                     {status.installed && kitDir ? (
                        <>
                           <button className="button" type="button" disabled={busy !== ""} onClick={() => void run("Changing", () => dlss5SetEnabled(kitDir, !status.enabled), status.enabled ? "DLSS 5 off." : "DLSS 5 on.")}>
                              {status.enabled ? "Turn DLSS 5 off" : "Turn DLSS 5 on"}
                           </button>
                           <button className="button button--danger" type="button" disabled={busy !== ""} onClick={() => void run("Removing", () => dlss5Remove(kitDir), "Removed. The kit is back to its previous files.")}>
                              Remove
                           </button>
                        </>
                     ) : null}

                     <button className="button button--ghost" type="button" onClick={() => void openFolder()}>
                        <RiFolderOpenLine size={15} aria-hidden="true" />
                        Open downloads
                     </button>
                  </div>
               </section>

               <section className="upscale-card" aria-label="Step 2: Neural runtime">
                  <div className="upscale-card__head">
                     <div className="upscale-card__heading">
                        <span className={`upscale-card__step${runtimesReady ? " upscale-card__step--done" : ready ? " upscale-card__step--active" : ""}`} aria-hidden="true">
                           {runtimesReady ? <RiCheckLine size={13} /> : "2"}
                        </span>
                        <h3 className="upscale-card__title">Neural runtime &amp; DLLs</h3>
                     </div>
                     {status.neuralDownloaded ? (
                        <span className="dlss-state">
                           <RiCheckLine size={14} aria-hidden="true" />
                           Runtime downloaded
                        </span>
                     ) : null}
                  </div>
                  <p className="upscale-card__text">
                     OptiScaler DLSS-NR (GPL-3.0) plus the two NVIDIA DLLs, verified by SHA-256. The default neural build
                     targets RTX 50 (<code>310.8.Lecram</code>); on RTX 40 or older, pick your own DLLs below.
                  </p>

                  <div className="dlss-files">
                     {status.runtimes.map((file) => (
                        <span key={file.name} className="dlss-file" data-present={file.present}>
                           {file.present ? <RiCheckLine size={13} aria-hidden="true" /> : <RiAlertLine size={13} aria-hidden="true" />}
                           <code>{file.name}</code>
                           <em>{file.detail}</em>
                        </span>
                     ))}
                  </div>

                  {status.missing.length > 0 && ready ? (
                     <p className="upscale-card__text">Still missing: {status.missing.join(", ")}.</p>
                  ) : null}

                  <div className="upscale-card__footer">
                     {!status.neuralDownloaded ? (
                        <button className="button" type="button" disabled={busy !== ""} onClick={() => void run("Downloading the neural runtime", () => dlss5DownloadNeural(kitDir), "Neural runtime downloaded.")}>
                           <RiDownloadLine size={15} aria-hidden="true" />
                           {busy === "Downloading the neural runtime" ? "Downloading 130 MB…" : "Download runtime"}
                        </button>
                     ) : null}

                     {status.runtimes.some((file) => !file.present) ? (
                        <button
                           className="button"
                           type="button"
                           disabled={busy !== ""}
                           onClick={() => void run("Downloading the NVIDIA runtimes", () => dlss5DownloadRuntimes(kitDir), "NVIDIA runtimes downloaded.")}
                        >
                           <RiDownloadLine size={15} aria-hidden="true" />
                           {busy === "Downloading the NVIDIA runtimes" ? "Downloading 139 MB…" : "Download NVIDIA DLLs"}
                        </button>
                     ) : null}

                     <button className="button button--ghost" type="button" disabled={busy !== ""} onClick={() => void addFiles()}>
                        Use DLLs I already have
                     </button>
                  </div>
               </section>

               <section className="upscale-card upscale-card--wide" aria-label="In game">
                  <div className="upscale-card__head">
                     <div className="upscale-card__heading">
                        <span className={`upscale-card__step${status.installed ? " upscale-card__step--done" : ""}`} aria-hidden="true">
                           {status.installed ? <RiCheckLine size={13} /> : "3"}
                        </span>
                        <h3 className="upscale-card__title">In-game controls</h3>
                     </div>
                     <span className="pill">Alt + C</span>
                  </div>
                  <p className="upscale-card__text">
                     Once installed, the overlay adds a <strong>DLSS 5</strong> tab and loads{" "}
                     <code>DLSS5_Feed@DLSS5_Feed.fx</code> with built-in motion vectors (<code>DLSS5_MV_PROVIDER=5</code>).
                     Press <kbd>Alt</kbd> + <kbd>C</kbd> in-game for the feeder’s neural preset and intensity panel.
                  </p>
               </section>
            </div>
         </section>

         {onOpenFrameGen !== undefined ? (
            <section className="upscale__section" aria-label="Frame generation">
               <div className="section-head">
                  <div className="section-head__text">
                     <h2 className="section-title">Frame generation</h2>
                     <span className="section-meta">Separate D3D12 bridge feature</span>
                  </div>
               </div>
               <div className="upscale-card">
                  <div className="upscale-card__head">
                     <h3 className="upscale-card__title">DLSS Frame Generation &amp; FSR 3.1</h3>
                     <span className="pill">DLSS-G &amp; FSR 3.1</span>
                  </div>
                  <p className="upscale-card__text">
                     Generate extra frames between real renders with <strong>NVIDIA DLSS-G</strong> on RTX 40/50 cards or{" "}
                     <strong>AMD FSR 3.1</strong> on any GPU. Toggle it on or choose Auto, DLSS, or FSR 3.1 in Settings.
                  </p>
                  <div className="upscale-card__footer">
                     <button className="button" type="button" onClick={onOpenFrameGen}>
                        Open Frame generation settings
                        <RiArrowRightLine size={15} aria-hidden="true" />
                     </button>
                  </div>
               </div>
            </section>
         ) : null}

         {message ? (
            <p className="dlss-notice" role="status">
               <RiCheckLine size={14} aria-hidden="true" /> {message}
            </p>
         ) : null}
         {error ? (
            <p className="banner banner--bad" role="alert">
               {error}
            </p>
         ) : null}

         <div className="dlss-links">
            <button className="link" type="button" onClick={() => void openFolder()}>
               {status.dir}
            </button>
            <button
               className="link"
               type="button"
               onClick={() => void openUrl("https://github.com/jlrouzies-fr/DLSS5-Feeder/releases/latest").catch((reason) => setError(String(reason)))}
            >
               Feeder releases <RiExternalLinkLine size={12} aria-hidden="true" />
            </button>
            <span>
               <RiSparklingLine size={13} aria-hidden="true" /> The neural pass runs on RTX 50 series.
            </span>
            <button className="link-quiet" type="button" onClick={load}>
               <RiRefreshLine size={12} aria-hidden="true" /> Refresh status
            </button>
         </div>
      </div>
   );
}
