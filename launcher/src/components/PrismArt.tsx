import { useId } from "react";

import logoUrl from "../assets/prismshade-logo.svg";

// Hero artwork: the official PrismShade mark on the right, with a white beam
// entering from the top right and a quiet spectrum leaving its glass tile,
// over a starfield. Drawn as SVG + the brand SVG so it stays sharp at any size.
const STARS: readonly [number, number, number, number][] = [
   [612, 42, 1.2, 0.55], [668, 28, 0.9, 0.4], [742, 62, 1.4, 0.65], [798, 34, 1, 0.45],
   [842, 88, 1.3, 0.6], [874, 46, 0.8, 0.35], [566, 96, 0.9, 0.35], [702, 86, 0.8, 0.3],
   [774, 118, 1.1, 0.45], [862, 152, 1.2, 0.5], [822, 202, 0.9, 0.3], [882, 238, 1.4, 0.55],
   [760, 292, 1.1, 0.4], [834, 316, 0.9, 0.35], [690, 326, 1.2, 0.45], [592, 218, 0.8, 0.25],
   [626, 322, 1, 0.3], [536, 54, 0.8, 0.25], [488, 122, 0.9, 0.22], [446, 44, 0.7, 0.2],
   [356, 78, 0.8, 0.18], [282, 36, 0.7, 0.16], [196, 102, 0.8, 0.15], [96, 60, 0.7, 0.12],
   [890, 300, 1, 0.4], [812, 276, 0.8, 0.3], [640, 140, 0.8, 0.25],
];

export function PrismArt() {
   const id = useId().replace(/:/g, "");
   const glow = `${id}-glow`;
   const beam = `${id}-beam`;
   const blur = `${id}-blur`;
   const soft = `${id}-soft`;
   const ray = (color: string) => `${id}-${color}`;
   const rays: readonly [string, string][] = [
      ["blue", "#6ea8ff"],
      ["cyan", "#59d8ff"],
      ["teal", "#52e0c0"],
      ["amber", "#f2c56a"],
      ["rose", "#ff8fa8"],
   ];

   return (
      <div className="hero__art" aria-hidden="true">
         <svg className="hero__beam" viewBox="0 0 900 360" preserveAspectRatio="xMidYMid slice" focusable="false">
            <defs>
               <radialGradient id={glow} cx="50%" cy="50%" r="50%">
                  <stop offset="0" stopColor="#5f8cff" stopOpacity="0.42" />
                  <stop offset="0.48" stopColor="#2c4fa8" stopOpacity="0.18" />
                  <stop offset="1" stopColor="#0a0d15" stopOpacity="0" />
               </radialGradient>
               <linearGradient id={beam} x1="1" y1="0" x2="0" y2="1">
                  <stop offset="0" stopColor="#ffffff" stopOpacity="0" />
                  <stop offset="0.55" stopColor="#f2f7ff" stopOpacity="0.85" />
                  <stop offset="1" stopColor="#ffffff" stopOpacity="0.95" />
               </linearGradient>
               {rays.map(([name, hex]) => (
                  <linearGradient key={name} id={ray(name)} x1="0" y1="0" x2="1" y2="0">
                     <stop offset="0" stopColor={hex} stopOpacity="0.62" />
                     <stop offset="0.5" stopColor={hex} stopOpacity="0.3" />
                     <stop offset="1" stopColor={hex} stopOpacity="0" />
                  </linearGradient>
               ))}
               <filter id={blur} x="-40%" y="-40%" width="180%" height="180%">
                  <feGaussianBlur stdDeviation="12" />
               </filter>
               <filter id={soft} x="-40%" y="-40%" width="180%" height="180%">
                  <feGaussianBlur stdDeviation="2.2" />
               </filter>
            </defs>

            <rect width="900" height="360" fill="#080b12" />
            <ellipse cx="676" cy="180" rx="300" ry="230" fill={`url(#${glow})`} />

            {STARS.map(([x, y, r, o], index) => (
               <circle key={index} cx={x} cy={y} r={r} fill="#e8f0ff" opacity={o} />
            ))}

            {/* Spectral fan leaving the right edge of the logo. */}
            {rays.map(([name], index) => {
               const yEnd = 32 + index * 68;
               return (
                  <polygon
                     key={name}
                     points={`738,176 900,${yEnd - 22} 900,${yEnd + 30}`}
                     fill={`url(#${ray(name)})`}
                     filter={`url(#${soft})`}
                     opacity="0.9"
                  />
               );
            })}

            {/* Incoming white beam into the top-right of the logo. */}
            <line x1="866" y1="-10" x2="716" y2="118" stroke={`url(#${beam})`} strokeWidth="4.5" strokeLinecap="round" filter={`url(#${soft})`} />
            <line x1="866" y1="-10" x2="716" y2="118" stroke="#ffffff" strokeOpacity="0.72" strokeWidth="1.5" strokeLinecap="round" />

            {/* Halo and floor reflection behind the mark. */}
            <ellipse cx="676" cy="182" rx="112" ry="112" fill="#5b8cff" opacity="0.18" filter={`url(#${blur})`} />
            <ellipse cx="676" cy="300" rx="132" ry="13" fill="#5b8cff" opacity="0.2" filter={`url(#${blur})`} />
         </svg>
         <img className="hero__logo" src={logoUrl} alt="" draggable={false} />
      </div>
   );
}
