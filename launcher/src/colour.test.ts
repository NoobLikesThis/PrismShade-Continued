import { describe, expect, it } from "vitest";

import { colourFromName, dominantColour } from "./colour";

function pixel(r: number, g: number, b: number, a = 255): number[] {
   return [r, g, b, a];
}

describe("dominantColour", () => {
   it("prefers the colourful part over a white backing", () => {
      const pixels = [...Array(50).fill(pixel(255, 255, 255)).flat(), ...Array(10).fill(pixel(200, 40, 40)).flat()];
      const colour = dominantColour(pixels);

      expect(colour.r).toBeGreaterThan(colour.g + 100);
   });

   it("ignores transparent pixels", () => {
      const pixels = [...pixel(0, 255, 0, 0), ...pixel(30, 60, 220)];
      const colour = dominantColour(pixels);

      expect(colour.b).toBeGreaterThan(colour.g);
   });

   it("falls back to a calm blue when nothing has colour", () => {
      expect(dominantColour([...pixel(0, 0, 0, 0)])).toEqual({ r: 74, g: 96, b: 140 });
   });
});

describe("colourFromName", () => {
   it("is stable for a name and differs between names", () => {
      expect(colourFromName("Sims")).toEqual(colourFromName("Sims"));
      expect(colourFromName("Sims")).not.toEqual(colourFromName("Portal"));
   });
});

describe("fromHex", () => {
   it("reads six and three digit colours", async () => {
      const { fromHex } = await import("./colour");

      expect(fromHex("#1b4fb8")).toEqual({ r: 27, g: 79, b: 184 });
      expect(fromHex("fff")).toEqual({ r: 255, g: 255, b: 255 });
      expect(fromHex("nope")).toEqual({ r: 74, g: 96, b: 140 });
   });
});
