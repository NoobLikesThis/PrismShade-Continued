import { useCallback, useEffect, useRef, useState } from "react";

import { gamesFeed, playGame } from "./api";

export interface Game {
   placeId: number;
   universeId: number;
   name: string;
   creator: string;
   playing: number | null;
   rating: number | null;
   thumbnail: string | null;
   banner?: string | null;
   sort: string;
   // Present on games read from the Roblox player logs on this PC.
   lastPlayed?: number | null;
}

export interface GameRowData {
   id: string;
   title: string;
   games: Game[];
}

export interface GamesFeed {
   rows: GameRowData[];
   featured: Game | null;
   source: "live" | "cache" | "offline" | string;
}

export interface RecentGame {
   placeId: number;
   name: string;
}

export function formatPlayers(count: number | null | undefined): string {
   if (count === null || count === undefined || count <= 0) return "";

   if (count >= 1_000_000) {
      const value = count / 1_000_000;
      return `${value >= 10 ? value.toFixed(0) : value.toFixed(1).replace(/\.0$/, "")}M`;
   }

   if (count >= 1_000) {
      const value = count / 1_000;
      return `${value >= 100 ? value.toFixed(0) : value.toFixed(1).replace(/\.0$/, "")}K`;
   }

   return String(count);
}

export function gameInitial(name: string): string {
   const match = /[\p{L}\p{N}]/u.exec(name);
   return match ? match[0].toUpperCase() : "?";
}

// Prefer lossless PNG HD 16:9 banner when available; upgrade 256x256 Roblox CDN icons to 512x512 PNG.
export function heroArtworkFor(game: Game | null): string | null {
   if (game === null) return null;
   if (game.banner) return game.banner.replace("/Image/Webp/", "/Image/Png/");
   if (!game.thumbnail) return null;
   return game.thumbnail.replace("/256/256/", "/512/512/").replace("/Image/Webp/", "/Image/Png/");
}

// Compact relative time for a unix-seconds timestamp (e.g. "3h ago").
export function timeAgo(unixSeconds: number | null | undefined, nowMs: number = Date.now()): string {
   if (unixSeconds === null || unixSeconds === undefined || !Number.isFinite(unixSeconds) || unixSeconds <= 0) return "";
   const seconds = Math.max(0, Math.floor(nowMs / 1000) - Math.floor(unixSeconds));

   if (seconds < 45) return "just now";
   if (seconds < 3600) return `${Math.max(1, Math.round(seconds / 60))}m ago`;
   if (seconds < 86400) return `${Math.round(seconds / 3600)}h ago`;
   if (seconds < 7 * 86400) return `${Math.round(seconds / 86400)}d ago`;
   if (seconds < 30 * 86400) return `${Math.round(seconds / (7 * 86400))}w ago`;
   return `${Math.round(seconds / (30 * 86400))}mo ago`;
}

export function uniqueGames(rows: readonly GameRowData[]): Game[] {
   const seen = new Set<number>();
   const out: Game[] = [];

   for (const row of rows) {
      for (const game of row.games) {
         if (seen.has(game.placeId)) continue;
         seen.add(game.placeId);
         out.push(game);
      }
   }

   return out;
}

// Removes games already shown in another row (for example Continue playing)
// and drops rows that end up empty.
export function withoutGames(rows: readonly GameRowData[], exclude: ReadonlySet<number>): GameRowData[] {
   return rows
      .map((row) => ({ ...row, games: row.games.filter((game) => !exclude.has(game.placeId)) }))
      .filter((row) => row.games.length > 0);
}

export function filterGames(feed: GamesFeed | null, query: string): Game[] {
   if (feed === null) return [];
   const needle = query.trim().toLowerCase();
   const all = uniqueGames(feed.rows);

   if (needle === "") return all;

   return all.filter((game) => game.name.toLowerCase().includes(needle) || game.creator.toLowerCase().includes(needle));
}

