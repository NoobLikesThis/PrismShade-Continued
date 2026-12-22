import type { KitStatus, RobloxStatus, SessionStatus, Stage } from "./api";

export type Tone = "idle" | "live" | "warn" | "bad";

export type Action =
   | { kind: "chooseKit"; label: string }
   | { kind: "start"; label: string }
   | { kind: "openOverlay"; label: string }
   | { kind: "none"; label: string };

export interface Hero {
   tone: Tone;
   kicker: string;
   text: string;
   action: Action;
   canStop: boolean;
   // 0 to 1: how bright and fast the prism in the hero runs.
   energy: number;
}

export type StepState = "ok" | "todo" | "warn" | "wait" | "bad";

export interface Step {
   id: "kit" | "engine" | "addon" | "roblox" | "session";
   title: string;
   detail: string;
   state: StepState;
   action: Action | null;
}

function kitReady(kit: KitStatus): boolean {
   return kit.dir !== null && kit.injector && kit.overlay;
}

// The kit's own effect engine, shipped as dxgi.dll. `engine` is the field the
// kit reader fills when an effect runtime image is beside the overlay.
function engineMissing(kit: KitStatus): boolean {
   return !kit.nvidia && !kit.engine;
}

// What the big card on Home says and offers, from what the launcher can see right now.
export function heroFor(kit: KitStatus, session: SessionStatus, autoBoot = false, offsetsOutdated = false): Hero {
   if (kit.dir === null || !kit.injector) {
      return {
         tone: "idle",
         kicker: "Setup needed",
         text: "Choose the folder you extracted the PrismShade kit into.",
         action: { kind: "chooseKit", label: "Choose kit folder" },
         canStop: false,
         energy: 0.18,
      };
   }

   if (!kit.overlay) {
      return {
         tone: "bad",
         kicker: "Kit incomplete",
         text: "The overlay is missing from the kit folder. Extract the whole kit into one folder.",
         action: { kind: "chooseKit", label: "Choose another folder" },
         canStop: false,
         energy: 0.1,
      };
   }

   if (engineMissing(kit)) {
      return {
         tone: "warn",
         kicker: "Engine missing",
         text: "The PrismShade engine is not beside the overlay. Re-extract the whole kit into one folder.",
         action: { kind: "chooseKit", label: "Choose kit folder" },
         canStop: false,
         energy: 0.24,
      };
   }

   const { running, reading } = session;

   if (offsetsOutdated) {
      return {
         tone: "warn",
         kicker: "Offsets out of date",
         text: "Roblox updated, so the saved offsets no longer match. Press Update offsets, then start again — Roblox can stay open.",
         action: { kind: "none", label: "Offsets out of date" },
         canStop: running.injector,
         energy: 0.2,
      };
   }

   if (!running.injector) {
      return {
         tone: "idle",
         kicker: "Ready",
         text: autoBoot
            ? "Start PrismShade. It boots Roblox through your bootstrapper, then follows it in."
            : "Start PrismShade, then open Roblox. The overlay follows the Roblox window.",
         action: { kind: "start", label: "Start PrismShade" },
         canStop: false,
         energy: 0.32,
      };
   }

   switch (reading.stage) {
      case "failed":
         return {
            tone: "bad",
            kicker: "Something failed",
            text: reading.message ?? "PrismShade could not connect. Diagnostics has the details.",
            action: { kind: "none", label: "Failed" },
            canStop: true,
            energy: 0.12,
         };
      case "readyForOverlay":
         return {
            tone: "live",
            kicker: "Roblox is ready",
            text: "Your overlay is starting automatically. If it stays here, use Reopen overlay.",
            action: { kind: "openOverlay", label: "Reopen overlay" },
            canStop: true,
            energy: 0.62,
         };
      case "rendering":
         return {
            tone: "live",
            kicker: "Connected to Roblox",
            text: "Press Home in Roblox to choose effects and adjust your look.",
            action: { kind: "none", label: "Rendering" },
            canStop: true,
            energy: 1,
         };
      case "preparing":
      case "connecting":
      case "waitingForColor":
         return {
            tone: "live",
            kicker: "Connecting",
            text: "Waiting for the first frames from Roblox.",
            action: { kind: "none", label: "Connecting" },
            canStop: true,
            energy: 0.7,
         };
      case "hidden":
      case "needsFocus":
         return {
            tone: "live",
            kicker: "Overlay hidden",
            text: reading.message ?? "The overlay is hidden while Roblox is in the background. Click Roblox to bring it back.",
            action: { kind: "none", label: "Hidden" },
            canStop: true,
            energy: 0.45,
         };
      default:
         return {
            tone: "live",
            kicker: "Waiting for Roblox",
            text: "PrismShade is running. Open Roblox and enter a 3D scene.",
            action: { kind: "none", label: "Waiting for Roblox" },
            canStop: true,
            energy: 0.38,
         };
   }
}

