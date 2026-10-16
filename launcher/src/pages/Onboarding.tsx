import { RiArrowRightLine, RiCheckLine, RiErrorWarningFill, RiEyeLine, RiFolderOpenLine, RiStackLine, RiWindowsFill } from "@remixicon/react";
import { motion } from "motion/react";
import { useEffect, useState } from "react";

import { appInfo, chooseKitFolder, kitStatus, openPlace, setKitDir, type AppInfo, type KitStatus, type Settings } from "../api";
import { AccentPicker, Segmented } from "../components/controls";
import { DrawnCheck, WizardShell } from "../components/WizardShell";
import type { Quality } from "../api";

interface OnboardingProps {
   settings: Settings;
   onChange: (settings: Settings) => void;
   onKitChanged: () => void;
   onDone: () => void;
}

const STEPS = ["Welcome", "How it works", "Make it yours", "Your kit", "ReShade", "Ready"] as const;

const QUALITY: readonly { value: Quality; label: string }[] = [
   { value: "high", label: "High" },
   { value: "balanced", label: "Balanced" },
   { value: "low", label: "Low" },
];

const IDEAS = {
   hidden: {},
   shown: { transition: { staggerChildren: 0.09, delayChildren: 0.1 } },
} as const;

const IDEA = {
   hidden: { opacity: 0, y: 14 },
   shown: { opacity: 1, y: 0, transition: { type: "spring", stiffness: 320, damping: 30 } },
} as const;

function Idea({ icon, title, text }: { icon: React.ReactNode; title: string; text: string }) {
   return (
      <motion.li className="idea" variants={IDEA}>
         <span className="idea__icon" aria-hidden="true">
            {icon}
         </span>
         <span>
            <span className="idea__title">{title}</span>
            <span className="idea__text">{text}</span>
         </span>
      </motion.li>
   );
}

function Next({ onNext, label = "Continue" }: { onNext: () => void; label?: string }) {
   return (
      <div className="wizard__actions">
         <span className="wizard__spacer" />
         <button type="button" className="button button--primary" onClick={onNext}>
            {label}
            <RiArrowRightLine size={14} aria-hidden="true" />
         </button>
      </div>
   );
}

function KitStep({ onChanged, onNext }: { onChanged: () => void; onNext: () => void }) {
   const [info, setInfo] = useState<AppInfo | null>(null);
   const [kit, setKit] = useState<KitStatus | null>(null);
   const [problem, setProblem] = useState<string | null>(null);

   useEffect(() => {
      void appInfo().then(setInfo);
      void kitStatus().then(setKit);
   }, []);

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
            The kit is the folder you extracted from the PrismShade download. It holds the watcher, the overlay and the menu.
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

function ReshadeStep({ onNext }: { onNext: () => void }) {
   const [kit, setKit] = useState<KitStatus | null>(null);

   useEffect(() => {
      void kitStatus().then(setKit);
   }, []);

   const ready = kit?.reshade === true;
   const optional = kit?.nvidia === true;

   return (
      <>
         <h1 className="wizard__title">ReShade runs the effects</h1>
         <p className="wizard__text">
            Install ReShade for the kit&apos;s overlay once. Use the download with full add-on support and choose DirectX 10/11/12.
            ReShade and its effect packs are not bundled.
         </p>
         <div className={`check${ready ? " check--ok" : optional ? "" : " check--bad"}`}>
            {ready ? <RiCheckLine size={20} aria-hidden="true" /> : <RiErrorWarningFill size={20} aria-hidden="true" />}
            <span>
               {ready
                  ? "ReShade is installed beside the overlay."
                  : optional
                    ? "Optional for the NVIDIA kit."
                    : kit?.dir == null
                      ? "Choose the kit folder first."
                      : "ReShade is not installed for this kit yet."}
            </span>
         </div>
         <div className="wizard__actions">
            <button type="button" className="button" onClick={() => void openPlace("reshade")}>
               Get ReShade
            </button>
            <button type="button" className="button" onClick={() => void kitStatus().then(setKit)}>
               Check again
            </button>
            <span className="wizard__spacer" />
            <button type="button" className="button button--primary" onClick={onNext}>
               {ready ? "Continue" : "Skip for now"}
               <RiArrowRightLine size={14} aria-hidden="true" />
            </button>
         </div>
      </>
   );
}

export function Onboarding({ settings, onChange, onKitChanged, onDone }: OnboardingProps) {
   const [step, setStep] = useState(0);
   const next = () => setStep((current) => Math.min(current + 1, STEPS.length - 1));

   return (
      <WizardShell steps={STEPS} step={step} contentKey={String(step)} label="Welcome to PrismShade" overlay>
         {step === 0 ? (
            <>
               <h1 className="wizard__title wizard__title--big">Welcome to PrismShade</h1>
               <p className="wizard__text">Colour and lighting effects over Roblox on Windows. This takes about a minute.</p>
               <div className="wizard__actions wizard__actions--center">
                  <button type="button" className="button button--primary" onClick={next}>
                     Get started
                     <RiArrowRightLine size={14} aria-hidden="true" />
                  </button>
               </div>
            </>
         ) : null}

         {step === 1 ? (
            <>
               <h1 className="wizard__title">How it works</h1>
               <motion.ul className="ideas" variants={IDEAS} initial="hidden" animate="shown">
                  <Idea
                     icon={<RiWindowsFill size={20} />}
                     title="Nothing is loaded into Roblox"
                     text="PrismShade captures the Roblox window from outside and draws your effects on top, so Roblox itself is left alone."
                  />
                  <Idea
                     icon={<RiStackLine size={20} />}
                     title="ReShade does the drawing"
                     text="Your effects, presets and settings are ReShade's, with PrismShade's menu on top to pick them."
                  />
                  <Idea
                     icon={<RiEyeLine size={20} />}
                     title="No depth effects"
                     text="From a window capture there is no depth, so ambient occlusion, reflections and depth of field do not work. Colour effects do."
                  />
               </motion.ul>
               <Next onNext={next} />
            </>
         ) : null}

         {step === 2 ? (
            <>
               <h1 className="wizard__title">Make it yours</h1>
               <p className="wizard__text">You can change these later in Settings.</p>
               <div className="wizard__choices">
                  <div className="wizard__choice">
                     <span className="wizard__choice-label">Accent colour</span>
                     <AccentPicker value={settings.accent} onChange={(accent) => onChange({ ...settings, accent })} />
                  </div>
                  <div className="wizard__choice">
                     <span className="wizard__choice-label">Shader quality</span>
                     <Segmented
                        label="Shader quality"
                        value={settings.quality}
                        options={QUALITY}
                        onChange={(quality) => onChange({ ...settings, quality })}
                     />
                  </div>
               </div>
               <Next onNext={next} />
            </>
         ) : null}

         {step === 3 ? <KitStep onChanged={onKitChanged} onNext={next} /> : null}
         {step === 4 ? <ReshadeStep onNext={next} /> : null}

         {step === STEPS.length - 1 ? (
            <>
               <DrawnCheck />
               <h1 className="wizard__title wizard__title--big">You are ready</h1>
               <p className="wizard__text">Press Start PrismShade on Home, open Roblox, then open the overlay.</p>
               <div className="wizard__actions wizard__actions--center">
                  <button type="button" className="button button--primary" onClick={onDone}>
                     Open Home
                  </button>
               </div>
            </>
         ) : null}
      </WizardShell>
   );
}
