import { AnimatePresence, MotionConfig, motion } from "motion/react";
import { useCallback, useEffect, useRef, useState } from "react";

import {
   accountName,
   depthDiagnosis,
   getSettings,
   kitStatus,
   offsetsStatus,
   playedGames,
   robloxAccount,
   robloxStatus,
   saveSettings,
   sessionStatus,
   signInRoblox,
   signOutRoblox,
   startSession,
   SETTINGS_CHANGED,
   type DepthDiagnosis,
   type KitStatus,
   type OffsetsStatus,
   type RobloxAccount,
   type RobloxStatus,
   type SessionStatus,
   type Settings as SettingsValues,
} from "./api";
import { AppearanceProvider, useWindowVisible, windowIsActive } from "./appearance";
import type { Game } from "./games";
import { BootSplash } from "./components/BootSplash";
import { Logo } from "./components/Logo";
import { Backdrop } from "./components/Shader";
import type { Page } from "./page";
import { TitleBar } from "./components/TitleBar";
import { Captures } from "./pages/Captures";
import { Diagnostics } from "./pages/Diagnostics";
import { Dlss } from "./pages/Dlss";
import { Games } from "./pages/Games";
import { Home } from "./pages/Home";
import { Onboarding } from "./pages/Onboarding";
import { Settings } from "./pages/Settings";
import { Shaders } from "./pages/Shaders";
import { hubChip } from "./status";
import "./snow.js";

declare global {
   interface Window {
      createSnowOverlay?: (canvas: HTMLCanvasElement) => {
         setEnabled(on: boolean): void;
         setPaused(paused: boolean): void;
         setQuality?(quality: string): void;
         rescan(): void;
         destroy?(): void;
      };
   }
}

const SESSION_POLL_MS = 1500;
const KIT_POLL_MS = 4000;
const ROBLOX_POLL_MS = 6000;
const OFFSETS_POLL_MS = 6000;

const EMPTY_KIT: KitStatus = {
   dir: null,
   overlayName: null,
   nvidia: false,
   injector: false,
   overlay: false,
   addonFile: false,
   engine: false,
   addon: "unknown",
   logsDir: null,
};

const EMPTY_OFFSETS: OffsetsStatus = {
   installed: null,
   cached: null,
   outdated: false,
   canUpdate: false,
};

const EMPTY_SESSION: SessionStatus = {
   running: { injector: false, overlay: false, roblox: [] },
   reading: { stage: "idle", message: null },
};

const EMPTY_DEPTH: DepthDiagnosis = {
   state: "idle",
   code: "loading",
   title: "Checking depth",
   what: "Depth health has not been checked yet.",
   selfFix: null,
   report: null,
   evidence: [],
};

function sameJson(a: unknown, b: unknown): boolean {
   if (a === b) return true;
   try {
      return JSON.stringify(a) === JSON.stringify(b);
   } catch {
      return false;
   }
}

function usePoll<T>(load: () => Promise<T>, intervalMs: number, initial: T): [T, () => void, string | null] {
   const [value, setValue] = useState<T>(initial);
   const [error, setError] = useState<string | null>(null);
   const loader = useRef(load);
   const requestSeq = useRef(0);

   loader.current = load;

   const refresh = useCallback(() => {
      const request = ++requestSeq.current;
      loader.current().then(
         (next) => {
            if (request !== requestSeq.current) return;
            setValue((previous) => (sameJson(previous, next) ? previous : next));
            setError(null);
         },
         (failure) => {
            if (request === requestSeq.current) setError(String(failure));
         },
      );
   }, []);

   useEffect(() => {
      refresh();

      // Hidden or unfocused windows keep their last answer and do no polling work;
      // they refresh as soon as the window comes back to the foreground.
      const tick = () => {
         if (windowIsActive()) {
            refresh();
         }
      };
      const timer = window.setInterval(tick, intervalMs);
      document.addEventListener("visibilitychange", tick);
      window.addEventListener("focus", tick);

      return () => {
         requestSeq.current += 1;
         window.clearInterval(timer);
         document.removeEventListener("visibilitychange", tick);
         window.removeEventListener("focus", tick);
      };
   }, [refresh, intervalMs]);

   return [value, refresh, error];
}

