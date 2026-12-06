import { RiArrowRightLine, RiBrushLine, RiPlayFill, RiRefreshLine, RiStopFill } from "@remixicon/react";
import { AnimatePresence, motion } from "motion/react";
import { useEffect, useState } from "react";

import {
   chooseKitFolder,
   onOffsetsProgress,
   openOverlay,
   openPlace,
   setKitDir,
   startSession,
   stopSession,
   updateOffsets,
   type Accent,
   type KitStatus,
   type OffsetsStatus,
   type RobloxStatus,
   type SessionStatus,
} from "../api";
import { PALETTES, useAppearance } from "../appearance";
import { fromHex, type Rgb } from "../colour";
import { AccentPicker } from "../components/controls";
import { Greeting } from "../components/Greeting";
import { Magnetic } from "../components/Magnetic";
import type { Page } from "../components/Sidebar";
import { PrismField } from "../components/PrismField";
import { SetupList } from "../components/SetupList";
import { heroFor, stepsFor, type Action, type Tone } from "../status";

interface HomeProps {
   kit: KitStatus;
   roblox: RobloxStatus | null;
   session: SessionStatus;
   offsets: OffsetsStatus | null;
   accent: Accent;
   onAccent: (accent: Accent) => void;
   onRefresh: () => void;
   onNavigate: (page: Page) => void;
   autoBootRoblox?: boolean;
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

export function Home({ kit, roblox, session, offsets, accent, onAccent, onRefresh, onNavigate, autoBootRoblox = false }: HomeProps) {
   const [busy, setBusy] = useState(false);
   const [offsetsBusy, setOffsetsBusy] = useState(false);
   const [offsetsNote, setOffsetsNote] = useState<string | null>(null);

   useEffect(() => {
      let stop: (() => void) | null = null;

      void onOffsetsProgress((message) => setOffsetsNote(message)).then((unlisten) => {
         stop = unlisten;
      });

      return () => stop?.();
   }, []);
   const [problem, setProblem] = useState<string | null>(null);
   const hero = heroFor(kit, session, autoBootRoblox);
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

   async function refreshOffsets() {
      setProblem(null);
      setOffsetsBusy(true);
      setOffsetsNote(null);

      try {
         await updateOffsets();
      } catch (failure) {
         setProblem(String(failure));
      } finally {
         setOffsetsBusy(false);
         onRefresh();
      }
   }

   const browsing = session.reading.stage === "rendering";
   const actionable = browsing || hero.action.kind !== "none";

   return (
      <div className="home">
         <Greeting
            subtitle={hero.text}
            aside={
               <div className="accent-inline">
                  <span className="accent-inline__label">Accent</span>
                  <AccentPicker value={accent} onChange={onAccent} />
               </div>
            }
         />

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
                     <h2 className="stage__title">{session.reading.stage === "failed" ? "Let’s get you connected." : session.reading.stage === "rendering" ? "You’re all set." : session.running.injector ? "We’ll take it from here." : "Your next look starts here."}</h2>
                     <p className="stage__text">{hero.text}</p>
                  </motion.div>
               </AnimatePresence>
               <div className="stage__actions">
                  <Magnetic className="play" disabled={!actionable || busy} onClick={() => browsing ? onNavigate("shaders") : void run(hero.action)}>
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
                           {busy ? "Working" : browsing ? "Browse effects" : hero.action.label}
                        </motion.span>
                     </AnimatePresence>
                  </Magnetic>
                  <AnimatePresence>
                     {offsets ? (
                        <motion.button
                           type="button"
                           className="button button--ghost"
                           disabled={busy || offsetsBusy}
                           title={offsets.outdated
                              ? "Boots Roblox hidden, reads the offsets, then closes it"
                              : "Offsets are current; this re-reads them anyway"}
                           initial={{ opacity: 0, x: -8 }}
                           animate={{ opacity: 1, x: 0 }}
                           exit={{ opacity: 0, x: -8 }}
                           whileTap={{ scale: 0.96 }}
                           onClick={() => void refreshOffsets()}
                        >
                           <RiRefreshLine size={14} aria-hidden="true" />
                           {offsetsBusy ? "Updating" : "Update offsets"}
                        </motion.button>
                     ) : null}
                  </AnimatePresence>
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
               {offsetsNote !== null ? (
                  <p className="offsets-note" role="status">
                     {offsetsNote}
                  </p>
               ) : null}
            </div>
         </motion.section>

         {problem !== null ? (
            <p className="banner banner--bad" role="alert">
               {problem}
            </p>
         ) : null}

         <section className="home-shortcuts" aria-label="Make your look">
            <button className="home-shortcut" type="button" onClick={() => onNavigate("shaders")}>
               <span className="home-shortcut__icon" aria-hidden="true"><RiBrushLine size={24} /></span>
               <span><strong>Find your look</strong><span>Color grading, sharpen and vignette are included. Add more whenever you like.</span></span>
               <RiArrowRightLine size={22} aria-hidden="true" />
            </button>
            <div className="home-shortcut home-shortcut--key">
               <kbd>Home</kbd>
               <span><strong>Your controls, in game</strong><span>Press Home to open PrismShade. Pick an effect, then make it your own.</span></span>
            </div>
         </section>

         <details className="home-details">
            <summary>Check my setup <span>{steps.filter((step) => step.state === "ok").length} of {steps.length} ready</span></summary>
            <SetupList steps={steps} onAction={(action) => void run(action)} />
            {launchers.filter((launcher) => launcher.found).length > 0 ? (
               <p className="muted">Works with {launchers.filter((launcher) => launcher.found).map((launcher) => launcher.name).join(", ")} and the Roblox app.</p>
            ) : null}
            <button className="button button--ghost" type="button" onClick={() => onNavigate("diagnostics")}>Something not working? Open diagnostics</button>
         </details>

      </div>
   );
}
