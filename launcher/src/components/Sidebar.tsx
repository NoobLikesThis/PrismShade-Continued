import {
   RiBrushFill,
   RiBrushLine,
   RiFlashlightFill,
   RiFlashlightLine,
   RiGamepadFill,
   RiGamepadLine,
   RiHome5Fill,
   RiHome5Line,
   RiMovie2Fill,
   RiMovie2Line,
   RiSettings3Fill,
   RiSettings3Line,
   RiTerminalBoxFill,
   RiTerminalBoxLine,
} from "@remixicon/react";

export type Page = "home" | "games" | "shaders" | "dlss" | "captures" | "diagnostics" | "settings";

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

const PRIMARY: readonly Item[] = [
   {
      page: "home",
      label: "Home",
      icon: <RiHome5Line size={19} aria-hidden="true" />,
      active: <RiHome5Fill size={19} aria-hidden="true" />,
   },
   {
      page: "games",
      label: "Games",
      icon: <RiGamepadLine size={19} aria-hidden="true" />,
      active: <RiGamepadFill size={19} aria-hidden="true" />,
   },
   {
      page: "shaders",
      label: "Effects",
      icon: <RiBrushLine size={19} aria-hidden="true" />,
      active: <RiBrushFill size={19} aria-hidden="true" />,
   },
   {
      page: "dlss",
      label: "Upscaling",
      icon: <RiFlashlightLine size={19} aria-hidden="true" />,
      active: <RiFlashlightFill size={19} aria-hidden="true" />,
   },
   {
      page: "captures",
      label: "Captures",
      icon: <RiMovie2Line size={19} aria-hidden="true" />,
      active: <RiMovie2Fill size={19} aria-hidden="true" />,
   },
];

const SYSTEM: readonly Item[] = [
   {
      page: "diagnostics",
      label: "Diagnostics",
      icon: <RiTerminalBoxLine size={19} aria-hidden="true" />,
      active: <RiTerminalBoxFill size={19} aria-hidden="true" />,
   },
   {
      page: "settings",
      label: "Settings",
      icon: <RiSettings3Line size={19} aria-hidden="true" />,
      active: <RiSettings3Fill size={19} aria-hidden="true" />,
   },
];

function NavGroup({ items, page, onPage, foot = false }: { items: readonly Item[]; page: Page; onPage: (page: Page) => void; foot?: boolean }) {
   return (
      <nav className={foot ? "rail__nav rail__nav--foot" : "rail__nav"} aria-label={foot ? "System" : "Main"}>
         {items.map((item) => {
            const active = page === item.page;

            return (
               <button
                  key={item.page}
                  type="button"
                  className={active ? "rail__item is-active" : "rail__item"}
                  aria-current={active ? "page" : undefined}
                  aria-label={item.label}
                  title={item.label}
                  onClick={() => onPage(item.page)}
               >
                  {active ? item.active : item.icon}
                  <span>{item.label}</span>
               </button>
            );
         })}
      </nav>
   );
}

export function Sidebar({ page, onPage }: SidebarProps) {
   return (
      <aside className="rail">
         <NavGroup items={PRIMARY} page={page} onPage={onPage} />
         <div className="rail__spacer" />
         <NavGroup items={SYSTEM} page={page} onPage={onPage} foot />
      </aside>
   );
}