export default function App() {
   const [settings, setSettings] = useState<SettingsValues | null>(null);
   const settingsRef = useRef<SettingsValues | null>(null);
   const [loadError, setLoadError] = useState<string | null>(null);
   const [settingsError, setSettingsError] = useState<string | null>(null);
   const windowVisible = useWindowVisible();
   const [name, setName] = useState<string | null>(null);
   const [account, setAccount] = useState<RobloxAccount | null>(null);
   const [accountBusy, setAccountBusy] = useState(false);
   const accountBusyRef = useRef(false);
   const [accountError, setAccountError] = useState<string | null>(null);
   const [played, setPlayed] = useState<Game[]>([]);
   const [shaderFocus, setShaderFocus] = useState<string | null>(null);
   const [settingsFocus, setSettingsFocus] = useState<string | null>(null);
   const [page, setPageRaw] = useState<Page>("home");
   const setPage = useCallback((next: Page) => {
      setPageRaw(next);
      if (next !== "shaders") setShaderFocus(null);
      if (next !== "settings") setSettingsFocus(null);
   }, []);
   const [kit, refreshKit, kitError] = usePoll(kitStatus, KIT_POLL_MS, EMPTY_KIT);
   const [session, refreshSession, sessionError] = usePoll(sessionStatus, SESSION_POLL_MS, EMPTY_SESSION);
   const [depthHealth, refreshDepthHealth] = usePoll(depthDiagnosis, SESSION_POLL_MS, EMPTY_DEPTH);
   const [roblox, refreshRoblox, robloxError] = usePoll<RobloxStatus | null>(robloxStatus, ROBLOX_POLL_MS, null);
   const [offsets, refreshOffsets, offsetsError] = usePoll(offsetsStatus, OFFSETS_POLL_MS, EMPTY_OFFSETS);
   const watcherStarted = useRef(false);
   const saveSeq = useRef(0);
   const pendingSaves = useRef(0);

   settingsRef.current = settings;

   const loadSettings = useCallback(() => {
      setLoadError(null);
      void getSettings().then(
         (loaded) => {
            setSettings(loaded);
         },
         (failure) => {
            setLoadError(String(failure));
         },
      );
   }, []);

   const reloadSettings = useCallback(() => {
      void getSettings().then(
         (loaded) => setSettings(loaded),
         () => undefined,
      );
   }, []);

   const refreshPlayed = useCallback(() => {
      void playedGames().then(
         (result) => setPlayed(result.games),
         () => undefined,
      );
   }, []);

   const signIn = useCallback(async () => {
      if (accountBusyRef.current) return;
      accountBusyRef.current = true;
      setAccountBusy(true);
      setAccountError(null);
      try {
         const next = await signInRoblox();
         setAccount(next);
         refreshPlayed();
      } catch (failure) {
         setAccountError(String(failure));
      } finally {
         accountBusyRef.current = false;
         setAccountBusy(false);
      }
   }, [refreshPlayed]);

   const signOut = useCallback(async () => {
      setAccountError(null);
      try {
         await signOutRoblox();
         setAccount(null);
      } catch (failure) {
         setAccountError(String(failure));
      }
   }, []);

   useEffect(() => {
      loadSettings();
      void accountName().then(
         (value) => setName(value),
         () => setName("Player"),
      );
      void robloxAccount().then(
         (value) => setAccount(value),
         () => undefined,
      );
      refreshPlayed();

      const onChanged = (event: Event) => {
         if (pendingSaves.current > 0) return;
         const next = (event as CustomEvent<SettingsValues>).detail;
         settingsRef.current = next;
         setSettings(next);
      };
      // Account changes only through sign-in/sign-out; focus just refreshes the
      // local play history, whose logs change while the person is in game.
      const onFocus = () => refreshPlayed();

      window.addEventListener(SETTINGS_CHANGED, onChanged);
      window.addEventListener("focus", onFocus);

      return () => {
         window.removeEventListener(SETTINGS_CHANGED, onChanged);
         window.removeEventListener("focus", onFocus);
      };
   }, [loadSettings, refreshPlayed]);

   useEffect(() => {
      if (settings === null) {
         return;
      }

      const root = document.documentElement;

      root.dataset.theme = settings.theme ?? "charcoal";
      root.dataset.accent = settings.accent;
      root.dataset.motion = settings.animations;
      root.dataset.quality = settings.quality;
   }, [settings]);

   // Snow: one lightweight atmospheric canvas below the floating top bar/popovers,
   // masked cleanly over readable cards and controls.
   const snowCanvasRef = useRef<HTMLCanvasElement | null>(null);
   const snowBoundCanvas = useRef<HTMLCanvasElement | null>(null);
   const snowOverlay = useRef<{ setEnabled(on: boolean): void; setPaused(paused: boolean): void; setQuality?(quality: string): void; rescan(): void; destroy?(): void } | null>(null);
   const settingsLoaded = settings !== null;
   useEffect(() => {
      const canvas = snowCanvasRef.current;
      if (!canvas || !window.createSnowOverlay) return;
      if (snowBoundCanvas.current !== canvas) {
         snowOverlay.current?.destroy?.();
         snowOverlay.current?.setEnabled(false);
         snowOverlay.current = window.createSnowOverlay(canvas);
         snowBoundCanvas.current = canvas;
      }

      let rescanTimer = 0;
      snowOverlay.current?.setQuality?.(settings?.quality ?? "high");
      snowOverlay.current?.setEnabled(!!settings?.snow);
      snowOverlay.current?.setPaused(settings?.animations === "reduced");
      if (settings?.snow) {
         rescanTimer = window.setTimeout(() => snowOverlay.current?.rescan(), 60);
      }

      return () => {
         window.clearTimeout(rescanTimer);
      };
   }, [settingsLoaded, settings?.snow, settings?.animations, settings?.quality]);

   useEffect(() => {
      return () => {
         snowOverlay.current?.destroy?.();
         snowOverlay.current = null;
         snowBoundCanvas.current = null;
      };
   }, []);

   useEffect(() => {
      const pane = document.querySelector<HTMLElement>(".main");
      if (pane !== null) pane.scrollTop = 0;
      if (!settings?.snow) return;
      const t = window.setTimeout(() => snowOverlay.current?.rescan(), 220);
      return () => window.clearTimeout(t);
   }, [page, settings?.snow]);

   const kitReady = kit.dir !== null && kit.injector && kit.overlay;

   useEffect(() => {
      if (watcherStarted.current || settings === null || !settings.onboarded || !settings.startWatcherWithApp || !kitReady) {
         return;
      }

      watcherStarted.current = true;

      if (!session.running.injector) {
         void startSession().then(refreshSession, () => undefined);
      }
   }, [settings, kitReady, session.running.injector, refreshSession]);

   const change = useCallback((next: SettingsValues) => {
      const before = settingsRef.current;
      settingsRef.current = next;
      setSettings(next);
      const seq = ++saveSeq.current;
      pendingSaves.current += 1;

      void saveSettings(next).then(
         (stored) => {
            pendingSaves.current = Math.max(0, pendingSaves.current - 1);
            if (seq === saveSeq.current) {
               settingsRef.current = stored;
               setSettings(stored);
               setSettingsError(null);
            }
         },
         (failure) => {
            pendingSaves.current = Math.max(0, pendingSaves.current - 1);
            if (seq === saveSeq.current) {
               settingsRef.current = before;
               setSettings(before);
               setSettingsError(`Settings could not be saved: ${String(failure)}`);
            }
         },
      );
   }, []);

   const refreshAll = useCallback(() => {
      refreshKit();
      refreshSession();
      refreshDepthHealth();
      refreshRoblox();
      refreshOffsets();
   }, [refreshKit, refreshSession, refreshDepthHealth, refreshRoblox, refreshOffsets]);

   const kitChanged = useCallback(() => {
      refreshAll();
      reloadSettings();
   }, [refreshAll, reloadSettings]);

   // A launched game shows up in the player logs a few seconds after Roblox joins.
   const gameLaunched = useCallback(() => {
      refreshAll();
      reloadSettings();
      refreshPlayed();
      window.setTimeout(refreshPlayed, 12000);
   }, [refreshAll, reloadSettings, refreshPlayed]);

   const statusError = kitError ?? sessionError ?? robloxError ?? offsetsError ?? null;
   const onboardingOpen = settings !== null && !settings.onboarded;

   const content = (
      <MotionConfig reducedMotion={settings?.animations === "reduced" ? "always" : "never"}>
         <div className="shell" data-window-active={windowVisible ? "true" : "false"}>
            {settings?.onboarded ? <Backdrop /> : null}
            <canvas
               ref={snowCanvasRef}
               id="snow-canvas"
               aria-hidden="true"
               style={{ position: "fixed", inset: 0, width: "100%", height: "100%", pointerEvents: "none", zIndex: 15 }}
            />
            <TitleBar
               page={page}
               onPage={setPage}
               chip={hubChip(kit, session, offsets?.outdated === true)}
               accountName={name}
               account={account}
               minimal={onboardingOpen}
               onOpenDiagnostics={() => setPage("diagnostics")}
               onOpenSettings={() => setPage("settings")}
            />
            <div className="shell__stage">
               <AnimatePresence>
                  {settings === null && loadError === null ? (
                     <motion.div
                        key="boot"
                        className="boot-layer"
                        initial={false}
                        exit={{ opacity: 0 }}
                        transition={{ duration: 0.35, ease: [0.22, 1, 0.36, 1] }}
                     >
                        <BootSplash />
                     </motion.div>
                  ) : null}
               </AnimatePresence>

               {loadError !== null ? (
                  <div className="boot-error">
                     <div className="boot-error__card">
                        <Logo size={44} />
                        <h1>PrismShade could not open</h1>
                        <p>{loadError}</p>
                        <button type="button" className="button button--primary" onClick={loadSettings}>
                           Try again
                        </button>
                     </div>
                  </div>
               ) : settings === null ? null : (
                  <div className="shell__body" inert={onboardingOpen ? true : undefined} aria-hidden={onboardingOpen ? true : undefined}>
                     <main className={`main${page === "home" ? " main--home" : ""}`}>
                        <AnimatePresence mode="wait" initial={false}>
                           <motion.div
                              key={page}
                              className="main__page"
                              initial={{ opacity: 0, y: 6 }}
                              animate={{ opacity: 1, y: 0 }}
                              exit={{ opacity: 0, y: -4 }}
                              transition={{ duration: 0.16, ease: [0.22, 1, 0.36, 1] }}
                           >
                              {page === "home" ? (
                                 <Home
                                    kit={kit}
                                    roblox={roblox}
                                    session={session}
                                    depth={depthHealth}
                                    offsets={offsets}
                                    settings={settings}
                                    accountName={name}
                                    account={account}
                                    accountBusy={accountBusy}
                                    accountError={accountError}
                                    played={played}
                                    onSignIn={signIn}
                                    onRefresh={refreshAll}
                                    onReloadSettings={reloadSettings}
                                    onGameLaunched={gameLaunched}
                                    onOpenPack={(packId) => {
                                       setShaderFocus(packId);
                                       setPage("shaders");
                                    }}
                                    onNavigate={setPage}
                                    autoBootRoblox={settings.autoLaunchRoblox}
                                    statusError={statusError}
                                 />
                              ) : page === "games" ? (
                                 <Games
                                    account={account}
                                    accountBusy={accountBusy}
                                    accountError={accountError}
                                    played={played}
                                    onSignIn={signIn}
                                    onPlayed={gameLaunched}
                                    onRefreshPlayed={refreshPlayed}
                                 />
                              ) : page === "shaders" ? (
                                 <Shaders kitDir={kit.dir} focusPack={shaderFocus} />
                              ) : page === "dlss" ? (
                                 <Dlss
                                    kitDir={kit.dir}
                                    onOpenFrameGen={() => {
                                       setSettingsFocus("frameGeneration");
                                       setPage("settings");
                                    }}
                                 />
                              ) : page === "captures" ? (
                                 <Captures />
                              ) : page === "diagnostics" ? (
                                 <Diagnostics
                                    kit={kit}
                                    roblox={roblox}
                                    session={session}
                                    depth={depthHealth}
                                    offsets={offsets}
                                    statusError={statusError}
                                    onRefresh={refreshAll}
                                    onKitChanged={kitChanged}
                                 />
                              ) : (
                                 <Settings
                                    settings={settings}
                                    kit={kit}
                                    account={account}
                                    accountBusy={accountBusy}
                                    accountError={accountError}
                                    focusSetting={settingsFocus}
                                    onFocusHandled={() => setSettingsFocus(null)}
                                    onSignIn={signIn}
                                    onSignOut={signOut}
                                    onChange={change}
                                    onKitChanged={kitChanged}
                                    onRestartOnboarding={() => change({ ...settings, onboarded: false })}
                                 />
                              )}
                           </motion.div>
                        </AnimatePresence>
                     </main>
                  </div>
               )}

               <AnimatePresence>
                  {settings !== null && !settings.onboarded ? (
                     <Onboarding
                        key="onboarding"
                        settings={settings}
                        onChange={change}
                        onKitChanged={kitChanged}
                        onDone={() => {
                           setPage("home");
                           change({ ...settings, onboarded: true });
                        }}
                     />
                  ) : null}
               </AnimatePresence>
            </div>

            {settingsError !== null ? (
               <div className="toast" role="alert">
                  <span>{settingsError}</span>
                  <button type="button" onClick={() => setSettingsError(null)}>
                     Dismiss
                  </button>
               </div>
            ) : null}
         </div>
      </MotionConfig>
   );

   return settings === null ? content : <AppearanceProvider settings={settings}>{content}</AppearanceProvider>;
}
