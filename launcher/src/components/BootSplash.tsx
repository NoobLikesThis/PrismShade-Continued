import { useMemo } from "react";

import { Logo } from "./Logo";

// Deterministic starfield for the boot screen: same sky every launch.
function makeStars(count: number) {
   let seed = 0x9e3779b1;
   const next = () => {
      seed = (seed * 1664525 + 1013904223) >>> 0;
      return seed / 0xffffffff;
   };

   return Array.from({ length: count }, () => {
      const size = next() < 0.82 ? 1 + next() * 0.8 : 1.6 + next() * 1.1;
      return {
         left: next() * 100,
         top: next() * 100,
         size,
         opacity: 0.25 + next() * 0.6,
         duration: 3.4 + next() * 4.2,
         delay: next() * 4,
      };
   });
}

export function BootSplash() {
   const stars = useMemo(() => makeStars(74), []);

   return (
      <div className="boot" role="status" aria-label="Loading PrismShade">
         <div className="boot__stars" aria-hidden="true">
            {stars.map((star, index) => (
               <span
                  key={index}
                  className="boot__star"
                  style={{
                     left: `${star.left}%`,
                     top: `${star.top}%`,
                     width: `${star.size}px`,
                     height: `${star.size}px`,
                     opacity: star.opacity,
                     animationDuration: `${star.duration}s`,
                     animationDelay: `-${star.delay}s`,
                  }}
               />
            ))}
         </div>
         <div className="boot__glow" aria-hidden="true" />
         <div className="boot__centre">
            <Logo size={104} />
            <span className="boot__name">PrismShade</span>
            <div className="boot__track" aria-hidden="true">
               <div className="boot__bar" />
            </div>
         </div>
      </div>
   );
}
