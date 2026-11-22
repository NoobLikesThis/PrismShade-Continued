import { RiBrushFill, RiBrushLine, RiHome5Fill, RiHome5Line, RiMovie2Fill, RiMovie2Line, RiPulseLine, RiSettings3Fill, RiSettings3Line, RiTerminalBoxFill, RiTerminalBoxLine } from "@remixicon/react";
import { motion } from "motion/react";

import type { Stage } from "../api";
import { Logo } from "./Logo";

export type Page = "home" | "shaders" | "captures" | "diagnostics" | "settings";

interface SidebarProps {
   page: Page;
   onPage: (page: Page) => void;
   running: boolean;
   stage: Stage;
}

const SPRING = { type: "spring", stiffness: 520, damping: 42 } as const;

const ITEMS: readonly { page: Page; label: string; icon: React.ReactNode; active: React.ReactNode }[] = [
   { page: "home", label: "Home", icon: <RiHome5Line size={18} aria-hidden="true" />, active: <RiHome5Fill size={18} aria-hidden="true" /> },
   {
      page: "shaders",
      label: "Effects",
      icon: <RiBrushLine size={18} aria-hidden="true" />,
      active: <RiBrushFill size={18} aria-hidden="true" />,
   },
   {
      page: "captures",
      label: "Captures",
      icon: <RiMovie2Line size={18} aria-hidden="true" />,
      active: <RiMovie2Fill size={18} aria-hidden="true" />,
   },
   {
      page: "diagnostics",
      label: "Diagnostics",
      icon: <RiTerminalBoxLine size={18} aria-hidden="true" />,
      active: <RiTerminalBoxFill size={18} aria-hidden="true" />,
   },
   {
      page: "settings",
      label: "Settings",
      icon: <RiSettings3Line size={18} aria-hidden="true" />,
      active: <RiSettings3Fill size={18} aria-hidden="true" />,
   },
];

const STAGE_TEXT: Partial<Record<Stage, string>> = {
   waitingForRoblox: "Waiting for Roblox",
   preparing: "Preparing",
   readyForOverlay: "Starting overlay",
   connecting: "Connecting",
   waitingForColor: "Connecting",
   hidden: "Overlay hidden",
   needsFocus: "Needs focus",
   rendering: "Connected",
   stopping: "Stopping",
   failed: "Failed",
};

function statusText(running: boolean, stage: Stage): string {
   return running ? (STAGE_TEXT[stage] ?? "Running") : "Ready when you are";
}

export function Sidebar({ page, onPage, running, stage }: SidebarProps) {
   return (
      <aside className="sidebar">
         <div className="sidebar__drag" data-tauri-drag-region />
         <div className="brand">
            <Logo size={32} />
            <span className="brand__text">
               <span className="brand__name">PrismShade</span>
               <span className="brand__product">Windows</span>
            </span>
         </div>

         <nav className="sidebar__list" aria-label="Pages">
            {ITEMS.map((item) => (
               <button
                  key={item.page}
                  type="button"
                  className={`row row--nav${page === item.page ? " row--active" : ""}`}
                  aria-current={page === item.page ? "page" : undefined}
                  onClick={() => onPage(item.page)}
               >
                  {page === item.page ? <motion.span className="row__active" layoutId="sidebar-active" transition={SPRING} /> : null}
                  {page === item.page ? item.active : item.icon}
                  <span className="row__name">{item.label}</span>
               </button>
            ))}
         </nav>

         <div className="session-chip" data-live={running} data-stage={stage}>
            <span className="session-chip__mark" aria-hidden="true" />
            <span className="session-chip__text">
               <RiPulseLine size={13} aria-hidden="true" />
               {statusText(running, stage)}
            </span>
         </div>
      </aside>
   );
}
