import { describe, expect, it } from "vitest";

import catalogData from "../public/fx-catalog.json";
import { effectPath, type FxEntry } from "./effects";
import { CURATED_PACKS, packEffects, packInstallStats } from "./packs";

const catalog = (catalogData as { effects: FxEntry[] }).effects;

describe("curated shader packs", () => {
   it("matches Essentials collections including SSR and MXAO", () => {
      const essentials = CURATED_PACKS.find((p) => p.id === "essentials")!;
      const effects = packEffects(catalog, essentials);
      const names = effects.map((e) => e.name.toLowerCase());
      expect(effects.length).toBeGreaterThanOrEqual(25);
      expect(effects.length).toBeLessThan(80);
      expect(names.some((n) => n.includes("quint_ssr"))).toBe(true);
      expect(names.some((n) => n.includes("baba_ssr"))).toBe(true);
      expect(names.some((n) => n.includes("mxao"))).toBe(true);
   });

   it("tracks already-installed effects in packInstallStats", () => {
      const essentials = CURATED_PACKS.find((p) => p.id === "essentials")!;
      const effects = packEffects(catalog, essentials);
      const installed = new Set(effects.slice(0, 5).map(effectPath));
      const stats = packInstallStats(catalog, installed, essentials);
      expect(stats.total).toBe(effects.length);
      expect(stats.installedCount).toBe(5);
      expect(stats.missing.length).toBe(effects.length - 5);
   });

   it("returns zero entries for the minimal built-in pack", () => {
      const minimal = CURATED_PACKS.find((p) => p.id === "minimal")!;
      expect(packEffects(catalog, minimal)).toEqual([]);
   });
});
