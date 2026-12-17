import { effectPath, uniqueEffects, type FxEntry } from "./effects";

export interface CuratedPack {
   id: "essentials" | "cinematic" | "minimal";
   title: string;
   badge?: string;
   summary: string;
   compileHint: string;
   highlights: readonly string[];
   collections: readonly string[];
}

export const CURATED_PACKS: readonly CuratedPack[] = [
   {
      id: "essentials",
      title: "Essentials",
      badge: "Recommended",
      summary: "Reflections, ambient occlusion, bloom, lighting and sharpening — everything most presets need without bloat.",
      compileHint: "Fast compile (~2–4s)",
      highlights: ["SSR reflections", "MXAO", "Bloom", "Sharpen"],
      collections: [
         "martymcmodding/qUINT",
         "martymcmodding/iMMERSE",
         "BarbatosAWLS/Reshade-Shaders",
      ],
   },
   {
      id: "cinematic",
      title: "Cinematic & Color",
      summary: "Essentials plus vibrant color grading, filmic curves, depth of field and atmospheric haze for screenshots.",
      compileHint: "Quick compile (~5–8s)",
      highlights: ["Everything in Essentials", "Vibrance & Curves", "Cinematic DOF", "Clarity"],
      collections: [
         "martymcmodding/qUINT",
         "martymcmodding/iMMERSE",
         "BarbatosAWLS/Reshade-Shaders",
         "CeeJayDK/SweetFX",
         "FransBouma/OtisFX",
         "BlueSkyDefender/AstrayFX",
      ],
   },
   {
      id: "minimal",
      title: "Built-in only",
      summary: "Skip community downloads for now. Uses only PrismShade's built-in color grading, sharpen and vignette.",
      compileHint: "Instant (<1s)",
      highlights: ["Zero downloads", "Add more anytime"],
      collections: [],
   },
];

export function collectionId(entry: FxEntry): string {
   try {
      return new URL(entry.github_url).pathname.split("/").slice(1, 3).join("/").toLowerCase();
   } catch {
      return "";
   }
}

export function packEffects(catalog: FxEntry[], pack: CuratedPack): FxEntry[] {
   if (pack.collections.length === 0) return [];
   const wanted = new Set(pack.collections.map((id) => id.toLowerCase()));
   return uniqueEffects(catalog.filter((entry) => wanted.has(collectionId(entry))));
}

export function packInstallStats(catalog: FxEntry[], installed: Set<string>, pack: CuratedPack): {
   total: number;
   installedCount: number;
   missing: FxEntry[];
} {
   const entries = packEffects(catalog, pack);
   const missing = entries.filter((entry) => !installed.has(effectPath(entry)));
   return {
      total: entries.length,
      installedCount: entries.length - missing.length,
      missing,
   };
}
