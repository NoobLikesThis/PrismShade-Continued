import { useId } from "react";

interface LogoProps {
   size?: number;
}

// The macOS app's mark, redrawn as vectors: the rounded plate, the aperture
// outline and the small square inside it. It is drawn rather than shipped as a PNG
// so the plate follows the accent like everything else in the shell - the macOS
// build ships one blue bitmap, which is the one thing that could not.
export function Logo({ size = 28 }: LogoProps) {
   const id = useId().replace(/:/g, "");
   const plate = `${id}-plate`;
   const gloss = `${id}-gloss`;

   return (
      <svg
         className="logo"
         width={size}
         height={size}
         viewBox="0 0 64 64"
         role="img"
         aria-label="PrismShade"
         focusable="false"
      >
         <defs>
            <linearGradient id={plate} x1="8" y1="2" x2="56" y2="64" gradientUnits="userSpaceOnUse">
               <stop stopColor="var(--accent-hover, var(--accent))" />
               <stop offset="0.55" stopColor="var(--accent)" />
               <stop offset="1" stopColor="color-mix(in srgb, var(--accent) 62%, black)" />
            </linearGradient>
            <linearGradient id={gloss} x1="32" y1="6" x2="32" y2="40" gradientUnits="userSpaceOnUse">
               <stop stopColor="#ffffff" stopOpacity="0.22" />
               <stop offset="1" stopColor="#ffffff" stopOpacity="0" />
            </linearGradient>
         </defs>

         <rect width="64" height="64" rx="15" fill={`url(#${plate})`} />
         <rect width="64" height="64" rx="15" fill={`url(#${gloss})`} />

         {/* The aperture: an outline with a small square inside it, as the app icon
             draws it, held off the plate's edge by the same margin. Drawn in the
             on-primary ink so it stays legible on the light Material 3 primary plate. */}
         <rect
            x="13.6"
            y="13.6"
            width="36.8"
            height="36.8"
            rx="9.4"
            fill="none"
            stroke="var(--accent-ink, #ffffff)"
            strokeOpacity="0.93"
            strokeWidth="2.6"
         />
         <rect x="26" y="26" width="12" height="12" rx="4" fill="var(--accent-ink, #ffffff)" fillOpacity="0.95" />
      </svg>
   );
}
