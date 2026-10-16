import { motion, useMotionValue, useSpring } from "motion/react";

interface MagneticProps {
   className?: string;
   disabled?: boolean;
   onClick: () => void;
   children: React.ReactNode;
}

const PULL = 0.08;
const SPRING = { stiffness: 260, damping: 18, mass: 0.4 } as const;

// A button that leans toward the pointer a few pixels, and springs back when it leaves.
export function Magnetic({ className, disabled, onClick, children }: MagneticProps) {
   const x = useSpring(useMotionValue(0), SPRING);
   const y = useSpring(useMotionValue(0), SPRING);

   return (
      <motion.button
         type="button"
         className={className}
         disabled={disabled}
         style={{ x, y }}
         whileTap={{ scale: 0.96 }}
         onPointerMove={(event) => {
            if (disabled) {
               return;
            }

            const box = event.currentTarget.getBoundingClientRect();

            x.set((event.clientX - (box.left + box.width / 2)) * PULL);
            y.set((event.clientY - (box.top + box.height / 2)) * PULL);
         }}
         onPointerLeave={() => {
            x.set(0);
            y.set(0);
         }}
         onClick={onClick}
      >
         {children}
      </motion.button>
   );
}
