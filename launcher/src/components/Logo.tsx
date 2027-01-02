import logoUrl from "../assets/dazed-logo.svg";

interface LogoProps {
   size?: number;
   className?: string;
}

// The official Dazed launcher mark (the rotated glass tile in the blue squircle),
// used directly from the brand SVG so every surface shows the real logo.
export function Logo({ size = 28, className }: LogoProps) {
   return (
      <img
         className={className ? `logo ${className}` : "logo"}
         src={logoUrl}
         width={size}
         height={size}
         alt=""
         role="img"
         aria-label="Dazed"
         draggable={false}
      />
   );
}