// The pill in the title bar, which is where the reference puts the same words.
export interface Chip {
   text: string;
   tone: "idle" | "busy" | "live" | "bad";
}

const CHIP_TEXT: Partial<Record<Stage, Chip>> = {
   waitingForRoblox: { text: "Waiting for Roblox", tone: "busy" },
   preparing: { text: "Preparing", tone: "busy" },
   readyForOverlay: { text: "Opening the overlay", tone: "busy" },
   connecting: { text: "Connecting", tone: "busy" },
   waitingForColor: { text: "Waiting for frames", tone: "busy" },
   rendering: { text: "Connected", tone: "live" },
   hidden: { text: "Overlay hidden", tone: "idle" },
   needsFocus: { text: "Click Roblox", tone: "idle" },
   stopping: { text: "Stopping", tone: "busy" },
   failed: { text: "Something failed", tone: "bad" },
};

export function sessionChip(running: boolean, stage: Stage): Chip {
   if (!running) {
      return { text: "Ready", tone: "idle" };
   }

   return CHIP_TEXT[stage] ?? { text: "Running", tone: "live" };
}

const ADDON_TEXT: Record<KitStatus["addon"], string> = {
   unknown: "Not checked yet - the overlay hasn't run this session yet.",
   loaded: "Loaded by the PrismShade engine. The menu is active.",
   limitedBuild: "The menu is the limited build. Re-extract the full kit.",
   notLoaded: "The engine has not confirmed that the PrismShade menu initialized. Check Diagnostics for the overlay error; a missing add-on entry alone does not identify the cause.",
};

// The checklist on Home, each line with what to do when it is not done.
export function stepsFor(kit: KitStatus, roblox: RobloxStatus | null, session: SessionStatus, offsetsOutdated = false): Step[] {
   const steps: Step[] = [];
   const ready = kitReady(kit);

   steps.push({
      id: "kit",
      title: "PrismShade kit",
      detail: ready
         ? `${kit.dir}${kit.nvidia ? " (NVIDIA kit)" : ""}`
         : kit.dir === null
           ? "No folder chosen yet."
           : "This folder is missing the injector or the overlay.",
      state: ready ? "ok" : "todo",
      action: ready ? null : { kind: "chooseKit", label: "Choose folder" },
   });

   steps.push({
      id: "engine",
      title: "PrismShade engine",
      detail: kit.engine
         ? "Bundled with this kit."
         : "The engine is missing from the kit folder. Re-extract the whole zip into one folder.",
      state: kit.engine ? "ok" : kit.nvidia ? "wait" : "todo",
      action: null,
   });

   const addonState: StepState =
      kit.addon === "loaded" ? "ok" : kit.addon === "limitedBuild" ? "warn" : kit.addonFile ? "wait" : "todo";

   steps.push({
      id: "addon",
      title: "PrismShade menu",
      detail: kit.addonFile ? ADDON_TEXT[kit.addon] : "PrismShade.addon is not in the kit folder.",
      state: addonState,
      action: null,
   });

   steps.push({
      id: "roblox",
      title: "Roblox",
      detail:
         roblox === null
            ? "Looking for Roblox."
            : roblox.running.length > 0
              ? "Roblox is running."
              : roblox.install.client !== null
                ? "Roblox is installed."
                : "No Roblox install found for this account.",
      state: roblox === null ? "wait" : roblox.running.length > 0 || roblox.install.client !== null ? "ok" : "warn",
      action: null,
   });

   const running = session.running;

   steps.push({
      id: "session",
      title: "PrismShade is running",
      detail: offsetsOutdated
         ? "Offsets are out of date. Update them before starting a session."
         : running.injector
           ? running.overlay
              ? "PrismShade is connected to the game."
              : "PrismShade is waiting for the game, then opens the overlay automatically."
           : "Not started.",
      state: offsetsOutdated ? "warn" : running.injector ? "ok" : "wait",
      action: null,
   });

   return steps;
}
