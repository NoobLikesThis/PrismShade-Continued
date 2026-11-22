interface LogoProps {
   size?: number;
}

// The mark: a rounded square with a diagonal, drawn rather than shipped as a
// PNG so it takes the accent colour like everything else in the shell. The
// previous file was a bitmap, which meant the icon was always the same colour
// while every other element followed the accent.
export function Logo({ size = 28 }: LogoProps) {
   return (
      <svg
         className="logo"
         width={size}
         height={size}
         viewBox="0 0 32 32"
         role="img"
         aria-label="PrismShade"
         focusable="false"
      >
         <rect
            x="4.5"
            y="4.5"
            width="23"
            height="23"
            rx="7"
            fill="none"
            stroke="currentColor"
            strokeWidth="2.4"
         />
         <path d="M10.5 21.5 21.5 10.5" stroke="currentColor" strokeWidth="2.4" strokeLinecap="round" />
      </svg>
   );
}
