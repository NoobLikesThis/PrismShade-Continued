import { RiArrowLeftLine, RiArrowRightLine, RiCheckLine, RiDownloadLine, RiFolderOpenLine, RiSparklingLine } from "@remixicon/react";
import { listen, type UnlistenFn } from "@tauri-apps/api/event";
import { useEffect, useMemo, useRef, useState } from "react";

import { appInfo, chooseKitFolder, installShaders, kitStatus, setKitDir, shaderState, type AppInfo, type KitStatus, type Settings } from "../api";
import { ShaderShowcase } from "../components/ShaderShowcase";
import { DrawnCheck, WizardShell } from "../components/WizardShell";
import { uniqueEffects, type FxEntry } from "../effects";
import { CURATED_PACKS, packInstallStats, type CuratedPack } from "../packs";

interface OnboardingProps {
   settings: Settings;
   onChange: (settings: Settings) => void;
   onKitChanged: () => void;
   onDone: () => void;
}

const FULL_STEPS = ["Welcome", "Your folder", "Effects", "Ready"] as const;
const BUNDLED_STEPS = ["Welcome", "Effects", "Ready"] as const;

function KitStep({ onChanged, onNext }: { onChanged: () => void; onNext: () => void }) {
   const [info, setInfo] = useState<AppInfo | null>(null);
   const [kit, setKit] = useState<KitStatus | null>(null);
   const [problem, setProblem] = useState<string | null>(null);

   useEffect(() => {
      void Promise.all([appInfo(), kitStatus()]).then(([loadedInfo, loadedKit]) => {
         setInfo(loadedInfo);
         setKit(loadedKit);

         if (loadedKit.dir === null && loadedInfo.kitBeside !== null) {
            void autoApply(loadedInfo.kitBeside);
         }
      }).catch((failure: unknown) => setProblem(String(failure)));
   }, []);

   async function autoApply(path: string) {
      try {
         const result = await setKitDir(path);
         setKit(result);
         onChanged();
      } catch {
         // auto-detect failed silently; user can pick manually
      }
   }

   async function use(path: string | null) {
      if (path === null) {
         return;
      }

      try {
         setProblem(null);
         setKit(await setKitDir(path));
         onChanged();
      } catch (failure) {
         setProblem(String(failure));
      }
   }

   const found = kit?.dir != null && kit.injector === true;

   return (
      <>
         <h1 className="wizard__title">Find your PrismShade kit</h1>
         <p className="wizard__text">
            The kit is the folder you extracted from the PrismShade download. It has everything needed to get started,
            including the menu and starter effects.
         </p>
         <div className={`check${found ? " check--ok" : problem !== null ? " check--bad" : ""}`}>
            {found ? <RiCheckLine size={19} aria-hidden="true" /> : <RiFolderOpenLine size={19} aria-hidden="true" />}
            <span>{found ? (kit?.dir ?? "") : (problem ?? "No kit folder chosen yet.")}</span>
         </div>
         <div className="wizard__actions">
            {!found && info?.kitBeside != null ? (
               <button type="button" className="button" onClick={() => void use(info.kitBeside)}>
                  Use the folder beside this app
               </button>
            ) : null}
            <button type="button" className="button" onClick={() => void chooseKitFolder().then(use)}>
               <RiFolderOpenLine size={14} aria-hidden="true" />
               {found ? "Choose a different folder" : "Choose kit folder"}
            </button>
            <span className="wizard__spacer" />
            <button type="button" className="button button--primary" onClick={onNext}>
               {found ? "Continue" : "Skip for now"}
               <RiArrowRightLine size={14} aria-hidden="true" />
            </button>
         </div>
      </>
   );
}

