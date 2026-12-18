import { RiBrushFill, RiBrushLine, RiFlashlightFill, RiFlashlightLine, RiHome5Fill, RiHome5Line, RiMovie2Fill, RiMovie2Line, RiSettings3Fill, RiSettings3Line, RiSnowflakeLine, RiTerminalBoxFill, RiTerminalBoxLine } from "@remixicon/react";

import { Logo } from "./Logo";

export type Page = "home" | "shaders" | "dlss" | "captures" | "diagnostics" | "settings";

interface SidebarProps {
   page: Page;
   onPage: (page: Page) => void;
}

interface Item {
   page: Page;
   label: string;
   icon: React.ReactNode;
   active: React.ReactNode;
}

// The reference groups its rail by what a row belongs to, with a small heading
// over each group. Same shape here: play, then the overlay's own tools, then the
// things that look after the launcher.
const GROUPS: readonly { title: string; items: readonly Item[] }[] = [
   {
      title: "Play",
      items: [
         {
            page: "home",
            label: "Home",
            icon: <RiHome5Line size={18} aria-hidden="true" />,
            active: <RiHome5Fill size={18} aria-hidden="true" />,
         },
      ],
   },
   {
      title: "PrismShade",
      items: [
         {
            page: "shaders",
            label: "Effects",
            icon: <RiBrushLine size={18} aria-hidden="true" />,
            active: <RiBrushFill size={18} aria-hidden="true" />,
         },
         {
            page: "dlss",
            label: "AI Upscaling",
            icon: <RiFlashlightLine size={18} aria-hidden="true" />,
            active: <RiFlashlightFill size={18} aria-hidden="true" />,
         },
         {
            page: "captures",
            label: "Recordings",
            icon: <RiMovie2Line size={18} aria-hidden="true" />,
            active: <RiMovie2Fill size={18} aria-hidden="true" />,
         },
      ],
   },
   {
      title: "Launcher",
      items: [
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
      ],
   },
];

export function Sidebar({ page, onPage }: SidebarProps) {
   return (
      <aside className="sidebar">
         <div className="brand">
            <Logo size={30} />
            <div className="brand__stack">
               <span className="brand__name">PrismShade</span>
               <span className="holiday-badge"><RiSnowflakeLine size={11} aria-hidden="true" /> Holiday Edition</span>
            </div>
         </div>

         <nav className="sidebar__nav" aria-label="Pages">
            {GROUPS.map((group) => (
               <div className="sidebar__group" key={group.title}>
                  <h2 className="sidebar__title">{group.title}</h2>

                  {group.items.map((item) => {
                     const active = page === item.page;

                     return (
                        <button
                           key={item.page}
                           type="button"
                           className={active ? "row row--nav row--active" : "row row--nav"}
                           aria-current={active ? "page" : undefined}
                           title={item.label}
                           onClick={() => onPage(item.page)}
                        >
                           {active ? item.active : item.icon}
                           <span className="row__name">{item.label}</span>
                        </button>
                     );
                  })}
               </div>
            ))}
         </nav>

         <p className="sidebar__foot">Windows</p>
      </aside>
   );
}
