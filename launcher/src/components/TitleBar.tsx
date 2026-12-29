import {
   RiCloseLine,
   RiPulseLine,
   RiSettings3Fill,
   RiSettings3Line,
   RiSquareLine,
   RiSubtractLine,
} from "@remixicon/react";
import { getCurrentWindow } from "@tauri-apps/api/window";
import { motion } from "motion/react";

import type { RobloxAccount } from "../api";
import type { Chip } from "../status";
import { Avatar } from "./Avatar";
import { Logo } from "./Logo";
import type { Page } from "../page";

async function act(command: "minimize" | "toggleMaximize" | "close") {
   try {
      await getCurrentWindow()[command]();
   } catch {
      // In the browser preview there is no window to control.
   }
}

const NAV_ITEMS: readonly { page: Page; label: string }[] = [
   { page: "home", label: "Home" },
   { page: "games", label: "Games" },
   { page: "shaders", label: "Effects" },
   { page: "dlss", label: "Upscaling" },
   { page: "captures", label: "Captures" },
   { page: "diagnostics", label: "Diagnostics" },
];

interface TitleBarProps {
   page: Page;
   onPage: (page: Page) => void;
   chip: Chip;
   accountName: string | null;
   account: RobloxAccount | null;
   minimal?: boolean;
   onOpenDiagnostics: () => void;
   onOpenSettings: () => void;
}

// Floating PrismShade × BLOWOUT glass header:
// Left-grouped brand + luminous accent-pill nav dock, drag gap, right frosted status pill + settings + avatar.
export function TitleBar({
   page,
   onPage,
   chip,
   accountName,
   account,
   minimal = false,
   onOpenDiagnostics,
   onOpenSettings,
}: TitleBarProps) {
   const displayName = account !== null ? account.displayName || account.username : accountName ?? "Player";

   return (
      <header className={`topbar${minimal ? " topbar--minimal" : ""}`} data-tauri-drag-region>
         <div className="topbar__cluster" data-tauri-drag-region>
            <button
               type="button"
               className="topbar__brand"
               aria-label="PrismShade Home"
               onClick={() => {
                  if (!minimal) onPage("home");
               }}
            >
               <Logo size={26} />
               <span className="topbar__name">PrismShade</span>
            </button>

            {!minimal ? (
               <nav className="topnav" aria-label="Main navigation">
                  {NAV_ITEMS.map((item) => {
                     const active = page === item.page;
                     return (
                        <button
                           key={item.page}
                           type="button"
                           className={`topnav__item${active ? " is-active" : ""}`}
                           aria-current={active ? "page" : undefined}
                           onClick={() => onPage(item.page)}
                        >
                           {active ? (
                              <motion.span
                                 layoutId="topnav-pill"
                                 className="topnav__pill"
                                 transition={{ type: "spring", stiffness: 460, damping: 36 }}
                              />
                           ) : null}
                           <span className="topnav__label">{item.label}</span>
                        </button>
                     );
                  })}
               </nav>
            ) : null}
         </div>

         <div className="topbar__drag" data-tauri-drag-region />

         <div className="topbar__tools">
            {!minimal ? (
               <>
                  <button
                     type="button"
                     className={`glass-status glass-status--${chip.tone}${page === "diagnostics" ? " is-active" : ""}`}
                     title="Open diagnostics"
                     aria-label={`Status: ${chip.text}. Open diagnostics`}
                     onClick={onOpenDiagnostics}
                  >
                     <span className="glass-status__dot" aria-hidden="true" />
                     <span className="glass-status__text">{chip.text}</span>
                     <RiPulseLine size={13} className="glass-status__icon" aria-hidden="true" />
                  </button>

                  <button
                     type="button"
                     className={`glass-icon-btn${page === "settings" ? " is-active" : ""}`}
                     title="Settings"
                     aria-label="Settings"
                     aria-current={page === "settings" ? "page" : undefined}
                     onClick={onOpenSettings}
                  >
                     {page === "settings" ? <RiSettings3Fill size={15} aria-hidden="true" /> : <RiSettings3Line size={15} aria-hidden="true" />}
                  </button>

                  <button
                     type="button"
                     className={`glass-avatar${account !== null ? " is-linked" : ""}`}
                     title={account !== null ? `@${account.username} — Account & settings` : `${displayName} — Settings`}
                     aria-label="Account and settings"
                     onClick={onOpenSettings}
                  >
                     <Avatar name={displayName} src={account?.avatarUrl} size={24} />
                     <span className="glass-avatar__name">{displayName}</span>
                  </button>
               </>
            ) : null}

            <div className="titlebar__buttons">
               <button type="button" className="titlebar__button" aria-label="Minimize" onClick={() => void act("minimize")}>
                  <RiSubtractLine size={14} aria-hidden="true" />
               </button>
               <button type="button" className="titlebar__button" aria-label="Maximize" onClick={() => void act("toggleMaximize")}>
                  <RiSquareLine size={11} aria-hidden="true" />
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