export function recentGameCards(feed: GamesFeed | null, recent: readonly RecentGame[]): Game[] {
   const byPlace = new Map<number, Game>();

   if (feed !== null) {
      for (const game of uniqueGames(feed.rows)) {
         byPlace.set(game.placeId, game);
      }
      if (feed.featured !== null && !byPlace.has(feed.featured.placeId)) {
         byPlace.set(feed.featured.placeId, feed.featured);
      }
   }

   return recent.map((entry) => {
      const known = byPlace.get(entry.placeId);
      if (known !== undefined) return known;

      return {
         placeId: entry.placeId,
         universeId: 0,
         name: entry.name,
         creator: "Recently played",
         playing: null,
         rating: null,
         thumbnail: null,
         sort: "recent",
      };
   });
}

// Accepts either a bare place ID or a roblox.com game link. Anything else is null.
export function parsePlaceInput(input: string): number | null {
   const text = input.trim();
   if (text === "") return null;

   if (/^\d+$/.test(text)) {
      const value = Number(text);
      return Number.isSafeInteger(value) && value > 0 ? value : null;
   }

   const gameLink = /roblox\.com\/games\/(\d+)/i.exec(text);
   const queryLink = /[?&]placeId=(\d+)/i.exec(text);
   const digits = gameLink?.[1] ?? queryLink?.[1];
   if (digits === undefined) return null;

   const value = Number(digits);
   return Number.isSafeInteger(value) && value > 0 ? value : null;
}

// Module cache: switching between Home and Games does not refetch the feed.
let cachedFeed: GamesFeed | null = null;
let cachedAt = 0;
let feedRequest = 0;
const FEED_TTL_MS = 5 * 60 * 1000;

export function useGamesFeed() {
   const [feed, setFeed] = useState<GamesFeed | null>(cachedFeed);
   const [loading, setLoading] = useState(cachedFeed === null);
   const [error, setError] = useState<string | null>(null);
   const active = useRef(true);

   const load = useCallback(async (force: boolean) => {
      if (!force && cachedFeed !== null && Date.now() - cachedAt < FEED_TTL_MS) {
         setFeed(cachedFeed);
         setLoading(false);
         return;
      }

      if (force || cachedFeed === null) setLoading(true);
      const request = ++feedRequest;

      try {
         const next = await gamesFeed(force);
         // A slower earlier request must not overwrite a newer feed or its cache.
         if (request !== feedRequest) return;
         cachedFeed = next;
         cachedAt = Date.now();
         if (active.current) {
            setFeed(next);
            setError(null);
         }
      } catch (failure) {
         if (request === feedRequest && active.current) setError(String(failure));
      } finally {
         if (request === feedRequest && active.current) setLoading(false);
      }
   }, []);

   useEffect(() => {
      active.current = true;
      void load(false);
      return () => {
         active.current = false;
      };
   }, [load]);

   const refresh = useCallback(() => {
      cachedAt = 0;
      void load(true);
   }, [load]);

   return { feed, loading, error, refresh };
}

// Shared launch state for cards: starts/reuses the session, joins the place, then
// lets the shell reload settings (for Recently played) and status.
export function useGameLauncher(onLaunched: () => void) {
   const [busyPlaceId, setBusyPlaceId] = useState<number | null>(null);
   const [problem, setProblem] = useState<string | null>(null);
   const active = useRef(true);
   const busy = useRef(false);

   useEffect(() => {
      active.current = true;
      return () => {
         active.current = false;
      };
   }, []);

   const launchPlace = useCallback(
      async (placeId: number, name: string) => {
         if (busy.current) return false;
         busy.current = true;
         setBusyPlaceId(placeId);
         setProblem(null);

         try {
            await playGame(placeId, name);
            onLaunched();
            return true;
         } catch (failure) {
            if (active.current) setProblem(String(failure));
            return false;
         } finally {
            busy.current = false;
            if (active.current) setBusyPlaceId(null);
         }
      },
      [onLaunched],
   );

   const launch = useCallback((game: Game) => launchPlace(game.placeId, game.name), [launchPlace]);

   return { busyPlaceId, problem, launch, launchPlace };
}
