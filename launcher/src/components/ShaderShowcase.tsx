import { useState } from "react";

import previewImg from "../assets/shader-preview.jpg";

// Side-by-side 3D shader showcase: flat vanilla lighting on the left,
// PrismShade's bloom, water reflections, MXAO and cinematic grade on the right.
export function ShaderShowcase() {
   const [split, setSplit] = useState(48);

   return (
      <figure className="showcase" aria-label="Before and after PrismShade effects">
         <div className="showcase__frame">
            <div className="showcase__pane showcase__pane--before" style={{ clipPath: `inset(0 ${100 - split}% 0 0)` }}>
               <div className="showcase__scene showcase__scene--flat" aria-hidden="true">
                  <img className="showcase__img" src={previewImg} alt="" draggable={false} loading="eager" decoding="sync" />
                  <span className="showcase__flat-veil" />
               </div>
            </div>

            <div className="showcase__pane showcase__pane--after" style={{ clipPath: `inset(0 0 0 ${split}%)` }}>
               <div className="showcase__scene showcase__scene--graded" aria-hidden="true">
                  <img className="showcase__img" src={previewImg} alt="" draggable={false} loading="eager" decoding="sync" />
                  <span className="showcase__bloom-veil" />
               </div>
            </div>

            <span className="showcase__tag showcase__tag--before">Before</span>
            <span className="showcase__tag showcase__tag--after">PrismShade</span>

            <div className="showcase__divider" style={{ left: `${split}%` }} aria-hidden="true">
               <span className="showcase__knob" />
            </div>

            <input
               className="showcase__range"
               type="range"
               min={8}
               max={92}
               value={split}
               aria-label="Before and after split"
               onChange={(event) => setSplit(Number(event.target.value))}
            />
         </div>
      </figure>
   );
}
