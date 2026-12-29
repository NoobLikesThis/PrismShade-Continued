import { RiArrowRightCircleLine, RiCheckLine, RiCloseLine, RiErrorWarningFill, RiTimeLine } from "@remixicon/react";

import type { Action, Step, StepState } from "../status";

interface SetupListProps {
   steps: Step[];
   onAction: (action: Action) => void;
}

function Mark({ state }: { state: StepState }) {
   return (
      <span className={`setup__mark setup__mark--${state}`} aria-hidden="true">
         {state === "ok" ? (
            <RiCheckLine size={11} />
         ) : state === "warn" ? (
            <RiErrorWarningFill size={11} />
         ) : state === "bad" ? (
            <RiCloseLine size={11} />
         ) : state === "todo" ? (
            <RiArrowRightCircleLine size={12} />
         ) : (
            <RiTimeLine size={11} />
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
      <ul className="setup">
         {steps.map((step) => (
            <li key={step.id} className="setup__item">
               <Mark state={step.state} />
               <span className="setup__text" title={step.detail}>
                  <span className="setup__title">
                     {step.title}
                     <span className="sr-only">: {STATE_LABEL[step.state]}</span>
                  </span>
                  <span className="setup__detail">{step.detail}</span>
               </span>
               {step.action !== null ? (
                  <button type="button" className="button" onClick={() => onAction(step.action as Action)}>
                     {step.action.label}
                  </button>
               ) : null}
            </li>
         ))}
      </ul>
   );
}
