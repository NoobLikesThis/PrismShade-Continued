import { memo, useMemo } from "react";
import { MeshGradient } from "@paper-design/shaders-react";

import { LIGHT_PALETTES, PALETTES, hasWebGl, shaderBudget, useAppearance, useWindowVisible } from "../appearance";

const BACKDROP_SPEED = 0.22;

// Ambient layer behind the shell, driven by Settings -> Animated background & Launcher visuals.
// Visible across dark and light themes; stops moving when Animations is Reduced or window is unfocused.
export const Backdrop = memo(function Backdrop() {
   const { accent, theme, animated, backdrop, light } = useAppearance();
   const budget = useMemo(() => shaderBudget(light, 900_000, BACKDROP_SPEED), [light]);
   const colours = useMemo(
      () => [...(theme === "light" ? LIGHT_PALETTES[accent] : PALETTES[accent])],
      [accent, theme],
   );
   const visible = useWindowVisible();
   const drawn = backdrop && hasWebGl();

   return (
      <div className="backdrop" aria-hidden="true" data-drawn={drawn}>
         {drawn ? (
            <MeshGradient
               className="backdrop__shader"
               colors={colours}
               distortion={0.9}
               swirl={0.45}
               grainMixer={0.18}
               grainOverlay={0.08}
               speed={animated && visible ? budget.speed : 0}
               maxPixelCount={budget.maxPixelCount}
            />
         ) : null}
         <div className="backdrop__veil" />
      </div>
   );
});
