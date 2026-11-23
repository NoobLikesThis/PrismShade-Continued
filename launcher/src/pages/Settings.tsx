import { RiFolderOpenLine, RiResetLeftLine } from "@remixicon/react";
import { motion } from "motion/react";
import { useEffect, useState } from "react";

import {
   appInfo,
   chooseKitFolder,
   openPlace,
   robloxTargets,
   setKitDir,
   type Animations,
   type AppInfo,
   type KitStatus,
   type Place,
   type RobloxTarget,
   type Quality,
   type Settings as SettingsValues,
} from "../api";
import { AccentPicker, Segmented, Toggle } from "../components/controls";
import { Dropdown } from "../components/Dropdown";
import { Logo } from "../components/Logo";

interface SettingsProps {
   settings: SettingsValues;
   kit: KitStatus;
   onChange: (settings: SettingsValues) => void;
   onKitChanged: () => void;
   onRestartOnboarding: () => void;
}

const ANIMATIONS: readonly { value: Animations; label: string }[] = [
   { value: "full", label: "Full" },
   { value: "reduced", label: "Reduced" },
];

const QUALITY: readonly { value: Quality; label: string }[] = [
   { value: "high", label: "High" },
   { value: "balanced", label: "Balanced" },
   { value: "low", label: "Low" },
];

const PREFS = {
   hidden: {},
   shown: { transition: { staggerChildren: 0.06 } },
} as const;

const SECTION = {
   hidden: { opacity: 0, y: 14 },
   shown: { opacity: 1, y: 0, transition: { type: "spring", stiffness: 300, damping: 32 } },
} as const;

function Section({ title, children }: { title: string; children: React.ReactNode }) {
   return (
      <motion.section className="prefs__section" variants={SECTION}>
         <h2 className="prefs__heading">{title}</h2>
         <div className="prefs__card">{children}</div>
      </motion.section>
   );
}

function Row({ title, text, children }: { title: string; text?: string; children: React.ReactNode }) {
   return (
      <div className="prefs__row">
         <div className="prefs__label">
            <h3 className="prefs__title">{title}</h3>
            {text !== undefined ? <p className="prefs__text">{text}</p> : null}
         </div>
         <div className="prefs__control">{children}</div>
      </div>
   );
}

