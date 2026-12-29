import { describe, expect, it } from "vitest";
import catalog from "../../public/fx-catalog.json";

import { effectKey, groupEffects, selectEffects, selectionState, uniqueEffects } from "../effects";

const first = { name: "Sharpen.fx", github_url: "https://github.com/first/shaders/blob/main/Shaders/Sharpen.fx" };
const other = { ...first, github_url: "https://github.com/second/shaders/blob/master/Sharpen.fx" };

describe("effect catalog selection", () => {
   it("removes exact duplicates and retains effects with the same filename from different sources", () => {
      expect(uniqueEffects([first, first, other])).toEqual([first, other]);
      expect(new Set([first, other].map(effectKey)).size).toBe(2);
   });

   it("groups every supplied effect by its GitHub project without dropping entries", () => {
      const groups = groupEffects(catalog.effects);
      expect(groups).toHaveLength(62);
      expect(groups.flatMap((group) => group.effects)).toHaveLength(2049);
      expect(groups.find((group) => group.id === "TheGordinho/MLUT")?.effects).toHaveLength(858);
   });

   it("selects all sources with identical filenames and clears only the requested group", () => {
      const all = selectEffects(new Set(), [first, other], true);
      expect(all.size).toBe(2);
      expect(selectionState(all, [first, other])).toBe("all");
      const remaining = selectEffects(all, [first], false);
      expect(remaining).toEqual(new Set([effectKey(other)]));
      expect(selectionState(remaining, [first, other])).toBe("some");
      expect(selectionState(remaining, [first])).toBe("none");
      expect(all.size).toBe(2);
   });

   it("selects the complete catalog, including effects beyond the old 80-row limit", () => {
      const all = selectEffects(new Set(), catalog.effects, true);
      expect(all.size).toBe(2049);
      expect(selectionState(all, [])).toBe("none");
      expect(selectEffects(all, catalog.effects, false).size).toBe(0);
   });
});
