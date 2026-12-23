import type { CSSProperties } from "react";

interface AvatarProps {
   name: string | null | undefined;
   src?: string | null;
   size?: number;
}

// One avatar everywhere: the Roblox image when available, otherwise the same
// initial circle, in the same accent tint, at the requested size.
export function Avatar({ name, src = null, size = 28 }: AvatarProps) {
   const initial = (name ?? "").trim().charAt(0).toUpperCase() || "P";
   const hasImage = src !== null && src !== "";

   return (
      <span
         className={hasImage ? "avatar" : "avatar avatar--initial"}
         style={{ "--avatar-size": `${size}px` } as CSSProperties}
         aria-hidden="true"
      >
         {hasImage ? <img src={src} alt="" draggable={false} /> : initial}
      </span>
   );
}
