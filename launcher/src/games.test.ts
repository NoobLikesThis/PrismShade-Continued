import { describe, expect, it } from "vitest";

import { filterGames, formatPlayers, gameInitial, parsePlaceInput, recentGameCards, timeAgo, uniqueGames, withoutGames, type Game, type GamesFeed } from "./games";

const game = (placeId: number, name: string, overrides: Partial<Game> = {}): Game => ({
   placeId,
   universeId: placeId + 1,
   name,
   creator: "Studio",
   playing: 1200,
   rating: 92,
   thumbnail: null,
   sort: "top-playing-now",
   ...overrides,
});

const feed: GamesFeed = {
   source: "live",
   featured: game(3, "Featured World"),
   rows: [
      { id: "top-playing-now", title: "Popular now", games: [game(1, "Brookhaven RP", { playing: 554814 }), game(2, "Murder Mystery 2", { creator: "Nikilis" })] },
      { id: "top-trending", title: "Trending this week", games: [game(3, "Featured World"), game(4, "Grow a Garden")] },
   ],
};

describe("game feed helpers", () => {
   it("formats live player counts compactly", () => {
      expect(formatPlayers(812)).toBe("812");
      expect(formatPlayers(9800)).toBe("9.8K");
      expect(formatPlayers(244436)).toBe("244K");
      expect(formatPlayers(1063169)).toBe("1.1M");
      expect(formatPlayers(null)).toBe("");
      expect(formatPlayers(0)).toBe("");
   });

   it("parses place IDs and Roblox links, rejecting junk", () => {
      expect(parsePlaceInput("142823291")).toBe(142823291);
      expect(parsePlaceInput("https://www.roblox.com/games/4924922222/Brookhaven-RP")).toBe(4924922222);
      expect(parsePlaceInput("roblox://experiences/start?placeId=142823291")).toBe(142823291);
      expect(parsePlaceInput("")).toBeNull();
      expect(parsePlaceInput("not a game")).toBeNull();
      expect(parsePlaceInput("0")).toBeNull();
      expect(parsePlaceInput("https://example.com/games/123")).toBeNull();
   });

   it("removes games already shown elsewhere from feed rows", () => {
      const rows = withoutGames(feed.rows, new Set([1, 3]));
      expect(rows).toHaveLength(2);
      expect(rows[0].games.map((entry) => entry.placeId)).toEqual([2]);
      expect(rows[1].games.map((entry) => entry.placeId)).toEqual([4]);
      expect(withoutGames(feed.rows, new Set([1, 2, 3, 4]))).toEqual([]);
   });

   it("deduplicates games across sorts and filters by name or creator", () => {
      expect(uniqueGames(feed.rows).map((entry) => entry.placeId)).toEqual([1, 2, 3, 4]);
      expect(filterGames(feed, "murder").map((entry) => entry.placeId)).toEqual([2]);
      expect(filterGames(feed, "nikilis").map((entry) => entry.placeId)).toEqual([2]);
      expect(filterGames(feed, "")).toHaveLength(4);
   });

   it("builds recent cards from the feed and keeps unknown recents launchable", () => {
      const cards = recentGameCards(feed, [
         { placeId: 2, name: "Murder Mystery 2" },
         { placeId: 99, name: "Old Favourite" },
      ]);
      expect(cards[0].creator).toBe("Nikilis");
      expect(cards[1]).toMatchObject({ placeId: 99, name: "Old Favourite", creator: "Recently played", thumbnail: null });
   });

   it("takes a display initial from the game name", () => {
      expect(gameInitial("[DAY 22] Adopt Me!")).toBe("D");
      expect(gameInitial("  ")).toBe("?");
   });

   it("formats last-played times relative to now", () => {
      const now = 1_800_000_000_000;
      const ago = (seconds: number) => timeAgo(now / 1000 - seconds, now);
      expect(ago(10)).toBe("just now");
      expect(ago(5 * 60)).toBe("5m ago");
      expect(ago(3 * 3600)).toBe("3h ago");
      expect(ago(2 * 86400)).toBe("2d ago");
      expect(ago(14 * 86400)).toBe("2w ago");
      expect(timeAgo(null, now)).toBe("");
      expect(timeAgo(0, now)).toBe("");
      expect(timeAgo(undefined, now)).toBe("");
   });
});
