import { RiCloseLine, RiGamepadLine, RiPlayFill, RiRefreshLine, RiSearchLine } from "@remixicon/react";
import { useState, type FormEvent } from "react";

import type { RobloxAccount } from "../api";
import { GameCard, GameCardSkeleton } from "../components/GameCard";
import { filterGames, parsePlaceInput, uniqueGames, useGameLauncher, useGamesFeed, withoutGames, type Game } from "../games";

interface GamesProps {
   account: RobloxAccount | null;
   accountBusy: boolean;
   accountError: string | null;
   played: Game[];
   onSignIn: () => Promise<void>;
   onPlayed: () => void;
   onRefreshPlayed: () => void;
}

const SOURCE_LABEL: Record<string, string> = {
   live: "Live from Roblox",
   cache: "Cached picks",
   offline: "Offline picks",
};

const SOURCE_HINT: Record<string, string> = {
   live: "Fetched live from Roblox’s discovery feed",
   cache: "Loaded from PrismShade’s 30-minute local cache",
   offline: "Roblox discovery is unreachable; showing offline picks",
};

const BANNER_DISMISSED = "prismshade.dismissAccountBanner";

export function Games({ account, accountBusy, accountError, played, onSignIn, onPlayed, onRefreshPlayed }: GamesProps) {
   const { feed, loading, error, refresh } = useGamesFeed();
   const launcher = useGameLauncher(onPlayed);
   const [query, setQuery] = useState("");
   const [inputProblem, setInputProblem] = useState<string | null>(null);
   const [opening, setOpening] = useState(false);
   const [hideAccountBanner, setHideAccountBanner] = useState(() => {
      try {
         return window.localStorage.getItem(BANNER_DISMISSED) === "1";
      } catch {
         return false;
      }
   });

   const detectedPlaceId = parsePlaceInput(query);
   const searching = query.trim() !== "" && detectedPlaceId === null;
   const searchSource = {
      rows: [...(played.length > 0 ? [{ id: "recent", title: "Continue playing", games: played }] : []), ...(feed?.rows ?? [])],
      featured: feed?.featured ?? null,
      source: feed?.source ?? "live",
   };
   const matches = searching ? filterGames(searchSource, query) : [];
   const playedIds = new Set(played.map((game) => game.placeId));
   const feedRows = withoutGames(feed?.rows ?? [], playedIds);
   const knownDetected =
      detectedPlaceId === null
         ? undefined
         : [...played, ...(feed !== null ? uniqueGames(feed.rows) : [])].find((game) => game.placeId === detectedPlaceId);
   const source = feed?.source ?? "live";
   const problem = launcher.problem ?? inputProblem ?? error;
   const showAccountBanner = account === null && !hideAccountBanner;

   function dismissAccountBanner() {
      setHideAccountBanner(true);
      try {
         window.localStorage.setItem(BANNER_DISMISSED, "1");
      } catch {
         // Storage can be refused by the WebView profile; dismissal still holds for this run.
      }
   }

   function refreshAll() {
      refresh();
      onRefreshPlayed();
   }

   async function openPlaceId(placeId: number) {
      const known = [...played, ...(feed !== null ? uniqueGames(feed.rows) : [])].find((game) => game.placeId === placeId);
      const name = known?.name ?? `Roblox place ${placeId}`;
      setInputProblem(null);
      setOpening(true);
      try {
         const ok = await launcher.launchPlace(placeId, name);
         if (ok) setQuery("");
      } finally {
         setOpening(false);
      }
   }

   async function submitCommand(event: FormEvent) {
      event.preventDefault();
      if (detectedPlaceId !== null) {
         await openPlaceId(detectedPlaceId);
         return;
      }
      if (query.trim() !== "" && matches.length === 0) {
         setInputProblem("No games match that search. Try a name, or paste a Roblox game link or place ID.");
      }
   }

   return (
      <div className="page-frame games-page">
         <header className="page-header games-head">
            <div className="page-header__text">
               <h1 className="page-title">Games</h1>
               <p className="page-subtitle">Your recent Roblox activity and live picks.</p>
            </div>
            <div className="page-header__actions">
               <span
                  className={`feed-status feed-status--${source}`}
                  title={SOURCE_HINT[source] ?? "Roblox discovery feed"}
               >
                  <span className="feed-status__dot" aria-hidden="true" />
                  {SOURCE_LABEL[source] ?? "Roblox feed"}
               </span>
               <button type="button" className="button" disabled={loading} onClick={refreshAll}>
                  {loading ? <span className="spinner" aria-hidden="true" /> : <RiRefreshLine size={14} aria-hidden="true" />}
                  {loading ? "Refreshing…" : "Refresh"}
               </button>
            </div>
         </header>

         {showAccountBanner ? (
            <div className="link-banner" role="region" aria-label="Link Roblox account">
               <span className="link-banner__text">
                  <strong>Link your Roblox account</strong>
                  <span>to show your Roblox name and avatar in PrismShade.</span>
               </span>
               <div className="link-banner__actions">
                  <button type="button" className="button button--small" disabled={accountBusy} onClick={() => void onSignIn()}>
                     {accountBusy ? <span className="spinner" aria-hidden="true" /> : null}
                     {accountBusy ? "Waiting for sign-in…" : "Sign in with Roblox"}
                  </button>
                  <button type="button" className="icon-button icon-button--small" aria-label="Dismiss account banner" onClick={dismissAccountBanner}>
                     <RiCloseLine size={15} aria-hidden="true" />
                  </button>
               </div>
            </div>
         ) : null}
         {accountError !== null ? (
            <p className="banner banner--bad" role="alert">
               {accountError}
            </p>
         ) : null}

         <form className="games-command" role="search" onSubmit={(event) => void submitCommand(event)}>
            <label className="search games-command__search">
               <RiSearchLine size={16} aria-hidden="true" />
               <input
                  type="search"
                  placeholder="Search games, or paste a Roblox ID / link"
                  aria-label="Search games or open by Roblox ID or link"
                  value={query}
                  onChange={(event) => {
                     setQuery(event.target.value);
                     setInputProblem(null);
                  }}
               />
               {query !== "" ? (
                  <button
                     type="button"
                     className="games-command__clear"
                     aria-label="Clear search"
                     onClick={() => {
                        setQuery("");
                        setInputProblem(null);
                     }}
                  >
                     <RiCloseLine size={14} aria-hidden="true" />
                  </button>
               ) : null}
            </label>
            {detectedPlaceId !== null ? (
               <button type="submit" className="button games-command__open" disabled={opening || launcher.busyPlaceId !== null} aria-busy={opening || undefined}>
                  {opening ? <span className="spinner" aria-hidden="true" /> : <RiPlayFill size={13} aria-hidden="true" />}
                  {opening ? "Opening…" : "Open"}
               </button>
            ) : null}
         </form>

         {problem !== null ? (
            <p className="banner banner--bad" role="alert">
               {problem}
            </p>
         ) : null}

         {source === "offline" && feed !== null ? (
            <p className="banner banner--warn">
               The live Roblox feed is not reachable right now, so these are PrismShade’s offline picks. They still launch
               normally.
            </p>
         ) : null}

         {detectedPlaceId !== null ? (
            <section className="games-section" aria-label="Open detected game">
               <div className="section-head">
                  <div className="section-head__text">
                     <h2 className="section-title">Open a game</h2>
                     <span className="section-meta">Roblox place {detectedPlaceId}</span>
                  </div>
               </div>
               <div className="detected-game">
                  <span className="detected-game__icon" aria-hidden="true">
                     <RiGamepadLine size={20} />
                  </span>
                  <div className="detected-game__text">
                     <strong>{knownDetected?.name ?? `Roblox place ${detectedPlaceId}`}</strong>
                     <span>
                        {knownDetected !== undefined ? `by ${knownDetected.creator}` : "Launches straight into Roblox"}
                        {knownDetected?.thumbnail ? <img src={knownDetected.thumbnail} alt="" draggable={false} /> : null}
                     </span>
                  </div>
                  <button
                     type="button"
                     className="button"
                     disabled={opening || launcher.busyPlaceId !== null}
                     onClick={() => void openPlaceId(detectedPlaceId)}
                  >
                     {opening ? <span className="spinner" aria-hidden="true" /> : <RiPlayFill size={13} aria-hidden="true" />}
                     {opening ? "Opening…" : "Open"}
                  </button>
               </div>
            </section>
         ) : searching ? (
            <section className="games-section" aria-label="Search results">
               <div className="section-head">
                  <div className="section-head__text">
                     <h2 className="section-title">Search results</h2>
                     <span className="section-meta">
                        {matches.length} {matches.length === 1 ? "game" : "games"} for “{query.trim()}”
                     </span>
                  </div>
               </div>
               {matches.length === 0 ? (
                  <div className="games-empty">
                     <strong>No games match that search.</strong>
                     <span>Try a different name or creator, or clear the search to browse your games and picks.</span>
                  </div>
               ) : (
                  <div className="games-grid">
                     {matches.map((game) => (
                        <GameCard
                           key={game.placeId}
                           game={game}
                           onPlay={(entry) => void launcher.launch(entry)}
                           busy={launcher.busyPlaceId === game.placeId}
                           blocked={launcher.busyPlaceId !== null && launcher.busyPlaceId !== game.placeId}
                           showCreator
                        />
                     ))}
                  </div>
               )}
            </section>
         ) : (
            <>
               {played.length > 0 ? (
                  <section className="games-section" aria-label="Continue playing">
                     <div className="section-head">
                        <div className="section-head__text">
                           <h2 className="section-title">Continue playing</h2>
                           <span className="section-meta">
                              {played.length} {played.length === 1 ? "game" : "games"} from your Roblox activity
                           </span>
                        </div>
                     </div>
                     <div className="games-grid">
                        {played.map((game) => (
                           <GameCard
                              key={`recent:${game.placeId}`}
                              game={game}
                              onPlay={(entry) => void launcher.launch(entry)}
                              busy={launcher.busyPlaceId === game.placeId}
                              blocked={launcher.busyPlaceId !== null && launcher.busyPlaceId !== game.placeId}
                              showCreator
                           />
                        ))}
                     </div>
                  </section>
               ) : feed === null && loading ? (
                  <section className="games-section" aria-label="Loading your games">
                     <div className="section-head">
                        <div className="section-head__text">
                           <h2 className="section-title">Continue playing</h2>
                        </div>
                     </div>
                     <div className="games-grid" aria-hidden="true">
                        {Array.from({ length: 4 }, (_, index) => (
                           <GameCardSkeleton key={index} />
                        ))}
                     </div>
                  </section>
               ) : account !== null ? (
                  <section className="games-section" aria-label="Continue playing">
                     <div className="section-head">
                        <div className="section-head__text">
                           <h2 className="section-title">Continue playing</h2>
                        </div>
                     </div>
                     <div className="games-empty">
                        <strong>No recent games found yet.</strong>
                        <span>Join a game in Roblox and it will show up here automatically.</span>
                     </div>
                  </section>
               ) : null}

               {feed === null && loading ? (
                  ["Popular now", "Trending this week"].map((title) => (
                     <section className="games-section" key={title} aria-label={`Loading ${title}`}>
                        <div className="section-head">
                           <div className="section-head__text">
                              <h2 className="section-title">{title}</h2>
                           </div>
                        </div>
                        <div className="games-grid" aria-hidden="true">
                           {Array.from({ length: 8 }, (_, index) => (
                              <GameCardSkeleton key={index} />
                           ))}
                        </div>
                     </section>
                  ))
               ) : feed === null ? (
                  <section className="games-section">
                     <div className="games-empty">
                        <strong>The game feed could not be loaded.</strong>
                        <span>Check your connection and press Refresh.</span>
                     </div>
                  </section>
               ) : (
                  feedRows.map((row) => (
                     <section className="games-section" key={row.id} aria-label={row.title}>
                        <div className="section-head">
                           <div className="section-head__text">
                              <h2 className="section-title">{row.title}</h2>
                              <span className="section-meta">
                                 {row.games.length} {row.games.length === 1 ? "game" : "games"}
                              </span>
                           </div>
                        </div>
                        <div className="games-grid">
                           {row.games.map((game) => (
                              <GameCard
                                 key={`${row.id}:${game.placeId}`}
                                 game={game}
                                 onPlay={(entry) => void launcher.launch(entry)}
                                 busy={launcher.busyPlaceId === game.placeId}
                                 blocked={launcher.busyPlaceId !== null && launcher.busyPlaceId !== game.placeId}
                                 showCreator
                              />
                           ))}
                        </div>
                     </section>
                  ))
               )}
            </>
         )}

         <p className="games-note">
            “Continue playing” comes from confirmed joins in Roblox’s own player logs on this Windows account, merged with a
            local history so older sessions stay listed. Live picks come from Roblox’s public discovery endpoints and are
            cached for half an hour.
         </p>
      </div>
   );
}