function EffectsStep({ onBack, onNext }: { onBack: () => void; onNext: () => void }) {
   const [catalog, setCatalog] = useState<FxEntry[]>([]);
   const [installed, setInstalled] = useState<Set<string>>(() => new Set());
   const [chosenId, setChosenId] = useState<CuratedPack["id"]>("essentials");
   const [installing, setInstalling] = useState(false);
   const [progress, setProgress] = useState<{ message: string; value: number } | null>(null);
   const [error, setError] = useState<string | null>(null);
   const [kitReady, setKitReady] = useState<boolean | null>(null);
   const [catalogLoaded, setCatalogLoaded] = useState(false);
   const installActive = useRef(false);
   const mounted = useRef(true);
   const unlistenRef = useRef<UnlistenFn | null>(null);

   useEffect(() => {
      mounted.current = true;
      return () => {
         mounted.current = false;
         unlistenRef.current?.();
         unlistenRef.current = null;
      };
   }, []);

   useEffect(() => {
      const controller = new AbortController();
      void fetch("/fx-catalog.json", { signal: controller.signal })
         .then((response) => {
            if (!response.ok) throw new Error("Could not load the effect catalog.");
            return response.json() as Promise<{ effects: FxEntry[] }>;
         })
         .then((data) => {
            setCatalog(uniqueEffects(data.effects));
            setCatalogLoaded(true);
         })
         .catch((failure) => {
            if (!controller.signal.aborted) {
               setError(String(failure));
               setCatalogLoaded(true);
            }
         });

      void kitStatus()
         .then((status) => {
            const ok = status.dir !== null;
            setKitReady(ok);
            if (ok) {
               return shaderState().then(
                  (names) => setInstalled(new Set(names)),
                  () => setInstalled(new Set()),
               );
            }
            return undefined;
         })
         .catch(() => {
            setKitReady(false);
         });

      return () => controller.abort();
   }, []);

   const chosenPack = useMemo(
      () => CURATED_PACKS.find((pack) => pack.id === chosenId) ?? CURATED_PACKS[0],
      [chosenId],
   );

   const chosenStats = useMemo(
      () => packInstallStats(catalog, installed, chosenPack),
      [catalog, installed, chosenPack],
   );

   const loading = kitReady === null || !catalogLoaded;
   const needsDownload = kitReady === true && chosenPack.id !== "minimal" && chosenStats.missing.length > 0;

   async function handleContinue() {
      if (loading) return;
      if (!needsDownload) {
         onNext();
         return;
      }
      if (installActive.current) return;
      installActive.current = true;
      setInstalling(true);
      setError(null);
      setProgress({ message: `Preparing ${chosenPack.title}…`, value: 0.04 });

      let unlisten: UnlistenFn | undefined;
      try {
         unlisten = await listen<{ collection: string; index: number; total: number }>("shader-install-progress", ({ payload }) => {
            if (!mounted.current || !installActive.current) return;
            setProgress({
               message: payload.total > 0 ? `${payload.collection} · ${payload.index} of ${payload.total}` : payload.collection,
               value: payload.total > 0 ? Math.max(0.05, payload.index / payload.total) : 0.08,
            });
         });
         if (!mounted.current) {
            unlisten();
            unlisten = undefined;
            return;
         }
         unlistenRef.current = unlisten;

         const response = await installShaders(
            chosenStats.missing.map((entry) => ({ name: entry.name, githubUrl: entry.github_url })),
         );
         if (!mounted.current) return;
         setInstalled((previous) => new Set([...previous, ...response.installed]));

         if (response.failed.length > 0) {
            const installedNote = response.installed.length > 0 ? `${response.installed.length} installed, ` : "";
            setError(
               `${installedNote}${response.failed.length} could not be downloaded (${response.failed[0].reason}). You can retry or skip for now.`,
            );
         } else {
            onNext();
         }
      } catch (failure) {
         if (mounted.current) {
            setError(`Download failed: ${String(failure)}. You can retry or skip for now.`);
         }
      } finally {
         unlisten?.();
         if (unlistenRef.current === unlisten) {
            unlistenRef.current = null;
         }
         if (mounted.current) {
            setProgress(null);
            setInstalling(false);
         }
         installActive.current = false;
      }
   }

   function moveChoice(event: React.KeyboardEvent<HTMLDivElement>) {
      if (!["ArrowRight", "ArrowDown", "ArrowLeft", "ArrowUp"].includes(event.key)) return;
      event.preventDefault();
      const current = CURATED_PACKS.findIndex((pack) => pack.id === chosenId);
      const step = event.key === "ArrowRight" || event.key === "ArrowDown" ? 1 : -1;
      const next = (current + step + CURATED_PACKS.length) % CURATED_PACKS.length;
      setChosenId(CURATED_PACKS[next].id);
      const buttons = event.currentTarget.querySelectorAll<HTMLElement>('[role="radio"]');
      buttons[next]?.focus();
   }

   const percent = progress === null ? 0 : Math.round(progress.value * 100);

   return (
      <>
         <h1 className="wizard__title">Pick your starter effects</h1>
         <p className="wizard__text">
            Choose a curated pack to install right now. Smaller packs compile in just a few seconds — you can always add
            individual effects later in Effects.
         </p>

         <div className="pack-grid" role="radiogroup" aria-label="Starter effect packs" onKeyDown={moveChoice}>
            {CURATED_PACKS.map((pack) => {
               const stats = packInstallStats(catalog, installed, pack);
               const selected = pack.id === chosenId;
               const alreadyDone = pack.id !== "minimal" && stats.total > 0 && stats.missing.length === 0;
               return (
                  <button
                     key={pack.id}
                     type="button"
                     role="radio"
                     aria-checked={selected}
                     tabIndex={selected ? 0 : -1}
                     disabled={installing}
                     className={`pack-card${selected ? " pack-card--active" : ""}`}
                     onClick={() => setChosenId(pack.id)}
                  >
                     <div className="pack-card__head">
                        <span className="pack-card__title">
                           {pack.id === "essentials" ? <RiSparklingLine size={15} aria-hidden="true" /> : null}
                           {pack.title}
                        </span>
                        {alreadyDone ? (
                           <span className="pack-card__badge pack-card__badge--ok">
                              <RiCheckLine size={12} aria-hidden="true" /> Installed
                           </span>
                        ) : pack.badge ? (
                           <span className="pack-card__badge">{pack.badge}</span>
                        ) : null}
                     </div>
                     <p className="pack-card__summary">{pack.summary}</p>
                     <p className="pack-card__includes">
                        <span>Includes:</span> {pack.highlights.join(", ")}
                     </p>
                     <div className="pack-card__meta">
                        <span>{pack.compileHint}</span>
                        {stats.total > 0 ? <span>{stats.total} {stats.total === 1 ? "file" : "files"}</span> : null}
                     </div>
                  </button>
               );
            })}
         </div>

         {progress !== null ? (
            <div className="progress-bar pack-progress" role="progressbar" aria-label="Installing starter pack" aria-valuemin={0} aria-valuemax={100} aria-valuenow={percent}>
               <div className="progress-bar__head">
                  <span>{progress.message}</span>
                  <span>{percent}%</span>
               </div>
               <div className="progress-bar__track">
                  <span className="progress-bar__fill" style={{ width: `${percent}%` }} />
               </div>
            </div>
         ) : null}

         {error ? <div className="banner banner--bad" role="alert">{error}</div> : null}

         <div className="wizard__actions">
            <button type="button" className="button" disabled={installing} onClick={onBack}>
               <RiArrowLeftLine size={14} aria-hidden="true" />
               Back
            </button>
            <span className="wizard__spacer" />
            {needsDownload ? (
               <button type="button" className="button" disabled={installing} onClick={onNext}>
                  Skip for now
               </button>
            ) : null}
            <button type="button" className="button button--primary" disabled={installing || loading} onClick={() => void handleContinue()}>
               {loading ? (
                  <>
                     <span className="spinner" aria-hidden="true" />
                     Loading…
                  </>
               ) : installing ? (
                  <>
                     <span className="spinner" aria-hidden="true" />
                     Installing…
                  </>
               ) : needsDownload ? (
                  <>
                     <RiDownloadLine size={14} aria-hidden="true" />
                     Install {chosenPack.title}
                  </>
               ) : (
                  <>
                     Continue
                     <RiArrowRightLine size={14} aria-hidden="true" />
                  </>
               )}
            </button>
         </div>
      </>
   );
}

