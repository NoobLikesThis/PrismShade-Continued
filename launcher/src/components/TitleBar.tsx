import { RiCloseLine, RiSquareLine, RiSubtractLine } from "@remixicon/react";
import { getCurrentWindow } from "@tauri-apps/api/window";

import type { Stage } from "../api";
import { sessionChip } from "../status";

async function act(command: "minimize" | "toggleMaximize" | "close") {
   try {
      await getCurrentWindow()[command]();
   } catch {
      // In the browser preview there is no window to control.
   }
}

interface TitleBarProps {
   running: boolean;
   stage: Stage;
}

// The window has no native frame, so the drag strip, the status pill and the
// three buttons are all drawn here. The pill is the reference's: one dot and a
// word for what the session is doing, at the far end of the bar.
export function TitleBar({ running, stage }: TitleBarProps) {
   const chip = sessionChip(running, stage);

   return (
      <div className="titlebar" data-tauri-drag-region>
         <span className={`status-pill status-pill--${chip.tone}`} role="status">
            <span className="status-pill__dot" aria-hidden="true" />
            {chip.text}
         </span>

         <div className="titlebar__buttons">
            <button type="button" className="titlebar__button" aria-label="Minimize" onClick={() => void act("minimize")}>
               <RiSubtractLine size={14} aria-hidden="true" />
            </button>
            <button type="button" className="titlebar__button" aria-label="Maximize" onClick={() => void act("toggleMaximize")}>
               <RiSquareLine size={12} aria-hidden="true" />
            </button>
            <button
               type="button"
               className="titlebar__button titlebar__button--close"
               aria-label="Close"
               onClick={() => void act("close")}
            >
               <RiCloseLine size={14} aria-hidden="true" />
            </button>
         </div>
      </div>
   );
}
