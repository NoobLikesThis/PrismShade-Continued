import { RiArrowRightLine, RiCheckLine, RiFolderOpenLine } from "@remixicon/react";
import { useEffect, useState } from "react";

import { appInfo, chooseKitFolder, kitStatus, setKitDir, type AppInfo, type KitStatus, type Settings } from "../api";
import { DrawnCheck, WizardShell } from "../components/WizardShell";

interface OnboardingProps {
   settings: Settings;
   onChange: (settings: Settings) => void;
   onKitChanged: () => void;
   onDone: () => void;
}

const STEPS = ["Welcome", "Your folder", "Ready"] as const;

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
      });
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

   const found = kit?.dir !== null && kit?.injector === true;

   return (
      <>
         <h1 className="wizard__title">Find your PrismShade kit</h1>
         <p className="wizard__text">
            The kit is the folder you extracted from the PrismShade download. It has everything needed to get started, including the menu and starter effects.
         </p>
         <div className={`check${found ? " check--ok" : problem !== null ? " check--bad" : ""}`}>
            {found ? <RiCheckLine size={20} aria-hidden="true" /> : <RiFolderOpenLine size={20} aria-hidden="true" />}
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


export function Onboarding({ onKitChanged, onDone }: OnboardingProps) {
   const [step, setStep] = useState(0);
   const [bundled, setBundled] = useState(false);
   useEffect(() => { void appInfo().then((info) => setBundled(info.bundledKit === true)); }, []);
   const next = () => setStep((current) => bundled ? 2 : Math.min(current + 1, STEPS.length - 1));
   return (
      <WizardShell steps={bundled ? ["Welcome", "Ready"] : STEPS} step={bundled && step === 2 ? 1 : step} contentKey={String(step)} label="Welcome to PrismShade" overlay>
         {step === 0 ? <>
            <h1 className="wizard__title wizard__title--big">A new look for your next game.</h1>
            <p className="wizard__text">Welcome to PrismShade. Color grading, sharpen and vignette are included, so you can start playing with your look right away.</p>
            <p className="wizard__text">{bundled ? "Everything is included and ready. You can choose colors and change launcher settings later." : "You can choose colors and change launcher settings later. First, let's find your folder."}</p>
            <div className="wizard__actions">
               <button type="button" className="button button--primary" onClick={next}>Get started <RiArrowRightLine size={16} aria-hidden="true" /></button>
            </div>
         </> : null}
         {step === 1 ? <KitStep onChanged={onKitChanged} onNext={next} /> : null}
         {step === 2 ? <>
            <DrawnCheck />
            <h1 className="wizard__title wizard__title--big">You're ready.</h1>
            <p className="wizard__text">Start PrismShade from Home, then open Roblox. The overlay starts automatically when your game is ready.</p>
            <p className="wizard__text">Press <kbd>Home</kbd> in Roblox to choose your effects. That's it.</p>
            <div className="wizard__actions"><button type="button" className="button button--primary" onClick={onDone}>Let's go</button></div>
         </> : null}
      </WizardShell>
   );
}
