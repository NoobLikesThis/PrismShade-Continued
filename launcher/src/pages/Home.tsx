import { RiArrowRightLine, RiInformationFill, RiPlayFill, RiStopFill } from "@remixicon/react";
import { AnimatePresence, motion } from "motion/react";
import { useState } from "react";

import {
   chooseKitFolder,
   openOverlay,
   openPlace,
   setKitDir,
   startSession,
   stopSession,
   type KitStatus,
   type RobloxStatus,
   type SessionStatus,
} from "../api";
import { PALETTES, useAppearance } from "../appearance";
import { fromHex, type Rgb } from "../colour";
import { Magnetic } from "../components/Magnetic";
import { PrismField } from "../components/PrismField";
import { SetupList } from "../components/SetupList";
import { heroFor, NO_DEPTH, stepsFor, type Action, type Tone } from "../status";

interface HomeProps {
   kit: KitStatus;
   roblox: RobloxStatus | null;
   session: SessionStatus;
   onRefresh: () => void;
}

const TONE_TINTS: Record<Exclude<Tone, "idle">, Rgb> = {
   live: { r: 82, g: 214, b: 160 },
   warn: { r: 233, g: 187, b: 82 },
   bad: { r: 240, g: 112, b: 95 },
};

function useTint(tone: Tone): Rgb {
   const { accent } = useAppearance();

   return tone === "idle" ? fromHex(PALETTES[accent][2]) : TONE_TINTS[tone];
}

const RISE = (delay: number) =>
   ({
      initial: { opacity: 0, y: 14 },
      animate: { opacity: 1, y: 0 },
      transition: { type: "spring", stiffness: 260, damping: 30, delay },
   }) as const;

export function Home({ kit, roblox, session, onRefresh }: HomeProps) {
   const [busy, setBusy] = useState(false);
   const [problem, setProblem] = useState<string | null>(null);
   const hero = heroFor(kit, session);
   const tint = useTint(hero.tone);
   const steps = stepsFor(kit, roblox, session);
   const launchers = roblox?.install.launchers ?? [];

   async function run(action: Action) {
      setProblem(null);
      setBusy(true);

      try {
         if (action.kind === "chooseKit") {
            const folder = await chooseKitFolder();

            if (folder !== null) {
               await setKitDir(folder);
            }
         } else if (action.kind === "getReshade") {
            await openPlace("reshade");
         } else if (action.kind === "start") {
            await startSession();
         } else if (action.kind === "openOverlay") {
            await openOverlay();
         }
      } catch (failure) {
         setProblem(String(failure));
      } finally {
         setBusy(false);
         onRefresh();
      }
   }

   async function stop() {
      setProblem(null);
      setBusy(true);

      try {
         await stopSession();
      } catch (failure) {
         setProblem(String(failure));
      } finally {
         setBusy(false);
         onRefresh();
      }
   }

   const actionable = hero.action.kind !== "none";

   return (
      <div className="home">
         <header className="page-head">
            <h1 className="page-title">Home</h1>
            <p className="page-meta">PrismShade for Roblox</p>
         </header>

         <motion.section className="stage" data-tone={hero.tone} {...RISE(0.02)}>
            <PrismField energy={hero.energy} tint={tint} className="stage__field" />
            <div className="stage__shade" />
            <div className="stage__content">
               <AnimatePresence mode="wait" initial={false}>
                  <motion.div
                     key={`${hero.kicker}:${hero.action.kind}`}
                     className="stage__copy"
                     initial={{ opacity: 0, y: 10, filter: "blur(4px)" }}
                     animate={{ opacity: 1, y: 0, filter: "blur(0px)" }}
                     exit={{ opacity: 0, y: -8, filter: "blur(4px)" }}
                     transition={{ duration: 0.2, ease: [0.22, 1, 0.36, 1] }}
                  >
                     <p className="stage__kicker">
                        <span className="stage__dot" aria-hidden="true" />
                        {hero.kicker}
                     </p>
                     <h2 className="stage__title">Roblox</h2>
                     <p className="stage__text">{hero.text}</p>
                  </motion.div>
               </AnimatePresence>
               <div className="stage__actions">
                  <Magnetic className="play" disabled={!actionable || busy} onClick={() => void run(hero.action)}>
                     {hero.action.kind === "openOverlay" || hero.action.kind === "start" ? (
                        <RiPlayFill size={18} aria-hidden="true" />
                     ) : (
                        <RiArrowRightLine size={18} aria-hidden="true" />
                     )}
                     <AnimatePresence mode="wait" initial={false}>
                        <motion.span
                           key={hero.action.label}
                           initial={{ opacity: 0, y: 6 }}
                           animate={{ opacity: 1, y: 0 }}
                           exit={{ opacity: 0, y: -6 }}
                           transition={{ duration: 0.12 }}
                        >
                           {busy ? "Working" : hero.action.label}
                        </motion.span>
                     </AnimatePresence>
                  </Magnetic>
                  <AnimatePresence>
                     {hero.canStop ? (
                        <motion.button
                           type="button"
                           className="button button--ghost"
                           disabled={busy}
                           initial={{ opacity: 0, x: -8 }}
                           animate={{ opacity: 1, x: 0 }}
                           exit={{ opacity: 0, x: -8 }}
                           whileTap={{ scale: 0.96 }}
                           onClick={() => void stop()}
                        >
                           <RiStopFill size={14} aria-hidden="true" />
                           Stop
                        </motion.button>
                     ) : null}
                  </AnimatePresence>
               </div>
            </div>
         </motion.section>

         {problem !== null ? (
            <p className="banner banner--bad" role="alert">
               {problem}
            </p>
         ) : null}

         <motion.section aria-label="Setup" {...RISE(0.1)}>
            <h2 className="label">
               <span>Setup</span>
               <span className="label__count">
                  {String(steps.filter((step) => step.state === "ok").length).padStart(2, "0")}/{String(steps.length).padStart(2, "0")}
               </span>
            </h2>
            <SetupList steps={steps} onAction={(action) => void run(action)} />
         </motion.section>

         <motion.section aria-label="Launchers" {...RISE(0.16)}>
            <h2 className="label">
               <span>Roblox launchers</span>
            </h2>
            <ul className="chips">
               {launchers.map((launcher) => (
                  <li key={launcher.name} className="chip" data-found={launcher.found}>
                     <span className="chip__mark" aria-hidden="true" />
                     {launcher.name}
                     <span className="chip__state">{launcher.found ? "Found" : "Not installed"}</span>
                  </li>
               ))}
            </ul>
            <p className="muted chips__note">PrismShade follows the Roblox window, so it works with whichever launcher you use.</p>
         </motion.section>

         <motion.p className="notice" {...RISE(0.22)}>
            <RiInformationFill size={16} aria-hidden="true" />
            {NO_DEPTH}
         </motion.p>
      </div>
   );
}
