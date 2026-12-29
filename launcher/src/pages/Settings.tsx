import { RiFolderOpenLine, RiResetLeftLine } from "@remixicon/react";
import { useEffect, useRef, useState } from "react";

import {
   appInfo,
   chooseKitFolder,
   openPlace,
   robloxTargets,
   setKitDir,
   type Animations,
   type AppInfo,
   type FrameGenBackend,
   type KitStatus,
   type Place,
   type RobloxAccount,
   type RobloxTarget,
   type Quality,
   type Settings as SettingsValues,
   type Theme,
} from "../api";
import { Avatar } from "../components/Avatar";
import { CustomAssets } from "../components/CustomAssets";
import { AccentPicker, Segmented, Toggle } from "../components/controls";
import { Dropdown } from "../components/Dropdown";
import { Logo } from "../components/Logo";

interface SettingsProps {
   settings: SettingsValues;
   kit: KitStatus;
   account: RobloxAccount | null;
   accountBusy: boolean;
   accountError: string | null;
   focusSetting?: string | null;
   onFocusHandled?: () => void;
   onSignIn: () => Promise<void>;
   onSignOut: () => Promise<void>;
   onChange: (settings: SettingsValues) => void;
   onKitChanged: () => void;
   onRestartOnboarding: () => void;
}

const THEMES: readonly { value: Theme; label: string }[] = [
   { value: "charcoal", label: "Charcoal" },
   { value: "midnight", label: "Midnight" },
   { value: "black", label: "Black" },
   { value: "light", label: "Light" },
];

const ANIMATIONS: readonly { value: Animations; label: string }[] = [
   { value: "full", label: "Full" },
   { value: "reduced", label: "Reduced" },
];

const QUALITY: readonly { value: Quality; label: string }[] = [
   { value: "high", label: "High" },
   { value: "balanced", label: "Balanced" },
   { value: "low", label: "Low" },
];

const FRAMEGEN_BACKENDS: readonly { value: FrameGenBackend; label: string }[] = [
   { value: "auto", label: "Auto" },
   { value: "dlss", label: "DLSS" },
   { value: "fsr", label: "FSR 3.1" },
];

function Section({ title, children }: { title: string; children: React.ReactNode }) {
   return (
      <section className="settings__section">
         <h2 className="settings__heading">{title}</h2>
         <div className="settings__card">{children}</div>
      </section>
   );
}

function Row({ title, text, children }: { title: string; text?: string; children: React.ReactNode }) {
   return (
      <div className="setting-row">
         <div className="setting-row__label">
            <h3 className="setting-row__title">{title}</h3>
            {text !== undefined ? <p className="setting-row__text">{text}</p> : null}
         </div>
         <div className="setting-row__control">{children}</div>
      </div>
   );
}

