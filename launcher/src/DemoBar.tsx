import { RiCloseLine, RiFlaskLine } from "@remixicon/react";
import { useEffect, useState } from "react";

import { getSettings, saveSettings } from "./api";

const SCENES = [
   { name: "ready", label: "Ready" },
   { name: "waiting", label: "Waiting" },
   { name: "rendering", label: "Rendering" },
   { name: "failed", label: "Failed" },
   { name: "setup", label: "No kit" },
   { name: "noengine", label: "No engine" },
   { name: "limited", label: "Limited engine" },
   { name: "onboarding", label: "Tour" },
] as const;

// Only shown in the browser preview, where there is no real app to restart.
// Collapsed to a corner pill by default so it never sits over the page content.
export function DemoBar() {
   const [open, setOpen] = useState(false);

   useEffect(() => {
      document.documentElement.dataset.demo = "1";
      const onKey = (event: KeyboardEvent) => {
         if (event.key === "Escape") setOpen(false);
      };
      document.addEventListener("keydown", onKey);
      return () => {
         delete document.documentElement.dataset.demo;
         document.removeEventListener("keydown", onKey);
      };
   }, []);

   async function restartOnboarding() {
      await saveSettings({ ...(await getSettings()), onboarded: false });
   }

   return (
      <div className={open ? "demo demo--open" : "demo"}>
         {open ? (
            <div className="demo__panel" role="group" aria-label="Demo controls">
               <div className="demo__head">
                  <span className="demo__label">Preview scenes</span>
                  <button type="button" className="demo__close" aria-label="Collapse demo controls" onClick={() => setOpen(false)}>
                     <RiCloseLine size={15} aria-hidden="true" />
                  </button>
               </div>
               <button type="button" className="demo__button demo__button--restart" onClick={() => void restartOnboarding()}>
                  Restart onboarding
               </button>
               <div className="demo__scenes">
                  {SCENES.map((scene) => (
                     <a key={scene.name} className="demo__button" href={`?preview=${scene.name}`}>
                        {scene.label}
                     </a>
                  ))}
               </div>
            </div>
         ) : (
            <button type="button" className="demo__toggle" aria-label="Open demo controls" onClick={() => setOpen(true)}>
               <RiFlaskLine size={14} aria-hidden="true" />
               Demo
            </button>
         )}
      </div>
   );
}
