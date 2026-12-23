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
   const compatibility =
      status.supportLevel === "dlss5"
         ? "RTX 50 — Full DLSS 5 + DLAA"
         : status.supportLevel === "dlss"
            ? "NVIDIA RTX — DLSS & DLAA supported"
            : status.supportLevel === "amd"
               ? "AMD Radeon — OptiScaler FSR / XeSS"
               : "Not supported";

   return (
      <div className="page-frame upscale">
         <header className="page-header">
            <div className="page-header__text">
               <h1 className="page-title">AI Upscaling</h1>
               <p className="page-subtitle">
                  Sharper image and smoother anti-aliasing using your graphics card. The pieces are fetched on demand and
                  installed into the kit.
               </p>
            </div>
            <div className="page-header__actions">
               <span className={status.installed ? "pill pill--good" : "pill"}>{status.installed ? "Installed" : "Not installed"}</span>
            </div>
         </header>

         {status.warning ? (
            <div className="banner banner--bad upscale__banner" role="alert">
               <RiAlertLine size={15} aria-hidden="true" />
               <span>{status.warning}</span>
            </div>
         ) : status.supportLevel === "dlss5" ? (
            <div className="banner banner--good upscale__banner">
               <RiCheckLine size={15} aria-hidden="true" />
               <span>{status.gpuName || "RTX 50 series"} — full DLSS 5 neural rendering &amp; DLAA supported.</span>
            </div>
         ) : status.supportLevel === "amd" ? (
            <div className="banner banner--good upscale__banner">
               <RiCheckLine size={15} aria-hidden="true" />
               <span>{status.gpuName} — supported via OptiScaler (FSR / XeSS upscaling).</span>
            </div>
         ) : (
            <div className="banner banner--good upscale__banner">
               <RiCheckLine size={15} aria-hidden="true" />
               <span>{status.gpuName} — NVIDIA DLSS &amp; DLAA supported (RTX 50 unlocks the newest neural pass).</span>
            </div>
         )}

         <section className="device-card" aria-label="Your graphics card">
            <div className="device-card__head">
               <h2 className="device-card__name">Your graphics card</h2>
               <span className="pill pill--accent">{status.gpuVendor}</span>
            </div>
            <dl className="device-grid">
               <div>
                  <dt>GPU</dt>
                  <dd>{status.gpuName || "Not detected"}</dd>
               </div>
               <div>
                  <dt>Compatibility</dt>
                  <dd>{compatibility}</dd>
               </div>
               <div>
                  <dt>Status</dt>
                  <dd>{status.installed ? (status.enabled ? "Installed and enabled" : "Installed, turned off") : "Not installed yet"}</dd>
               </div>
            </dl>
         </section>

         <div className="upscale__grid">
            {onOpenFrameGen !== undefined ? (
               <section className="upscale-card upscale-card--wide" aria-label="DLSS Framegen">
                  <div className="upscale-card__head">
                     <h2 className="upscale-card__title">DLSS Framegen</h2>
                     <span className="pill pill--accent">DLSS-G &amp; FSR 3.1</span>
                  </div>
                  <p className="upscale-card__text">
                     Generate extra frames between real renders with <strong>NVIDIA DLSS Frame Generation</strong> on
                     RTX 40/50 cards or <strong>AMD FSR 3.1</strong> on any GPU. Toggle it on or switch between Auto,
                     DLSS, and FSR 3.1 in Settings.
                  </p>
                  <div className="dlss-actions">
                     <button className="button button--primary" type="button" onClick={onOpenFrameGen}>
                        Open Frame generation settings
                        <RiArrowRightLine size={15} aria-hidden="true" />
                     </button>
                  </div>
               </section>
            ) : null}

            <section className="upscale-card" aria-label="DLSS 5 feeder">
               <div className="upscale-card__head">
                  <h2 className="upscale-card__title">DLSS 5 feeder</h2>
                  <span className="upscale-card__step" aria-hidden="true">1</span>
               </div>
               <p className="upscale-card__text">
                  DLSS5-Feeder by jlrouzies-fr, MIT. Downloaded from its GitHub release and checked against a pinned
                  SHA-256. Nothing is bundled with PrismShade.
               </p>
               <div className="dlss-actions">
                  {!ready ? (
                     <button className="button button--primary" type="button" disabled={busy !== ""} onClick={() => void run("Downloading DLSS 5", () => dlss5Download(kitDir), "Downloaded.")}>
                        <RiDownloadLine size={15} aria-hidden="true" />
                        {busy === "Downloading DLSS 5" ? "Downloading…" : "Download DLSS 5"}
                     </button>
                  ) : (
                     <span className="dlss-state">
                        <RiCheckLine size={14} aria-hidden="true" />
                        Feeder {status.feederVersion} downloaded
                     </span>
                  )}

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
               {!kitDir ? <p className="upscale-card__text">Start PrismShade once so the kit exists, then install.</p> : null}
            </section>

            <section className="upscale-card" aria-label="Neural runtime">
               <div className="upscale-card__head">
                  <h2 className="upscale-card__title">Neural runtime</h2>
                  <span className="upscale-card__step" aria-hidden="true">2</span>
               </div>
               <p className="upscale-card__text">
                  OptiScaler DLSS-NR (GPL-3.0), the neural pass the feeder drives. Downloaded from its release and
                  verified against the published digest.
               </p>
               <div className="dlss-actions">
                  {!status.neuralDownloaded ? (
                     <button className="button" type="button" disabled={busy !== ""} onClick={() => void run("Downloading the neural runtime", () => dlss5DownloadNeural(kitDir), "Neural runtime downloaded.")}>
                        <RiDownloadLine size={15} aria-hidden="true" />
                        {busy === "Downloading the neural runtime" ? "Downloading 130 MB…" : "Download neural runtime"}
                     </button>
                  ) : (
                     <span className="dlss-state">
                        <RiCheckLine size={14} aria-hidden="true" />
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
                        <RiDownloadLine size={15} aria-hidden="true" />
                        {busy === "Downloading the NVIDIA runtimes" ? "Downloading 139 MB…" : "Download NVIDIA DLLs"}
                     </button>
                  ) : null}

                  <button className="button button--ghost" type="button" disabled={busy !== ""} onClick={() => void addFiles()}>
                     Use DLLs I already have
                  </button>
               </div>

               <div className="dlss-files">
                  {status.runtimes.map((file) => (
                     <span key={file.name} className="dlss-file" data-present={file.present}>
                        {file.present ? <RiCheckLine size={13} aria-hidden="true" /> : <RiAlertLine size={13} aria-hidden="true" />}
                        <code>{file.name}</code>
                        <em>{file.detail}</em>
                     </span>
                  ))}
               </div>

               <p className="upscale-card__text">
                  The two NVIDIA DLLs are not redistributable with PrismShade, so they are fetched at install time from
                  the same RHI release archives the feeder’s installer uses, each checked against a pinned SHA-256. The
                  neural build is the RTX 50 one (<code>310.8.Lecram</code>); on a 40-series or older card use{" "}
                  <strong>Use DLLs I already have</strong> with the build from the RenoDX Discord.
               </p>
               {status.missing.length > 0 && ready ? (
                  <p className="upscale-card__text">Still missing: {status.missing.join(", ")}.</p>
               ) : null}
            </section>

            <section className="upscale-card upscale-card--wide" aria-label="In game">
               <div className="upscale-card__head">
                  <h2 className="upscale-card__title">In game</h2>
                  <span className="upscale-card__step" aria-hidden="true">3</span>
               </div>
               <p className="upscale-card__text">
                  Once installed, the overlay’s Home menu grows a <strong>DLSS 5</strong> page. It is hidden while the
                  feeder is not on disk, so a session without it never shows a dead page. The feeder’s own panel is{" "}
                  <kbd>Alt</kbd> + <kbd>C</kbd>: neural on/off, preset, style, intensity and the rest.
               </p>
               <p className="upscale-card__text">
                  Motion vectors come from the effect’s own estimator (<code>DLSS5_MV_PROVIDER=5</code>), which is written
                  into the kit’s settings file on install. The technique is added to the preset as{" "}
                  <code>DLSS5_Feed@DLSS5_Feed.fx</code>.
               </p>
            </section>
         </div>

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
