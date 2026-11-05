import { RiCloseLine, RiSquareLine, RiSubtractLine } from "@remixicon/react";
import { getCurrentWindow } from "@tauri-apps/api/window";

async function act(command: "minimize" | "toggleMaximize" | "close") {
   try {
      await getCurrentWindow()[command]();
   } catch {
      // In the browser preview there is no window to control.
   }
}

// The window has no native frame, so its drag strip and its three buttons are drawn here.
export function TitleBar() {
   return (
      <div className="winbar">
         <button type="button" className="winbar__button" aria-label="Minimize" onClick={() => void act("minimize")}>
            <RiSubtractLine size={14} aria-hidden="true" />
         </button>
         <button type="button" className="winbar__button" aria-label="Maximize" onClick={() => void act("toggleMaximize")}>
            <RiSquareLine size={12} aria-hidden="true" />
         </button>
         <button
            type="button"
            className="winbar__button winbar__button--close"
            aria-label="Close"
            onClick={() => void act("close")}
         >
            <RiCloseLine size={14} aria-hidden="true" />
         </button>
      </div>
   );
}
