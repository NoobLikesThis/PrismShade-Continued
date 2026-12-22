import { RiPlayFill, RiRefreshLine, RiSearchLine } from "@remixicon/react";
import { useState, type FormEvent } from "react";

import type { RobloxAccount } from "../api";
import { GameCard, GameCardSkeleton } from "../components/GameCard";
import { filterGames, parsePlaceInput, uniqueGames, useGameLauncher, useGamesFeed, type Game } from "../games";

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

export function Games({ account, accountBusy, accountError, played, onSignIn, onPlayed, onRefreshPlayed }: GamesProps) {
   const { feed, loading, error, refresh } = useGamesFeed();
   const launcher = useGameLauncher(onPlayed);
   const [query, setQuery] = useState("");
   const [placeInput, setPlaceInput] = useState("");
   const [inputProblem, setInputProblem] = useState<string | null>(null);
   const [opening, setOpening] = useState(false);

   const searching = query.trim() !== "";
   const searchSource = {
      rows: [...(played.length > 0 ? [{ id: "recent", title: "Continue playing", games: played }] : []), ...(feed?.rows ?? [])],
      featured: feed?.featured ?? null,
      source: feed?.source ?? "live",
   };
   const matches = searching ? filterGames(searchSource, query) : [];
   const source = feed?.source ?? "live";
   const problem = launcher.problem ?? inputProblem ?? error;

   function refreshAll() {
      refresh();
      onRefreshPlayed();
   }

   async function openPlace(event: FormEvent) {
      event.preventDefault();
      setInputProblem(null);

      const placeId = parsePlaceInput(placeInput);
      if (placeId === null) {
         setInputProblem("Enter a Roblox place ID or a roblox.com/games/... link.");
         return;
      }

      const known = [...played, ...(feed !== null ? uniqueGames(feed.rows) : [])].find((game) => game.placeId === placeId);
      const name = known?.name ?? `Roblox place ${placeId}`;
      setOpening(true);
      try {
         const ok = await launcher.launchPlace(placeId, name);
         if (ok) setPlaceInput("");
      } finally {
         setOpening(false);
      }
   }

   return (
      <div className="page-frame games-page">
         <header className="page-header">
            <div className="page-header__text">
               <h1 className="page-title">Games</h1>
               <p className="page-subtitle">
                  The games you actually play, read from your Roblox activity on this PC, plus live picks from Roblox’s
                  public explore feed.
               </p>
            </div>
            <div className="page-header__actions">
               <span className={`pill${source === "live" ? " pill--good" : source === "offline" ? " pill--warn" : ""}`}>
                  {SOURCE_LABEL[source] ?? "Roblox feed"}
               </span>
               <button type="button" className="button" disabled={loading} onClick={refreshAll}>
                  {loading ? <span className="spinner" aria-hidden="true" /> : <RiRefreshLine size={14} aria-hidden="true" />}
                  {loading ? "Refreshing…" : "Refresh"}
               </button>
            </div>
         </header>

         {account === null ? (
            <section className="account-banner" aria-label="Link Roblox account">
               <span className="account-banner__icon" aria-hidden="true">
                  R
               </span>
               <div className="account-banner__text">
                  <strong>Link your Roblox account</strong>
                  <span>
                     Sign in on Roblox’s own page to show your Roblox name and avatar in PrismShade. Only your public
                     profile is kept — your password and sign-in cookie are never saved.
                  </span>
               </div>
               <button type="button" className="button button--primary" disabled={accountBusy} onClick={() => void onSignIn()}>
                  {accountBusy ? <span className="spinner" aria-hidden="true" /> : null}
                  {accountBusy ? "Waiting for sign-in…" : "Sign in with Roblox"}
               </button>
            </section>
         ) : (
            <div className="account-strip">
               <span className="account-strip__avatar" aria-hidden="true">
                  {account.avatarUrl ? (
                     <img src={account.avatarUrl} alt="" draggable={false} />
                  ) : (
                     (account.displayName || account.username).trim().charAt(0).toUpperCase()
                  )}
               </span>
               <span>
                  Signed in as <strong>{account.displayName || account.username}</strong>{" "}
                  <span className="muted">@{account.username}</span>
               </span>
            </div>
         )}
         {accountError !== null ? (
            <p className="banner banner--bad" role="alert">
               {accountError}
            </p>
         ) : null}

         <div className="games-toolbar">
            <label className="search">
               <RiSearchLine size={16} aria-hidden="true" />
               <input
                  type="search"
                  placeholder="Search games or creators"
                  aria-label="Search games"
                  value={query}
                  onChange={(event) => setQuery(event.target.value)}
               />
            </label>

            <form className="games-open" onSubmit={(event) => void openPlace(event)}>
               <input
                  className="text-input"
                  type="text"
                  inputMode="url"
                  placeholder="Game ID or roblox.com link"
                  aria-label="Open a game by ID or link"
                  value={placeInput}
                  onChange={(event) => {
                     setPlaceInput(event.target.value);
                     setInputProblem(null);
                  }}
               />
               <button type="submit" className="button" disabled={opening || launcher.busyPlaceId !== null} aria-busy={opening || undefined}>
                  {opening ? <span className="spinner" aria-hidden="true" /> : <RiPlayFill size={13} aria-hidden="true" />}
                  {opening ? "Opening…" : "Open"}
               </button>
            </form>
         </div>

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

         {searching ? (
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
                  feed.rows.map((row) => (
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
