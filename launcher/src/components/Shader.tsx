import { MeshGradient } from "@paper-design/shaders-react";

import { PALETTES, shaderBudget, useAppearance, useWindowVisible } from "../appearance";

const BACKDROP_SPEED = 0.1;

// Ambient layer behind the shell, driven by Settings -> Animated background.
// Kept dark and quiet so cards and game art carry the colour.
export function Backdrop() {
   const { accent, animated, backdrop, light } = useAppearance();
   const budget = shaderBudget(light, 900_000, BACKDROP_SPEED);
   const visible = useWindowVisible();
   const drawn = backdrop && hasWebGlSafe();

   return (
      <div className="backdrop" aria-hidden="true" data-drawn={drawn}>
         {drawn && visible ? (
            <MeshGradient
               className="backdrop__shader"
               colors={[...PALETTES[accent]]}
               distortion={0.9}
               swirl={0.45}
               grainMixer={0.2}
               grainOverlay={0.1}
               speed={animated ? budget.speed : 0}
               maxPixelCount={budget.maxPixelCount}
            />
         ) : null}
         <div className="backdrop__veil" />
      </div>
   );
}

function hasWebGlSafe(): boolean {
   try {
      const canvas = document.createElement("canvas");
      return canvas.getContext("webgl2") !== null || canvas.getContext("webgl") !== null;
   } catch {
      return false;
   }
}
