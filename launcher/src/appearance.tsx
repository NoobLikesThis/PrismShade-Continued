import { createContext, useContext, useEffect, useMemo, useState } from "react";

import type { Accent, Quality, Settings } from "./api";

export interface Appearance {
   accent: Accent;
   theme: Settings["theme"];
   // Whether shaders are allowed to move. They still draw one still frame when this is false.
   animated: boolean;
   // Whether the shader backdrop is drawn at all.
   backdrop: boolean;
   // Balanced draws shaders at a smaller size and a slower pace, for GPUs that also run the game.
   light: boolean;
   quality: Quality;
}

// Dark mesh colors per accent, from deepest to brightest, for the shader backdrop.
export const PALETTES: Record<Accent, readonly [string, string, string, string]> = {
   christmas: ["#09070d", "#2c111d", "#7a263c", "#0f0a14"],
   rose: ["#120912", "#42162d", "#8d345c", "#1c0b16"],
   amber: ["#120c05", "#442c0e", "#936320", "#1e1307"],
   teal: ["#041211", "#0b3c39", "#157a6f", "#072220"],
   blue: ["#050914", "#102454", "#2255be", "#0a152e"],
   violet: ["#09071c", "#231a5e", "#523ec4", "#110d30"],
};

// Light-mode pastel mesh colors per accent so Animated background works in Light theme too.
export const LIGHT_PALETTES: Record<Accent, readonly [string, string, string, string]> = {
   christmas: ["#f4f5fa", "#fce4e8", "#f7c2cc", "#eef1f8"],
   rose: ["#f5f4fa", "#fbe3ee", "#f3c1d9", "#eff0f8"],
   amber: ["#f8f6f1", "#fcecd2", "#f6d7a4", "#f2efe8"],
   teal: ["#f2f7f7", "#d6f2ee", "#aee3dc", "#ecf4f4"],
   blue: ["#f3f6fc", "#dce7fc", "#b9d0fa", "#edf2fa"],
   violet: ["#f5f4fc", "#e4dffb", "#cbbff8", "#efeffa"],
};

const AppearanceContext = createContext<Appearance>({
   accent: "christmas",
   theme: "charcoal",
   animated: true,
   backdrop: true,
   light: false,
   quality: "high",
});

interface AppearanceProviderProps {
   settings: Settings;
   children: React.ReactNode;
}

export function AppearanceProvider({ settings, children }: AppearanceProviderProps) {
   const value = useMemo<Appearance>(
      () => ({
         accent: settings.accent,
         theme: settings.theme ?? "charcoal",
         animated: settings.animations === "full",
         backdrop: settings.animatedBackground && settings.quality !== "low",
         light: settings.quality === "balanced",
         quality: settings.quality,
      }),
      [settings.accent, settings.theme, settings.animations, settings.animatedBackground, settings.quality],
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

// True only while the launcher window is visible and focused. Polling, snow and
// the ambient shader check this so a backgrounded launcher stops doing work.
export function windowIsActive(): boolean {
   return !document.hidden && document.hasFocus();
}

// False while the window is hidden or unfocused, so a shader stops moving when
// nobody can see it (the game is in front, or the window is minimised).
export function useWindowVisible(): boolean {
   const [visible, setVisible] = useState(windowIsActive);

   useEffect(() => {
      const update = () => setVisible(windowIsActive());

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
