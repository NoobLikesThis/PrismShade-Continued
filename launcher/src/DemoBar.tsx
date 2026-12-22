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
export function DemoBar() {
   async function restartOnboarding() {
      await saveSettings({ ...(await getSettings()), onboarded: false });
   }

   return (
      <div className="demo" role="group" aria-label="Demo controls">
         <span className="demo__label">Demo</span>
         <button type="button" className="demo__button demo__button--primary" onClick={() => void restartOnboarding()}>
            Restart onboarding
         </button>
         {SCENES.map((scene) => (
            <a key={scene.name} className="demo__button" href={`?preview=${scene.name}`}>
               {scene.label}
            </a>
         ))}
      </div>
   );
}