export function Settings({ settings, kit, onChange, onKitChanged, onRestartOnboarding }: SettingsProps) {
   const [info, setInfo] = useState<AppInfo | null>(null);
   const [robloxOptions, setRobloxOptions] = useState<RobloxTarget[]>([]);
   const [problem, setProblem] = useState<string | null>(null);

   useEffect(() => {
      appInfo()
         .then(setInfo)
         .catch((failure: unknown) => setProblem(String(failure)));
      robloxTargets()
         .then(setRobloxOptions)
         .catch(() => setRobloxOptions([]));
   }, []);

   const update = (change: Partial<SettingsValues>) => onChange({ ...settings, ...change });
   const bundled = info?.bundledKit ?? false;
   // On when either half is: that is what "they come on together" means to the switch.
   const qualityEnhancer = settings.outputScale !== "off" || settings.frameGeneration;

   async function changeKit() {
      try {
         setProblem(null);

         const folder = await chooseKitFolder();

         if (folder !== null) {
            await setKitDir(folder);
            onKitChanged();
         }
      } catch (failure) {
         setProblem(String(failure));
      }
   }

   async function open(place: Place) {
      try {
         setProblem(null);
         await openPlace(place);
      } catch (failure) {
         setProblem(String(failure));
      }
   }

   return (
      <motion.div className="prefs" variants={PREFS} initial="hidden" animate="shown">
         <header className="prefs__head">
            <h1 className="page-title">Settings</h1>
         </header>

         <Section title="Appearance">
            <Row title="Accent colour" text="Used for buttons, highlights and the shader behind the app.">
               <AccentPicker value={settings.accent} onChange={(accent) => update({ accent })} />
            </Row>
            <Row title="Animated background" text="A slow shader behind the whole app. Turn it off to save power.">
               <Toggle
                  label="Animated background"
                  checked={settings.animatedBackground}
                  onChange={(animatedBackground) => update({ animatedBackground })}
               />
            </Row>
            <Row title="Animations" text="Reduced keeps the interface still: no sliding, fading or moving shaders.">
               <Segmented
                  label="Animations"
                  value={settings.animations}
                  options={ANIMATIONS}
                  onChange={(animations) => update({ animations })}
               />
            </Row>
            <Row
               title="Launcher visuals"
               text="Balanced draws smaller shaders so the game keeps the GPU. Low turns the shaders off."
            >
               <Segmented label="Launcher visuals" value={settings.quality} options={QUALITY} onChange={(quality) => update({ quality })} />
            </Row>
         </Section>

         <Section title="PrismShade kit">
            {/* A self-contained build carries its kit inside itself; offering to
                point it somewhere else is offering to break what it shipped as. */}
            {bundled ? (
               <Row title="Kit folder" text="Built in. This copy carries its own kit and unpacks it on first run, so there is nothing to choose.">
                  <span className="pill">Built in</span>
               </Row>
            ) : (
               <Row title="Kit folder" text={kit.dir ?? "No folder chosen yet."}>
                  <button type="button" className="button" onClick={() => void changeKit()}>
                     <RiFolderOpenLine size={14} aria-hidden="true" />
                     Change
                  </button>
               </Row>
            )}
            <Row title="Open a folder" text="Presets and effects live beside the overlay, where ReShade put them.">
               <button type="button" className="button" onClick={() => void open("kit")}>
                  Kit
               </button>
               <button type="button" className="button" onClick={() => void open("presets")}>
                  Presets
               </button>
               <button type="button" className="button" onClick={() => void open("shaders")}>
                  Effects
               </button>
               <button type="button" className="button" onClick={() => void open("logs")}>
                  Logs
               </button>
            </Row>
            <Row title="Close Roblox with PrismShade" text="Off by default: stopping PrismShade leaves the game running. On, the game closes when PrismShade does - the way a console launcher behaves.">
               <Toggle
                  label="Close Roblox with PrismShade"
                  checked={settings.closeRobloxWithApp}
                  onChange={(closeRobloxWithApp) => update({ closeRobloxWithApp })}
               />
            </Row>
            <Row title="Start with the launcher" text="Start the PrismShade watcher when this app opens. Off by default: pressing Start is what puts the controller in the tray.">
               <Toggle
                  label="Start with the launcher"
                  checked={settings.startWatcherWithApp}
                  onChange={(startWatcherWithApp) => update({ startWatcherWithApp })}
               />
            </Row>
            <Row title="Boot Roblox with Start" text="Start boots Roblox first, through the bootstrapper it finds (Bloxstrap, Fishstrap, Froststrap, Voidstrap) so the version and settings you actually use come up, then brings PrismShade in behind it. Off by default: with it off, Start does what it always did and waits for a client you opened yourself.">
               <Toggle
                  label="Boot Roblox with Start"
                  checked={settings.autoLaunchRoblox}
                  onChange={(autoLaunchRoblox) => update({ autoLaunchRoblox })}
               />
            </Row>
            <Row
               title="Roblox to open"
               text={
                  robloxOptions.length === 0
                     ? "No Roblox install found for this account yet. Install Roblox or a bootstrapper and the choices appear here."
                     : "Which Roblox Start boots, when Boot Roblox with Start is on. Only Roblox's own client and the bootstrappers installed for this account are listed, and the path is checked again at launch, so nothing else can be started from here."
               }
            >
               <Dropdown
                  label="Roblox to open"
                  value={settings.robloxTarget ?? ""}
                  disabled={robloxOptions.length === 0 || !settings.autoLaunchRoblox}
                  groups={[
                     { label: "Automatic", options: [{ value: "", label: "Automatic" }] },
                     ...(robloxOptions.some((target) => target.kind === "bootstrapper")
                        ? [
                             {
                                label: "Bootstrappers",
                                options: robloxOptions
                                   .filter((target) => target.kind === "bootstrapper")
                                   .map((target) => ({ value: target.id, label: target.label })),
                             },
                          ]
                        : []),
                     ...(robloxOptions.some((target) => target.kind === "client")
                        ? [
                             {
                                label: "Installed versions",
                                options: robloxOptions
                                   .filter((target) => target.kind === "client")
                                   .map((target) => ({ value: target.id, label: target.label })),
                             },
                          ]
                        : []),
                  ]}
                  onChange={(next) => update({ robloxTarget: next === "" ? null : next })}
               />
            </Row>
            {/* One switch for the pair, because they are asked for together: a sharper
                picture and a smoother one. Inside, each keeps its own control for the
                people who want only one of them. */}
            <Row
               title="Quality enhancer"
               text="Turns on the two things that make the picture better rather than different: a sharpened upscale of the captured frame, and an interpolated frame between each real one. Each has its own control below; this switch is what turns them on together."
            >
               <Toggle
                  label="Quality enhancer"
                  checked={qualityEnhancer}
                  onChange={(enhanced) => {
                     if (enhanced) {
                        update({
                           outputScale: settings.outputScale === "off" ? "p1080" : settings.outputScale,
                           frameGeneration: true,
                        });
                     } else {
                        update({ outputScale: "off", frameGeneration: false });
                     }
                  }}
               />
            </Row>
            <Row title="Output scale" text="Supersampling: the overlay renders above the game's window and Present scales the result down, so the effect chain works at the higher resolution. Costs one extra draw, nothing in the client.">
               <Segmented
                  label="Output scale"
                  value={settings.outputScale}
                  options={[
                     { value: "off", label: "Off" },
                     { value: "p1080", label: "1080p" },
                     { value: "p1440", label: "1440p" },
                     { value: "p2160", label: "4K" },
                  ]}
                  onChange={(outputScale) =>
                     update({ outputScale, frameGeneration: outputScale === "off" ? settings.frameGeneration : true })
                  }
               />
            </Row>
            {settings.outputScale === "p2160" ? (
               <p className="muted">
                  4K supersampling only does anything when the display is smaller than 4K. On a 4K window it is a
                  no-op; on a 1080p or 1440p window it renders the chain at 4K and the display throws most of it
                  away, at four times the pixel cost.
               </p>
            ) : null}
            {settings.outputScale === "p1440" ? (
               <p className="muted">
                  Supersamples on a 1080p or 1440p window; on a 1440p window it is a no-op. The cost is a full
                  1440p render.
               </p>
            ) : null}
            <Row title="Frame generation" text="Presents an interpolated frame before each real one, so the display sees two per captured frame. Capped at 2x: it blends the previous frame in, which smooths panning and shows a double image on fast motion. Costs one frame of latency by construction.">
               <Toggle
                  label="Frame generation"
                  checked={settings.frameGeneration}
                  onChange={(frameGeneration) => update({ frameGeneration })}
               />
            </Row>
            <Row
               title="Capture frame rate"
               text="The rate takes are written at. Depth is recorded at the same rate either way, and every frame carries both. 60 is twice the colour video of 30, and 120 is twice that again: a 120 fps take at 1080p can run past 1 GB a minute on a detailed scene, so pick it when you have the disk and the scene cares."
            >
               <Segmented
                  label="Capture frame rate"
                  value={settings.captureFps}
                  options={[
                     { value: "thirty", label: "30" },
                     { value: "sixty", label: "60" },
                     { value: "oneTwenty", label: "120" },
                  ]}
                  onChange={(captureFps) => update({ captureFps })}
               />
            </Row>
            {problem !== null ? <p className="prefs__problem">{problem}</p> : null}
         </Section>

         <Section title="About">
            <div className="about">
               <Logo size={44} />
               <div className="about__text">
                  <p className="about__name">PrismShade for Windows</p>
                  <p className="muted">{info === null ? "Version" : `Version ${info.version}`}</p>
               </div>
            </div>
            <Row title="Welcome tour" text="Walk through the first-run setup again. Your kit and settings stay as they are.">
               <button type="button" className="button" onClick={onRestartOnboarding}>
                  <RiResetLeftLine size={14} aria-hidden="true" />
                  Restart onboarding
               </button>
            </Row>
         </Section>
      </motion.div>
   );
}
