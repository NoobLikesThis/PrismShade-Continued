import { RiCloseLine, RiSquareLine, RiSubtractLine } from "@remixicon/react";
import { getCurrentWindow } from "@tauri-apps/api/window";

import type { RobloxAccount, Stage } from "../api";
import { sessionChip } from "../status";
import { Logo } from "./Logo";

async function act(command: "minimize" | "toggleMaximize" | "close") {
   try {
      await getCurrentWindow()[command]();
   } catch {
      // In the browser preview there is no window to control.
   }
}

interface TitleBarProps {
   pageLabel: string;
   running: boolean;
   stage: Stage;
   accountName: string | null;
   account: RobloxAccount | null;
   minimal?: boolean;
   onOpenDiagnostics: () => void;
   onOpenSettings: () => void;
}

// Custom window chrome: brand, current section, session status, account shortcut and
// the three window buttons. The empty stretch and brand are the drag region.
export function TitleBar({
   pageLabel,
   running,
   stage,
   accountName,
   account,
   minimal = false,
   onOpenDiagnostics,
   onOpenSettings,
}: TitleBarProps) {
   const chip = sessionChip(running, stage);
   const displayName = account !== null ? account.displayName || account.username : accountName ?? "Player";
   const initial = displayName.trim().charAt(0).toUpperCase() || "P";

   return (
      <header className="topbar" data-tauri-drag-region>
         <div className="topbar__brand" data-tauri-drag-region>
            <Logo size={28} />
            <span className="topbar__name" data-tauri-drag-region>
               PrismShade
            </span>
            <span className="topbar__tag" data-tauri-drag-region>
               Windows
            </span>
         </div>
         {!minimal ? (
            <>
               <span className="topbar__sep" data-tauri-drag-region aria-hidden="true" />
               <span className="topbar__page" data-tauri-drag-region>
                  {pageLabel}
               </span>
            </>
         ) : null}

         <div className="topbar__drag" data-tauri-drag-region />

         <div className="topbar__tools">
            {!minimal ? (
               <>
                  <button
                     type="button"
                     className={`status-pill status-pill--${chip.tone}`}
                     title="Open diagnostics"
                     onClick={onOpenDiagnostics}
                  >
                     <span className="status-pill__dot" aria-hidden="true" />
                     {chip.text}
                  </button>

                  <button
                     type="button"
                     className={account !== null ? "account-chip account-chip--linked" : "account-chip"}
                     title={account !== null ? `@${account.username} — settings and account` : "Settings and account"}
                     onClick={onOpenSettings}
                  >
                     <span className="account-chip__avatar" aria-hidden="true">
                        {account?.avatarUrl ? <img src={account.avatarUrl} alt="" draggable={false} /> : initial}
                     </span>
                     <span className="account-chip__name">{displayName}</span>
                  </button>
               </>
            ) : null}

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
      </header>
   );
}
