import { RiCheckLine, RiCloseLine, RiErrorWarningFill, RiSubtractLine } from "@remixicon/react";
import { motion } from "motion/react";

import type { Action, Step, StepState } from "../status";

interface SetupListProps {
   steps: Step[];
   onAction: (action: Action) => void;
}

const LIST = {
   hidden: {},
   shown: { transition: { staggerChildren: 0.06, delayChildren: 0.1 } },
} as const;

const ITEM = {
   hidden: { opacity: 0, y: 12 },
   shown: { opacity: 1, y: 0, transition: { type: "spring", stiffness: 320, damping: 30 } },
} as const;

function Mark({ state }: { state: StepState }) {
   return (
      <span className={`setup__mark setup__mark--${state}`} aria-hidden="true">
         {state === "ok" ? (
            <RiCheckLine size={12} />
         ) : state === "warn" ? (
            <RiErrorWarningFill size={12} />
         ) : state === "bad" ? (
            <RiCloseLine size={12} />
         ) : (
            <RiSubtractLine size={12} />
         )}
      </span>
   );
}

const STATE_LABEL: Record<StepState, string> = {
   ok: "Done",
   todo: "To do",
   warn: "Check this",
   wait: "Waiting",
   bad: "Failed",
};

export function SetupList({ steps, onAction }: SetupListProps) {
   return (
      <motion.ul className="setup" variants={LIST} initial="hidden" animate="shown">
         {steps.map((step) => (
            <motion.li key={step.id} className="setup__item" variants={ITEM} layout="position">
               <Mark state={step.state} />
               <span className="setup__text">
                  <span className="setup__title">
                     {step.title}
                     <span className="sr-only">: {STATE_LABEL[step.state]}</span>
                  </span>
                  <span className="setup__detail">{step.detail}</span>
               </span>
               {step.action !== null ? (
                  <motion.button
                     type="button"
                     className="button"
                     whileTap={{ scale: 0.96 }}
                     onClick={() => onAction(step.action as Action)}
                  >
                     {step.action.label}
                  </motion.button>
               ) : null}
            </motion.li>
         ))}
      </motion.ul>
   );
}
