import { createContext, useContext, useEffect, useMemo, useState } from "react";

import type { Accent, Quality, Settings } from "./api";

export interface Appearance {
   accent: Accent;
   // Whether shaders are allowed to move. They still draw one still frame when this is false.
   animated: boolean;
   // Whether the shader backdrop is drawn at all.
   backdrop: boolean;
   // Balanced draws shaders at a smaller size and a slower pace, for GPUs that also run the game.
   light: boolean;
   quality: Quality;
}

// Dark mesh colours per accent, from the deepest to the brightest, for the shader backdrop.
export const PALETTES: Record<Accent, readonly [string, string, string, string]> = {
   christmas: ["#071710", "#133a24", "#a82433", "#0b2418"],
   blue: ["#050b1e", "#0c2260", "#1b4fb8", "#0a1640"],
   violet: ["#0b0720", "#241a68", "#4a37b8", "#150f40"],
   teal: ["#031518", "#08414a", "#0f8379", "#06262c"],
   rose: ["#16060f", "#521832", "#a02a5c", "#2a0c1b"],
   amber: ["#150c03", "#563508", "#a96f10", "#2a1a06"],
};

const AppearanceContext = createContext<Appearance>({ accent: "blue", animated: true, backdrop: true, light: false, quality: "high" });

interface AppearanceProviderProps {
   settings: Settings;
   children: React.ReactNode;
}

export function AppearanceProvider({ settings, children }: AppearanceProviderProps) {
   const value = useMemo<Appearance>(
      () => ({
         accent: settings.accent,
         animated: settings.animations === "full",
         backdrop: settings.animatedBackground && settings.quality !== "low",
         light: settings.quality === "balanced",
         quality: settings.quality,
      }),
      [settings.accent, settings.animations, settings.animatedBackground, settings.quality],
   );

   return <AppearanceContext.Provider value={value}>{children}</AppearanceContext.Provider>;
}

export function useAppearance(): Appearance {
   return useContext(AppearanceContext);
}

const LIGHT_PIXEL_SHARE = 0.4;
const LIGHT_SPEED_SHARE = 0.6;

// The most pixels a shader may draw per frame, and how fast it moves, for this machine.
export function shaderBudget(light: boolean, pixels: number, speed: number): { maxPixelCount: number; speed: number } {
   return light
      ? { maxPixelCount: Math.round(pixels * LIGHT_PIXEL_SHARE), speed: speed * LIGHT_SPEED_SHARE }
      : { maxPixelCount: pixels, speed };
}

let webGlAvailable: boolean | null = null;

// One throwaway context to find out whether shaders can run at all, so a machine without WebGL
// gets the plain gradient instead of an empty box.
export function hasWebGl(): boolean {
   if (webGlAvailable === null) {
      try {
         const canvas = document.createElement("canvas");

         webGlAvailable = canvas.getContext("webgl2") !== null || canvas.getContext("webgl") !== null;
      } catch {
         webGlAvailable = false;
      }
   }

   return webGlAvailable;
}

// False while the window is hidden or unfocused, so a shader stops moving when
// nobody can see it (the game is in front, or the window is minimised).
export function useWindowVisible(): boolean {
   const [visible, setVisible] = useState(() => !document.hidden && document.hasFocus());

   useEffect(() => {
      const update = () => setVisible(!document.hidden && document.hasFocus());

      document.addEventListener("visibilitychange", update);
      window.addEventListener("focus", update);
      window.addEventListener("blur", update);

      return () => {
         document.removeEventListener("visibilitychange", update);
         window.removeEventListener("focus", update);
         window.removeEventListener("blur", update);
      };
   }, []);

   return visible;
}
