import type { KitStatus, RobloxStatus, SessionStatus, Stage } from "./api";

export type Tone = "idle" | "busy" | "live" | "warn" | "bad";

export type Action =
   | { kind: "chooseKit"; label: string }
   | { kind: "start"; label: string }
   | { kind: "openOverlay"; label: string }
   | { kind: "none"; label: string };

export interface Hero {
   tone: Tone;
   kicker: string;
   title: string;
   text: string;
   action: Action;
   canStop: boolean;
   // 0 to 1: how bright and fast the prism in the hero runs.
   energy: number;
   // True while the launcher is waiting on Roblox or the overlay itself.
   pending?: boolean;
}

export interface Chip {
   text: string;
   tone: Tone;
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

const CHIP_TEXT: Partial<Record<Stage, string>> = {
   waitingForRoblox: "Waiting for Roblox",
   preparing: "Preparing",
   readyForOverlay: "Opening the overlay",
   connecting: "Connecting",
   waitingForColor: "Waiting for frames",
   rendering: "Connected",
   hidden: "Overlay hidden",
   needsFocus: "Click Roblox",
   stopping: "Stopping",
   failed: "Something failed",
};

// Single source of truth for the hero card and the titlebar pill. Both are
// derived from the same state, so they can never contradict each other.
function resolve(kit: KitStatus, session: SessionStatus, autoBoot: boolean, offsetsOutdated: boolean): { hero: Hero; chip: Chip } {
   if (kit.dir === null || !kit.injector) {
      return {
         hero: {
            tone: "idle",
            kicker: "Setup needed",
            title: "Let’s finish setting up.",
            text: "Choose the folder you extracted the PrismShade kit into.",
            action: { kind: "chooseKit", label: "Choose kit folder" },
            canStop: false,
            energy: 0.18,
         },
         chip: { text: "Setup needed", tone: "idle" },
      };
   }

   if (!kit.overlay) {
      return {
         hero: {
            tone: "bad",
            kicker: "Kit incomplete",
            title: "The kit is missing its overlay.",
            text: "The overlay is missing from the kit folder. Extract the whole kit into one folder.",
            action: { kind: "chooseKit", label: "Choose another folder" },
            canStop: false,
            energy: 0.1,
         },
         chip: { text: "Kit incomplete", tone: "bad" },
      };
   }

   if (engineMissing(kit)) {
      return {
         hero: {
            tone: "warn",
            kicker: "Engine missing",
            title: "The engine is missing.",
            text: "The PrismShade engine is not beside the overlay. Re-extract the whole kit into one folder.",
            action: { kind: "chooseKit", label: "Choose kit folder" },
            canStop: false,
            energy: 0.24,
         },
         chip: { text: "Engine missing", tone: "warn" },
      };
   }

   if (offsetsOutdated) {
      return {
         hero: {
            tone: "warn",
            kicker: "Offsets out of date",
            title: "A quick update first.",
            text: "Roblox updated, so the saved offsets no longer match. Update offsets before starting a session — Roblox can stay open.",
            action: { kind: "none", label: "Offsets out of date" },
            canStop: session.running.injector,
            energy: 0.2,
         },
         chip: { text: "Offsets out of date", tone: "warn" },
      };
   }

   const { running, reading } = session;

   if (!running.injector) {
      return {
         hero: {
            tone: "idle",
            kicker: "Ready to start",
            title: "Ready when you are.",
            text: autoBoot
               ? "Start PrismShade. It boots Roblox through your bootstrapper, then follows it in."
               : "Start PrismShade, then open Roblox. The overlay follows the Roblox window.",
            action: { kind: "start", label: "Start PrismShade" },
            canStop: false,
            energy: 0.32,
         },
         chip: { text: "Ready", tone: "idle" },
      };
   }

   switch (reading.stage) {
      case "failed":
         return {
            hero: {
               tone: "bad",
               kicker: "Something failed",
               title: "Let’s get you connected.",
               text: reading.message ?? "PrismShade could not connect. Diagnostics has the details.",
               action: { kind: "none", label: "Failed" },
               canStop: true,
               energy: 0.12,
            },
            chip: { text: "Something failed", tone: "bad" },
         };
      case "readyForOverlay":
         return {
            hero: {
               tone: "busy",
               kicker: "Opening the overlay",
               title: "Opening the overlay…",
               text: "PrismShade is connecting to Roblox and bringing up the shader overlay. This takes a moment.",
               action: { kind: "openOverlay", label: "Opening overlay…" },
               canStop: true,
               energy: 0.7,
               pending: true,
            },
            chip: { text: "Opening the overlay", tone: "busy" },
         };
      case "rendering":
         return {
            hero: {
               tone: "live",
               kicker: "Roblox is ready",
               title: "You’re all set.",
               text: "PrismShade is attached and rendering. Press Home in Roblox to choose effects and adjust your look.",
               action: { kind: "none", label: "Rendering" },
               canStop: true,
               energy: 1,
            },
            chip: { text: "Connected", tone: "live" },
         };
      case "preparing":
      case "connecting":
      case "waitingForColor":
         return {
            hero: {
               tone: "busy",
               kicker: "Connecting to Roblox",
               title: "Connecting to Roblox…",
               text: "Waiting for the first frames from Roblox.",
               action: { kind: "none", label: "Connecting" },
               canStop: true,
               energy: 0.7,
               pending: true,
            },
            chip: { text: CHIP_TEXT[reading.stage] ?? "Connecting", tone: "busy" },
         };
      case "stopping":
         return {
            hero: {
               tone: "busy",
               kicker: "Stopping",
               title: "Stopping PrismShade…",
               text: "Closing the overlay and controller.",
               action: { kind: "none", label: "Stopping" },
               canStop: false,
               energy: 0.2,
               pending: true,
            },
            chip: { text: "Stopping", tone: "busy" },
         };
      case "hidden":
      case "needsFocus":
         return {
            hero: {
               tone: "idle",
               kicker: "Overlay hidden",
               title: "Overlay hidden.",
               text: reading.message ?? "The overlay is hidden while Roblox is in the background. Click Roblox to bring it back.",
               action: { kind: "none", label: "Hidden" },
               canStop: true,
               energy: 0.45,
            },
            chip: { text: CHIP_TEXT[reading.stage] ?? "Overlay hidden", tone: "idle" },
         };
      default:
         return {
            hero: {
               tone: "busy",
               kicker: "Waiting for Roblox",
               title: "We’ll take it from here.",
               text: "PrismShade is running. Open Roblox and enter a 3D scene.",
               action: { kind: "none", label: "Waiting for Roblox" },
               canStop: true,
               energy: 0.38,
            },
            chip: { text: "Waiting for Roblox", tone: "busy" },
         };
   }
}

// What the big card on Home says and offers, from what the launcher can see right now.
export function heroFor(kit: KitStatus, session: SessionStatus, autoBoot = false, offsetsOutdated = false): Hero {
   return resolve(kit, session, autoBoot, offsetsOutdated).hero;
}

// The pill in the title bar: the same state machine, one line of text.
export function hubChip(kit: KitStatus, session: SessionStatus, offsetsOutdated = false): Chip {
   return resolve(kit, session, false, offsetsOutdated).chip;
}

const ADDON_TEXT: Record<KitStatus["addon"], string> = {
   unknown: "Not checked yet - the overlay hasn't run this session yet.",
   loaded: "Loaded by the PrismShade engine. The menu is active.",
   limitedBuild: "The menu is the limited build. Re-extract the full kit.",
   notLoaded: "The engine has not confirmed that the PrismShade menu initialized. Check Diagnostics for the overlay error; a missing add-on entry alone does not identify the cause.",
};

// The checklist shown in Diagnostics, each line with what to do when it is not done.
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
