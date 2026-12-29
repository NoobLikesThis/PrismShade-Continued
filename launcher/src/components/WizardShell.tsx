import { RiCheckLine } from "@remixicon/react";
import { AnimatePresence, motion } from "motion/react";
import { useEffect, useRef } from "react";

import { Logo } from "./Logo";
import { PrismArt } from "./PrismArt";

interface WizardShellProps {
   steps: readonly string[];
   step: number;
   // Changes whenever the content on the right should transition, even within one step.
   contentKey: string;
   label: string;
   overlay?: boolean;
   wide?: boolean;
   children: React.ReactNode;
}

const FOCUSABLE = 'button:not([disabled]), [href], input:not([disabled]), select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';

export function WizardShell({ steps, step, contentKey, label, overlay = false, wide = false, children }: WizardShellProps) {
   const root = useRef<HTMLDivElement>(null);

   // Keep keyboard focus inside the tour while it is open and hand it to the
   // first control of each step when the step changes.
   useEffect(() => {
      const node = root.current;
      if (node === null) return;

      // Wait for the previous step to finish exiting (AnimatePresence wait) before
      // taking focus, or the target is about to unmount and focus drops to the body.
      const timer = window.setTimeout(() => {
         const first = node.querySelector<HTMLElement>(`.wizard__content ${FOCUSABLE.split(",")[0]}`) ?? node.querySelector<HTMLElement>(FOCUSABLE);
         first?.focus({ preventScroll: true });
      }, 260);

      return () => window.clearTimeout(timer);
   }, [contentKey]);

   useEffect(() => {
      const node = root.current;
      if (node === null) return;

      const onKey = (event: KeyboardEvent) => {
         if (event.key !== "Tab") return;
         const items = Array.from(node.querySelectorAll<HTMLElement>(FOCUSABLE)).filter((item) => item.offsetParent !== null);
         if (items.length === 0) return;
         const first = items[0];
         const last = items[items.length - 1];
         const active = document.activeElement;

         if (event.shiftKey && (active === first || !node.contains(active))) {
            event.preventDefault();
            last.focus();
         } else if (!event.shiftKey && (active === last || !node.contains(active))) {
            event.preventDefault();
            first.focus();
         }
      };

      node.addEventListener("keydown", onKey);
      return () => node.removeEventListener("keydown", onKey);
   }, [step]);

   return (
      <div
         ref={root}
         className={`wizard${overlay ? " wizard--overlay" : ""}`}
         role={overlay ? "dialog" : undefined}
         aria-modal={overlay || undefined}
         aria-label={label}
      >
         <aside className="wizard__side">
            <div className="wizard__brand">
               <Logo size={54} />
               <p className="wizard__name">PrismShade</p>
               <p className="wizard__product">Windows · First-run setup</p>
            </div>
            <ol className="steps" aria-label="Progress">
               {steps.map((name, index) => (
                  <li
                     key={name}
                     className={`steps__item${index === step ? " steps__item--on" : index < step ? " steps__item--done" : ""}`}
                     aria-current={index === step ? "step" : undefined}
                  >
                     <span className="steps__mark" aria-hidden="true">
                        <AnimatePresence mode="wait" initial={false}>
                           <motion.span
                              key={index < step ? "done" : "num"}
                              className="steps__glyph"
                              initial={{ opacity: 0, scale: 0.5 }}
                              animate={{ opacity: 1, scale: 1 }}
                              exit={{ opacity: 0, scale: 0.5 }}
                              transition={{ duration: 0.14 }}
                           >
                              {index < step ? <RiCheckLine size={11} /> : index + 1}
                           </motion.span>
                        </AnimatePresence>
                     </span>
                     {name}
                  </li>
               ))}
            </ol>
         </aside>
         <section className={wide ? "wizard__main wizard__main--welcome" : "wizard__main"}>
            <div className="wizard__art" aria-hidden="true">
               <PrismArt />
            </div>
            <nav className="wizard__stepper" aria-label="Setup progress">
               <ol className="hsteps">
                  {steps.map((name, index) => (
                     <li
                        key={name}
                        className={`hsteps__item${index === step ? " hsteps__item--on" : index < step ? " hsteps__item--done" : ""}`}
                        aria-current={index === step ? "step" : undefined}
                     >
                        <span className="hsteps__mark" aria-hidden="true">
                           {index < step ? <RiCheckLine size={11} /> : index + 1}
                        </span>
                        <span className="hsteps__label">{name}</span>
                     </li>
                  ))}
               </ol>
            </nav>
            <AnimatePresence mode="wait" initial={false}>
               <motion.div
                  key={contentKey}
                  className={wide ? "wizard__content wizard__content--wide" : "wizard__content"}
                  initial={{ opacity: 0, x: 22 }}
                  animate={{ opacity: 1, x: 0 }}
                  exit={{ opacity: 0, x: -22 }}
                  transition={{ duration: 0.22, ease: [0.22, 1, 0.36, 1] }}
               >
                  {children}
               </motion.div>
            </AnimatePresence>
         </section>
      </div>
   );
}

// A tick that draws itself, used when something finishes.
export function DrawnCheck() {
   return (
      <span className="done-mark" aria-hidden="true">
         <svg viewBox="0 0 48 48" width="46" height="46" fill="none">
            <motion.rect x="5" y="5" width="38" height="38" rx="11" stroke="currentColor" strokeWidth="2" initial={{ pathLength: 0 }} animate={{ pathLength: 1 }} transition={{ duration: 0.55, ease: "easeOut" }} />
            <motion.path d="M15 25 L21.5 31.5 L33 17" stroke="currentColor" strokeWidth="3" strokeLinecap="round" strokeLinejoin="round" initial={{ pathLength: 0 }} animate={{ pathLength: 1 }} transition={{ duration: 0.4, delay: 0.4, ease: "easeOut" }} />
         </svg>
      </span>
   );
}