export function Settings({ settings, kit, account, accountBusy, accountError, focusSetting, onFocusHandled, onSignIn, onSignOut, onChange, onKitChanged, onRestartOnboarding }: SettingsProps) {
   const [info, setInfo] = useState<AppInfo | null>(null);
   const [robloxOptions, setRobloxOptions] = useState<RobloxTarget[]>([]);
   const [problem, setProblem] = useState<string | null>(null);
   const [flashFrameGen, setFlashFrameGen] = useState(false);
   const frameGenRef = useRef<HTMLDivElement | null>(null);
   const focusHandledRef = useRef(onFocusHandled);
   focusHandledRef.current = onFocusHandled;

   useEffect(() => {
      appInfo()
         .then(setInfo)
         .catch((failure: unknown) => setProblem(String(failure)));
      robloxTargets()
         .then(setRobloxOptions)
         .catch(() => setRobloxOptions([]));
   }, []);

   useEffect(() => {
      if (focusSetting !== "frameGeneration") return;
      const raf = window.requestAnimationFrame(() => {
         frameGenRef.current?.scrollIntoView({ behavior: "smooth", block: "center" });
      });
      setFlashFrameGen(true);
      const timer = window.setTimeout(() => {
         setFlashFrameGen(false);
         focusHandledRef.current?.();
      }, 1150);
      return () => {
         window.cancelAnimationFrame(raf);
         window.clearTimeout(timer);
      };
   }, [focusSetting]);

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
      <div className="settings">
         <header className="page-header">
            <div className="page-header__text">
               <h1 className="page-title">Settings</h1>
               <p className="page-subtitle">Appearance, the kit, how Roblox opens and the quality options for your session.</p>
            </div>
         </header>

         <Section title="Appearance">
            <Row title="Theme" text="Surface tone across the launcher and synced with the in-game menu.">
               <Segmented
                  label="Theme"
                  value={settings.theme}
                  options={THEMES}
                  onChange={(theme) => update({ theme })}
               />
            </Row>
            <Row title="Accent color" text="Used for buttons, highlights, and the in-game menu when it follows the launcher.">
               <AccentPicker value={settings.accent} onChange={(accent) => update({ accent })} />
            </Row>
            <Row
               title="Animated background"
               text={
                  settings.quality === "low" || settings.animations === "reduced"
                     ? "Paused while Launcher visuals is Low or Animations is Reduced."
                     : "A slow mesh shader behind the app. Turn it off to save GPU power while gaming."
               }
            >
               <Toggle
                  label="Animated background"
                  checked={settings.animatedBackground}
                  disabled={settings.quality === "low" || settings.animations === "reduced"}
                  onChange={(animatedBackground) => update({ animatedBackground })}
               />
            </Row>
            <Row title="Snow" text="Gentle falling snow behind cards in the launcher and in-game menu. Pauses when Animations is Reduced.">
               <Toggle
                  label="Snow"
                  checked={settings.snow}
                  onChange={(snow) => update({ snow })}
               />
            </Row>
            <Row title="Animations" text="Reduced disables UI transitions, moving shaders, and falling snow.">
               <Segmented
                  label="Animations"
                  value={settings.animations}
                  options={ANIMATIONS}
                  onChange={(animations) => update({ animations })}
               />
            </Row>
            <Row title="Launcher visuals" text="Balanced renders smaller shaders so games keep the GPU. Low disables the background shader and halves snow density.">
               <Segmented label="Launcher visuals" value={settings.quality} options={QUALITY} onChange={(quality) => update({ quality })} />
            </Row>
         </Section>

         <CustomAssets />

         <Section title="Roblox account">
            {account !== null ? (
               <>
                  <div className="about-row">
                     <Avatar name={account.displayName || account.username} src={account.avatarUrl} size={46} />
                     <div className="about-row__text">
                        <p className="about-row__name">{account.displayName || account.username}</p>
                        <p className="about-row__meta">@{account.username} · linked with Roblox</p>
                     </div>
                     <span className="pill pill--good">Linked</span>
                  </div>
                  <Row
                     title="Sign out"
                     text="Removes the saved Roblox profile (public name and avatar) from this PC. Your Roblox session and game history stay untouched."
                  >
                     <button type="button" className="button" onClick={() => void onSignOut()}>
                        Sign out
                     </button>
                  </Row>
               </>
            ) : (
               <Row
                  title="Link your Roblox account"
                  text="Opens Roblox’s sign-in page in a separate private window. PrismShade keeps only your public Roblox name and avatar and drops the sign-in cookie after the lookup. Your password never touches PrismShade."
               >
                  <button type="button" className="button" disabled={accountBusy} onClick={() => void onSignIn()}>
                     {accountBusy ? <span className="spinner" aria-hidden="true" /> : null}
                     {accountBusy ? "Waiting for sign-in…" : "Sign in with Roblox"}
                  </button>
               </Row>
            )}
            {accountError !== null ? (
               <p className="setting-row__problem" role="alert">
                  {accountError}
               </p>
            ) : null}
         </Section>

         <Section title="PrismShade kit">
            {/* A self-contained build carries its kit inside itself; offering to
                point it somewhere else is offering to break what it shipped as. */}
            {bundled ? (
               <Row title="Kit folder" text="Built in. This copy carries its own kit and unpacks it on first run, so there is nothing to choose.">
                  <span className="pill pill--good">Built in</span>
               </Row>
            ) : (
               <Row title="Kit folder" text={kit.dir ?? "No folder chosen yet."}>
                  <button type="button" className="button" onClick={() => void changeKit()}>
                     <RiFolderOpenLine size={14} aria-hidden="true" />
                     Change
                  </button>
               </Row>
            )}
            <Row title="Open a folder" text="Presets and effects live in the kit folder.">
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
            <Row title="Close Roblox with PrismShade" text="Off by default: stopping PrismShade leaves the game running. On, the game closes when PrismShade does — the way a console launcher behaves.">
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
            <Row title="Boot Roblox with Start" text="Start boots Roblox first, through the bootstrapper it finds (Bloxstrap, Fishstrap, Froststrap, Voidstrap) so the version and settings you actually use come up, then brings PrismShade in behind it.">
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
                     : "Which Roblox Start boots, when Boot Roblox with Start is on. Only Roblox’s own client and the bootstrappers installed for this account are listed, and the path is checked again at launch."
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
               text="Turns on the two things that make the picture better rather than different: a 5-tap sharpen of the output at the game window’s own resolution, and an interpolated frame between each real one. Each has its own control below; this switch turns them on together."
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
            <Row title="Output scale" text="Sharpens the output with a 5-tap pass at the game window’s own resolution, whichever size is selected; Off disables it. 1080p and 1440p are kept for saved settings and do the same sharpening now. The swapchain stays at the game window’s resolution, so the client pays nothing.">
               <Segmented
                  label="Output scale"
                  value={settings.outputScale}
                  options={[
                     { value: "off", label: "Off" },
                     { value: "p1080", label: "1080p" },
                     { value: "p1440", label: "1440p" },
                  ]}
                  onChange={(outputScale) => update({ outputScale })}
               />
            </Row>
            <div ref={frameGenRef} className={flashFrameGen ? "setting-group setting-group--flash" : "setting-group"}>
               <Row
                  title="Frame generation"
                  text="Generates intermediate frames on the D3D12 bridge using NVIDIA DLSS Frame Generation (RTX 40/50) or AMD FSR 3.1 (cross-GPU). Automatically pauses while the Home menu is open and falls back cleanly if a backend is unavailable."
               >
                  <Toggle
                     label="Frame generation"
                     checked={settings.frameGeneration}
                     onChange={(frameGeneration) => update({ frameGeneration })}
                  />
               </Row>
               <Row
                  title="Frame generation backend"
                  text="Pick which engine runs when Frame generation is on. Auto uses DLSS on supported RTX 40/50 cards and falls back to AMD FSR 3.1 on other GPUs; pick DLSS or FSR 3.1 to test a specific backend directly."
               >
                  <Segmented
                     label="Frame generation backend"
                     value={settings.frameGenerationBackend}
                     options={FRAMEGEN_BACKENDS}
                     onChange={(frameGenerationBackend) => update({ frameGenerationBackend })}
                  />
               </Row>
            </div>
            <Row
               title="Capture frame rate"
               text="The rate takes are written at. Depth is recorded at the same rate either way, and every frame carries both. 60 is twice the color video of 30, and 120 is twice that again: a 120 fps take at 1080p can run past 1 GB a minute on a detailed scene, so pick it when you have the disk and the scene cares."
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
            {problem !== null ? <p className="setting-row__problem" role="alert">{problem}</p> : null}
         </Section>

         <Section title="About">
            <div className="about-row">
               <Logo size={46} />
               <div className="about-row__text">
                  <p className="about-row__name">PrismShade for Windows</p>
                  <p className="about-row__meta">{info === null ? "Version" : `Version ${info.version}`}</p>
               </div>
            </div>
            <Row title="Welcome tour" text="Walk through the first-run setup again. Your kit and settings stay as they are.">
               <button type="button" className="button" onClick={onRestartOnboarding}>
                  <RiResetLeftLine size={14} aria-hidden="true" />
                  Restart onboarding
               </button>
            </Row>
         </Section>
      </div>
   );
}
