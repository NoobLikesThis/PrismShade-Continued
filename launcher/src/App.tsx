import * as Tooltip from "@radix-ui/react-tooltip";
import { AnimatePresence, MotionConfig, motion } from "motion/react";
import { useCallback, useEffect, useRef, useState } from "react";

import {
   getSettings,
   kitStatus,
   offsetsStatus,
   robloxStatus,
   saveSettings,
   sessionStatus,
   startSession,
   SETTINGS_CHANGED,
   type KitStatus,
   type OffsetsStatus,
   type RobloxStatus,
   type SessionStatus,
   type Settings as SettingsValues,
} from "./api";
import { AppearanceProvider } from "./appearance";
import { Backdrop } from "./components/Shader";
import { Sidebar, type Page } from "./components/Sidebar";
import { TitleBar } from "./components/TitleBar";
import { Diagnostics } from "./pages/Diagnostics";
import { Dlss } from "./pages/Dlss";
import { Captures } from "./pages/Captures";
import { Home } from "./pages/Home";
import { Onboarding } from "./pages/Onboarding";
import { Settings } from "./pages/Settings";
import { Shaders } from "./pages/Shaders";
import "./snow.js";

declare global {
   interface Window {
      createSnowOverlay?: (canvas: HTMLCanvasElement) => { setEnabled(on: boolean): void; setPaused(paused: boolean): void };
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
   reshade: false,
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

function usePoll<T>(load: () => Promise<T>, intervalMs: number, initial: T): [T, () => void] {
   const [value, setValue] = useState<T>(initial);
   const loader = useRef(load);

   loader.current = load;

   const refresh = useCallback(() => {
      loader.current()
         .then(setValue)
         .catch(() => undefined);
   }, []);

   useEffect(() => {
      refresh();

      // Hidden windows keep their last answer; refresh as soon as they come back.
      const tick = () => {
         if (!document.hidden) {
            refresh();
         }
      };
      const timer = window.setInterval(tick, intervalMs);
      document.addEventListener("visibilitychange", tick);

      return () => {
         window.clearInterval(timer);
         document.removeEventListener("visibilitychange", tick);
      };
   }, [refresh, intervalMs]);

   return [value, refresh];
}

export default function App() {
   const [settings, setSettings] = useState<SettingsValues | null>(null);
   const [page, setPage] = useState<Page>("home");
   const [kit, refreshKit] = usePoll(kitStatus, KIT_POLL_MS, EMPTY_KIT);
   const [session, refreshSession] = usePoll(sessionStatus, SESSION_POLL_MS, EMPTY_SESSION);
   const [roblox, refreshRoblox] = usePoll<RobloxStatus | null>(robloxStatus, ROBLOX_POLL_MS, null);
   const [offsets, refreshOffsets] = usePoll(offsetsStatus, OFFSETS_POLL_MS, EMPTY_OFFSETS);
   const watcherStarted = useRef(false);

   useEffect(() => {
      void getSettings().then(setSettings);

      const onChanged = (event: Event) => setSettings((event as CustomEvent<SettingsValues>).detail);

      window.addEventListener(SETTINGS_CHANGED, onChanged);

      return () => window.removeEventListener(SETTINGS_CHANGED, onChanged);
   }, []);

   useEffect(() => {
      if (settings === null) {
         return;
      }

      const root = document.documentElement;

      root.dataset.accent = settings.accent;
      root.dataset.motion = settings.animations;
   }, [settings]);

   // Snow: one canvas over the whole shell, driven by the launcher's own snow switch.
   const snowOverlay = useRef<{ setEnabled(on: boolean): void; setPaused(paused: boolean): void } | null>(null);
   useEffect(() => {
      const canvas = document.getElementById("snow-canvas") as HTMLCanvasElement | null;
      if (!canvas || !window.createSnowOverlay) return;
      if (!snowOverlay.current) snowOverlay.current = window.createSnowOverlay(canvas);
      snowOverlay.current?.setEnabled(!!settings?.snow);
   }, [settings?.snow]);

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
      setSettings(next);
      void saveSettings(next).then(setSettings);
   }, []);

   const refreshAll = useCallback(() => {
      refreshKit();
      refreshSession();
      refreshRoblox();
      refreshOffsets();
   }, [refreshKit, refreshSession, refreshRoblox, refreshOffsets]);

   if (settings === null) {
      return null;
   }

   return (
      <AppearanceProvider settings={settings}>
         <MotionConfig reducedMotion={settings.animations === "reduced" ? "always" : "user"}>
            <Tooltip.Provider delayDuration={350}>
               <div className="shell">
                  {settings.onboarded ? <Backdrop /> : null}
                  <canvas id="snow-canvas" style={{ position: "fixed", inset: 0, width: "100%", height: "100%", pointerEvents: "none", zIndex: 40 }} />
                  <TitleBar running={session.running.injector} stage={session.reading.stage} />
                  <div className="shell__body">
                     <Sidebar page={page} onPage={setPage} />
                     <main className="main">
                        <AnimatePresence mode="wait" initial={false}>
                           <motion.div
                              key={page}
                              className="main__page"
                              initial={{ opacity: 0, y: 8 }}
                              animate={{ opacity: 1, y: 0 }}
                              exit={{ opacity: 0, y: -4 }}
                              transition={{ duration: 0.18, ease: [0.22, 1, 0.36, 1] }}
                           >
                              {page === "home" ? (
                                 <Home
                                    kit={kit}
                                    roblox={roblox}
                                    session={session}
                                    offsets={offsets}
                                    accent={settings.accent}
                                    onAccent={(accent) => change({ ...settings, accent })}
                                    onRefresh={refreshAll}
                                    onNavigate={setPage}
                                    autoBootRoblox={settings.autoLaunchRoblox}
                                 />
                              ) : page === "shaders" ? (
                                 <Shaders kitDir={kit.dir} />
                              ) : page === "dlss" ? (
                                 <Dlss kitDir={kit.dir} />
                              ) : page === "captures" ? (
                                 <Captures />
                              ) : page === "diagnostics" ? (
                                 <Diagnostics kit={kit} session={session} />
                              ) : (
                                 <Settings
                                    settings={settings}
                                    kit={kit}
                                    onChange={change}
                                    onKitChanged={refreshAll}
                                    onRestartOnboarding={() => change({ ...settings, onboarded: false })}
                                 />
                              )}
                           </motion.div>
                        </AnimatePresence>
                     </main>
                  </div>
                  <AnimatePresence>
                     {!settings.onboarded ? (
                        <Onboarding
                           key="onboarding"
                           settings={settings}
                           onChange={change}
                           onKitChanged={refreshAll}
                           onDone={() => {
                              setPage("home");
                              change({ ...settings, onboarded: true });
                           }}
                        />
                     ) : null}
                  </AnimatePresence>
               </div>
            </Tooltip.Provider>
         </MotionConfig>
      </AppearanceProvider>
   );
}