export function Onboarding({ onKitChanged, onDone }: OnboardingProps) {
   const [step, setStep] = useState(0);
   const [bundled, setBundled] = useState(false);

   useEffect(() => {
      void appInfo().then((info) => setBundled(info.bundledKit === true)).catch(() => undefined);
   }, []);

   const steps = bundled ? BUNDLED_STEPS : FULL_STEPS;
   // Logical steps: 0 = Welcome, 1 = Kit (non-bundled only), 2 = Effects, 3 = Ready
   const next = () => setStep((current) => {
      if (bundled && current === 0) return 2;
      return Math.min(current + 1, 3);
   });
   const back = () => setStep((current) => {
      if (bundled && current === 2) return 0;
      return Math.max(current - 1, 0);
   });
   const displayStep = bundled ? (step === 0 ? 0 : step === 2 ? 1 : 2) : step;

   return (
      <WizardShell steps={steps} step={displayStep} contentKey={String(step)} label="Welcome to PrismShade" overlay wide={step === 0 || step === 2}>
         {step === 0 ? (
            <div className="welcome">
               <div className="welcome__copy">
                  <p className="welcome__eyebrow">PrismShade for Windows</p>
                  <h1 className="wizard__title wizard__title--big">A new look for your next game.</h1>
                  <p className="wizard__text">
                     Real-time shaders for Roblox: bloom, reflections, ambient occlusion and color grading, tuned right
                     here in the launcher.
                  </p>
                  <p className="wizard__text">
                     {bundled
                        ? "Everything is bundled and ready. Next, pick a starter effect pack."
                        : "First, let’s point PrismShade at your kit folder, then pick a starter effect pack."}
                  </p>
                  <div className="wizard__actions">
                     <button type="button" className="button button--primary" onClick={next}>
                        Get started <RiArrowRightLine size={15} aria-hidden="true" />
                     </button>
                  </div>
               </div>
               <ShaderShowcase />
            </div>
         ) : null}
         {step === 1 ? <KitStep onChanged={onKitChanged} onNext={next} /> : null}
         {step === 2 ? <EffectsStep onBack={back} onNext={next} /> : null}
         {step === 3 ? (
            <>
               <DrawnCheck />
               <h1 className="wizard__title wizard__title--big">You’re ready.</h1>
               <p className="wizard__text">
                  Press <strong>Start PrismShade</strong> on Home, then join any <strong>3D experience</strong> in Roblox.
                  Shaders activate automatically once 3D rendering begins.
               </p>
               <p className="wizard__text">
                  Press <kbd>Home</kbd> in-game to open the PrismShade menu and toggle your effects.
               </p>
               <div className="wizard__actions">
                  <button type="button" className="button button--primary" onClick={onDone}>
                     Let’s go
                  </button>
               </div>
            </>
         ) : null}
      </WizardShell>
   );
}
