import { describe, expect, it } from "vitest";

import type { KitStatus, SessionStatus, Stage } from "./api";
import { heroFor, hubChip, stepsFor } from "./status";

const FULL_KIT: KitStatus = {
   dir: "C:\\PrismShade",
   overlayName: "overlay.exe",
   nvidia: false,
   injector: true,
   overlay: true,
   addonFile: true,
   engine: true,
   addon: "loaded",
   logsDir: "C:\\PrismShade\\logs",
};

function session(injector: boolean, stage: Stage, overlay = false, message: string | null = null): SessionStatus {
   return { running: { injector, overlay, roblox: [] }, reading: { stage, message } };
}

describe("heroFor", () => {
   it("shows opening the overlay as loading, not ready", () => {
      const hero = heroFor(FULL_KIT, session(true, "readyForOverlay"));
      expect(hero.tone).toBe("busy");
      expect(hero.kicker).toBe("Opening the overlay");
      expect(hero.pending).toBe(true);
      expect(hero.action).toEqual({ kind: "openOverlay", label: "Opening overlay…" });
      expect(hubChip(FULL_KIT, session(true, "readyForOverlay"))).toEqual({ text: "Opening the overlay", tone: "busy" });
   });

   it("shows the green ready state only once the overlay is rendering", () => {
      const hero = heroFor(FULL_KIT, session(true, "rendering"));
      expect(hero.tone).toBe("live");
      expect(hero.kicker).toBe("Roblox is ready");
      expect(hero.text).toContain("Press Home");
      expect(hubChip(FULL_KIT, session(true, "rendering")).tone).toBe("live");
   });

   it("keeps the titlebar pill and hero in step for offsets and setup", () => {
      expect(hubChip(FULL_KIT, session(false, "idle"), true)).toEqual({ text: "Offsets out of date", tone: "warn" });
      expect(hubChip({ ...FULL_KIT, dir: null, injector: false }, session(false, "idle"))).toEqual({ text: "Setup needed", tone: "idle" });
      expect(hubChip(FULL_KIT, session(false, "idle"))).toEqual({ text: "Ready", tone: "idle" });
   });
   it("asks for the kit folder first", () => {
      const hero = heroFor({ ...FULL_KIT, dir: null, injector: false }, session(false, "idle"));

      expect(hero.action.kind).toBe("chooseKit");
      expect(hero.canStop).toBe(false);
   });

   it("calls out a kit with no overlay as broken", () => {
      const hero = heroFor({ ...FULL_KIT, overlay: false }, session(false, "idle"));

      expect(hero.tone).toBe("bad");
   });

   it("asks for the kit folder when the engine is missing, but not for the NVIDIA kit", () => {
      expect(heroFor({ ...FULL_KIT, engine: false }, session(false, "idle")).action.kind).toBe("chooseKit");
      expect(heroFor({ ...FULL_KIT, engine: false, nvidia: true }, session(false, "idle")).action.kind).toBe("start");
   });

   it("offers Start when the watcher is not running", () => {
      expect(heroFor(FULL_KIT, session(false, "idle")).action.kind).toBe("start");
   });

   it("ignores an old log when the watcher is gone", () => {
      expect(heroFor(FULL_KIT, session(false, "rendering")).action.kind).toBe("start");
   });

   it("offers the overlay when capture is prepared and runs full energy while rendering", () => {
      expect(heroFor(FULL_KIT, session(true, "readyForOverlay")).action.kind).toBe("openOverlay");
      expect(heroFor(FULL_KIT, session(true, "rendering", true)).energy).toBe(1);
   });

   it("uses a warning state while connecting", () => {
      const hero = heroFor(FULL_KIT, session(true, "connecting"));
      expect(hero.tone).toBe("busy");
      expect(hero.pending).toBe(true);
      expect(hero.kicker).toBe("Connecting to Roblox");
   });

   it("shows the controller's own words for a failure", () => {
      const hero = heroFor(FULL_KIT, session(true, "failed", false, "Failed: window capture reservation"));

      expect(hero.tone).toBe("bad");
      expect(hero.text).toContain("window capture reservation");
      expect(hero.canStop).toBe(true);
   });

   it("reports outdated offsets as a warning instead of offering Start", () => {
      const hero = heroFor(FULL_KIT, session(false, "idle"), false, true);

      expect(hero.tone).toBe("warn");
      expect(hero.kicker).toBe("Offsets out of date");
      expect(hero.action.kind).toBe("none");
      expect(hero.text).toContain("Update offsets");
   });
});

describe("stepsFor", () => {
   it("marks a complete setup done", () => {
      const steps = stepsFor(FULL_KIT, { install: { client: "C:\\x.exe", launchers: [] }, running: [] }, session(true, "waitingForRoblox"));

      expect(steps.map((step) => step.state)).toEqual(["ok", "ok", "ok", "ok", "ok"]);
   });

   it("warns when the menu is the limited build", () => {
      const steps = stepsFor({ ...FULL_KIT, addon: "limitedBuild" }, null, session(false, "idle"));
      const addon = steps.find((step) => step.id === "addon");

      expect(addon?.state).toBe("warn");
      expect(addon?.action).toBeNull();
   });

   it("waits on the engine for the NVIDIA kit instead of calling it missing", () => {
      const steps = stepsFor({ ...FULL_KIT, nvidia: true, engine: false }, null, session(false, "idle"));

      expect(steps.find((step) => step.id === "engine")?.state).toBe("wait");
   });

   it("marks the session step as a warning while offsets are outdated", () => {
      const steps = stepsFor(FULL_KIT, { install: { client: "C:\\x.exe", launchers: [] }, running: [] }, session(false, "idle"), true);

      const step = steps.find((entry) => entry.id === "session");
      expect(step?.state).toBe("warn");
      expect(step?.detail).toContain("Offsets");
   });
});
