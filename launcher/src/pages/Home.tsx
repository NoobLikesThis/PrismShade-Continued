import {
   RiArrowRightLine,
   RiBrushLine,
   RiFlashlightLine,
   RiPlayFill,
   RiRefreshLine,
   RiSparklingLine,
   RiStopFill,
} from "@remixicon/react";
import { useEffect, useState, type CSSProperties } from "react";

import {
   chooseKitFolder,
   onOffsetsProgress,
   openOverlay,
   setKitDir,
   startSession,
   stopSession,
   updateOffsets,
   type Accent,
   type KitStatus,
   type OffsetsStatus,
   type RobloxAccount,
   type RobloxStatus,
   type SessionStatus,
   type Settings,
} from "../api";
import { colourFromName, toCss } from "../colour";
import { GameCardSkeleton } from "../components/GameCard";
import { GameRow } from "../components/GameRow";
import { Greeting } from "../components/Greeting";
import { Logo } from "../components/Logo";
import { AccentPicker } from "../components/controls";
import { PrismArt } from "../components/PrismArt";
import { SetupList } from "../components/SetupList";
import type { Page } from "../components/Sidebar";
import { formatPlayers, gameInitial, recentGameCards, useGameLauncher, useGamesFeed, type Game } from "../games";
import { CURATED_PACKS } from "../packs";
import { heroFor, stepsFor, type Action } from "../status";

interface HomeProps {
   kit: KitStatus;
   roblox: RobloxStatus | null;
   session: SessionStatus;
   offsets: OffsetsStatus | null;
   settings: Settings;
   accountName: string | null;
   account: RobloxAccount | null;
   accountBusy: boolean;
   accountError: string | null;
   played: Game[];
   onSignIn: () => Promise<void>;
   onSignOut: () => Promise<void>;
   onAccent: (accent: Accent) => void;
   onRefresh: () => void;
   onReloadSettings: () => void;
   onGameLaunched: () => void;
   onOpenPack: (packId: string) => void;
   onNavigate: (page: Page) => void;
   autoBootRoblox?: boolean;
   statusError?: string | null;
}

function heroTitle(kit: KitStatus, session: SessionStatus): string {
   if (kit.dir === null || !kit.injector || !kit.overlay || (!kit.nvidia && !kit.engine)) {
      return "Let’s finish setting up.";
   }

   if (!session.running.injector) return "Ready when you are.";

   switch (session.reading.stage) {
      case "failed":
         return "Let’s get you connected.";
      case "rendering":
         return "You’re all set.";
      case "readyForOverlay":
         return "Roblox is ready.";
      case "hidden":
      case "needsFocus":
         return "Overlay hidden.";
      default:
         return "We’ll take it from here.";
   }
}

function LoadingRow({ title }: { title: string }) {
   return (
      <section className="game-row" aria-label={`Loading ${title}`}>
         <div className="section-head">
            <div className="section-head__text">
               <h2 className="section-title">{title}</h2>
            </div>
         </div>
         <div className="game-row__scroll" aria-hidden="true">
            {Array.from({ length: 6 }, (_, index) => (
               <GameCardSkeleton key={index} />
            ))}
         </div>
      </section>
   );
}

function fallbackStyle(name: string): CSSProperties {
   const colour = colourFromName(name);
   return {
      "--fallback-1": toCss(colour, 0.85),
      "--fallback-2": toCss({ r: Math.round(colour.r * 0.45), g: Math.round(colour.g * 0.45), b: Math.round(colour.b * 0.5) }, 0.9),
   } as CSSProperties;
}

const QUICK_ICONS: Record<string, React.ReactNode> = {
   essentials: <RiSparklingLine size={18} aria-hidden="true" />,
   cinematic: <RiBrushLine size={18} aria-hidden="true" />,
   minimal: <RiFlashlightLine size={18} aria-hidden="true" />,
};

export function Home({
   kit,
   roblox,
   session,
   offsets,
   settings,
   accountName,
   account,
   accountBusy,
   accountError,
   played,
   onSignIn,
   onSignOut,
   onAccent,
   onRefresh,
   onReloadSettings,
   onGameLaunched,
   onOpenPack,
   onNavigate,
   autoBootRoblox = false,
   statusError = null,
}: HomeProps) {
   const [busy, setBusy] = useState(false);
   const [offsetsBusy, setOffsetsBusy] = useState(false);
   const [offsetsNote, setOffsetsNote] = useState<string | null>(null);
   const [problem, setProblem] = useState<string | null>(null);

   const launcher = useGameLauncher(onGameLaunched);
   const { feed, loading: feedLoading, refresh: refreshFeed } = useGamesFeed();

   useEffect(() => {
      let cancelled = false;
      let stop: (() => void) | null = null;

      void onOffsetsProgress((message) => {
         if (!cancelled) setOffsetsNote(message);
      }).then((unlisten) => {
         if (cancelled) unlisten();
         else stop = unlisten;
      });

      return () => {
         cancelled = true;
         stop?.();
      };
   }, []);

   const offsetsOutdated = offsets?.outdated === true;
   const hero = heroFor(kit, session, autoBootRoblox, offsetsOutdated);
   const steps = stepsFor(kit, roblox, session, offsetsOutdated);
   const launchers = roblox?.install.launchers ?? [];
   const foundLaunchers = launchers.filter((entry) => entry.found);
   const title = offsetsOutdated ? "A quick update first." : heroTitle(kit, session);
   const browsing = !offsetsOutdated && session.reading.stage === "rendering";
   const actionable = !offsetsOutdated && (browsing || hero.action.kind !== "none");

   async function run(action: Action) {
      setProblem(null);
      setBusy(true);

      try {
         if (action.kind === "chooseKit") {
            const folder = await chooseKitFolder();

            if (folder !== null) {
               await setKitDir(folder);
               onReloadSettings();
            }
         } else if (action.kind === "start") {
            const started = await startSession();
            if (!started) {
               setProblem("Offsets are out of date. Press Update offsets, then start again.");
            }
         } else if (action.kind === "openOverlay") {
            await openOverlay();
         }
      } catch (failure) {
         setProblem(String(failure));
      } finally {
         setBusy(false);
         onRefresh();
      }
   }

   async function stop() {
      setProblem(null);
      setBusy(true);

      try {
         await stopSession();
      } catch (failure) {
         setProblem(String(failure));
      } finally {
         setBusy(false);
         onRefresh();
      }
   }

   async function refreshOffsets() {
      setProblem(null);
      setOffsetsBusy(true);
      setOffsetsNote(null);

      try {
         await updateOffsets();
      } catch (failure) {
         setProblem(String(failure));
      } finally {
         setOffsetsBusy(false);
         setOffsetsNote(null);
         onRefresh();
      }
   }

   const fromHistory = played.length > 0;
   const recents = fromHistory ? played : recentGameCards(feed, settings.recentGames ?? []);
   const displayName = account !== null ? account.displayName || account.username : accountName;
   const rows = feed?.rows ?? [];
   const popular = rows.find((row) => row.id === "top-playing-now") ?? rows[0] ?? null;
   const trending = rows.find((row) => row.id === "top-trending") ?? rows[1] ?? null;
   const featured: Game | null = feed?.featured ?? popular?.games[0] ?? null;
   const readyCount = steps.filter((step) => step.state === "ok").length;
   const banner = problem ?? launcher.problem ?? statusError;

   return (
      <div className="page-frame home">
         <Greeting
            name={displayName}
            avatarUrl={account?.avatarUrl ?? null}
            aside={
               <div className="accent-inline">
                  <span className="accent-inline__label">Accent</span>
                  <AccentPicker value={settings.accent} onChange={onAccent} />
               </div>
            }
         />

         <div className="hub">
            <div className="hub__main">
               <section className="hero" data-tone={hero.tone} aria-label="PrismShade status">
                  <PrismArt />
                  <div className="hero__scrim" aria-hidden="true" />
                  <div className="hero__content">
                     <p className="hero__kicker">
                        <span className="hero__dot" aria-hidden="true" />
                        {hero.kicker}
                     </p>
                     <h2 className="hero__title">{title}</h2>
                     <p className="hero__text">{hero.text}</p>
                     <div className="hero__actions">
                        {offsetsOutdated ? (
                           <button
                              type="button"
                              className="play-button"
                              disabled={offsetsBusy || busy}
                              title="Read the current client build's offsets. Roblox stays open afterwards."
                              onClick={() => void refreshOffsets()}
                           >
                              {offsetsBusy ? (
                                 <span className="spinner" aria-hidden="true" />
                              ) : (
                                 <RiRefreshLine size={16} aria-hidden="true" />
                              )}
                              {offsetsBusy ? "Updating…" : "Update offsets"}
                           </button>
                        ) : (
                           <button
                              type="button"
                              className="play-button"
                              disabled={!actionable || busy}
                              onClick={() => (browsing ? onNavigate("shaders") : void run(hero.action))}
                           >
                              {hero.action.kind === "openOverlay" || hero.action.kind === "start" ? (
                                 <RiPlayFill size={16} aria-hidden="true" />
                              ) : (
                                 <RiArrowRightLine size={16} aria-hidden="true" />
                              )}
                              {busy ? "Working…" : browsing ? "Browse effects" : hero.action.label}
                           </button>
                        )}

                        {hero.canStop ? (
                           <button type="button" className="button button--glass" disabled={busy} onClick={() => void stop()}>
                              <RiStopFill size={13} aria-hidden="true" />
                              Stop
                           </button>
                        ) : null}
                     </div>
                     {offsetsBusy || offsetsOutdated ? (
                        <p className="hero__note" role="status">
                           {offsetsBusy
                              ? (offsetsNote ?? "Updating offsets…")
                              : "Update offsets before starting a session. Roblox can stay open."}
                        </p>
                     ) : null}
                  </div>
               </section>

               {banner !== null ? (
                  <p className="banner banner--bad" role="alert">
                     {banner}
                  </p>
               ) : null}

               {feed?.source === "offline" ? (
                  <p className="banner banner--warn">
                     The live Roblox feed is not reachable right now, so the shelves below are PrismShade’s offline picks.
                  </p>
               ) : null}

               {recents.length > 0 ? (
                  <GameRow
                     title={fromHistory ? "Continue playing" : "Continue"}
                     meta={
                        fromHistory
                           ? recents.length === 1
                              ? "Your last played game"
                              : `${recents.length} games from your Roblox activity`
                           : recents.length === 1
                             ? "1 recent game"
                             : `${recents.length} recent games`
                     }
                     games={recents}
                     onPlay={launcher.launch}
                     busyPlaceId={launcher.busyPlaceId}
                     blocked={launcher.busyPlaceId !== null}
                  />
               ) : null}

               {feedLoading && feed === null ? (
                  <>
                     <LoadingRow title="Popular now" />
                     <LoadingRow title="Trending this week" />
                  </>
               ) : feed === null ? (
                  <section className="game-row" aria-label="Roblox games">
                     <div className="section-head">
                        <div className="section-head__text">
                           <h2 className="section-title">Roblox games</h2>
                        </div>
                        <button type="button" className="button button--small" onClick={refreshFeed}>
                           <RiRefreshLine size={13} aria-hidden="true" />
                           Retry
                        </button>
                     </div>
                     <div className="games-empty">
                        <strong>The game feed could not be loaded.</strong>
                        <span>Check your connection and try again, or open the Games page after a refresh.</span>
                     </div>
                  </section>
               ) : (
                  <>
                     {popular !== null ? (
                        <GameRow
                           title="Popular now"
                           meta={`${popular.games.length} games`}
                           games={popular.games}
                           onPlay={launcher.launch}
                           busyPlaceId={launcher.busyPlaceId}
                           blocked={launcher.busyPlaceId !== null}
                           action={
                              <button type="button" className="link-quiet" onClick={() => onNavigate("games")}>
                                 See all <RiArrowRightLine size={13} aria-hidden="true" />
                              </button>
                           }
                        />
                     ) : null}
                     {trending !== null ? (
                        <GameRow
                           title="Trending this week"
                           meta={`${trending.games.length} games`}
                           games={trending.games}
                           onPlay={launcher.launch}
                           busyPlaceId={launcher.busyPlaceId}
                           blocked={launcher.busyPlaceId !== null}
                        />
                     ) : null}
                  </>
               )}

               <section className="quick-looks" aria-label="Quick effect packs">
                  <div className="section-head">
                     <div className="section-head__text">
                        <h2 className="section-title">Find your look</h2>
                        <span className="section-meta">Quick packs</span>
                     </div>
                     <button type="button" className="link-quiet" onClick={() => onNavigate("shaders")}>
                        Open Effects <RiArrowRightLine size={13} aria-hidden="true" />
                     </button>
                  </div>
                  <div className="quick-looks__grid">
                     {CURATED_PACKS.map((pack) => (
                        <button key={pack.id} type="button" className="quick-card" onClick={() => onOpenPack(pack.id)}>
                           <span className="quick-card__icon" aria-hidden="true">
                              {QUICK_ICONS[pack.id]}
                           </span>
                           <span className="quick-card__title">{pack.title}</span>
                           <span className="quick-card__text">{pack.summary}</span>
                           <span className="quick-card__link">
                              {pack.collections.length === 0 ? "Always included" : "View pack"}
                              <RiArrowRightLine size={12} aria-hidden="true" />
                           </span>
                        </button>
                     ))}
                  </div>
               </section>
            </div>

            <aside className="hub__rail" aria-label="Highlights and setup">
               <section className={account !== null ? "account-card" : "account-card account-card--link"} aria-label="Roblox account">
                  {account !== null ? (
                     <>
                        <div className="account-card__head">
                           <span className="account-card__avatar">
                              {account.avatarUrl ? (
                                 <img src={account.avatarUrl} alt="" draggable={false} />
                              ) : (
                                 (account.displayName || account.username).trim().charAt(0).toUpperCase()
                              )}
                           </span>
                           <div className="account-card__text">
                              <span className="account-card__name">{account.displayName || account.username}</span>
                              <span className="account-card__handle">@{account.username}</span>
                           </div>
                           <span className="pill pill--good">Linked</span>
                        </div>
                        <div className="account-card__foot">
                           <span className="account-card__meta">
                              {played.length > 0
                                 ? `${played.length} recent ${played.length === 1 ? "game" : "games"}`
                                 : "Games you play will appear here"}
                           </span>
                           <button type="button" className="link-quiet" onClick={() => void onSignOut()}>
                              Sign out
                           </button>
                        </div>
                     </>
                  ) : (
                     <>
                        <div className="account-card__head">
                           <span className="account-card__avatar account-card__avatar--empty" aria-hidden="true">
                              R
                           </span>
                           <div className="account-card__text">
                              <span className="account-card__name">Link your Roblox account</span>
                              <span className="account-card__handle">Uses Roblox’s own sign-in page</span>
                           </div>
                        </div>
                        <p className="account-card__copy">
                           Your Roblox name and avatar follow you here, and the games you play on this PC appear first. Only
                           your public profile is kept.
                        </p>
                        <button
                           type="button"
                           className="button button--primary account-card__button"
                           disabled={accountBusy}
                           onClick={() => void onSignIn()}
                        >
                           {accountBusy ? <span className="spinner" aria-hidden="true" /> : null}
                           {accountBusy ? "Waiting for sign-in…" : "Sign in with Roblox"}
                        </button>
                     </>
                  )}
                  {accountError !== null ? (
                     <p className="account-card__error" role="alert">
                        {accountError}
                     </p>
                  ) : null}
               </section>

               {featured !== null ? (
                  <section className="spotlight" aria-label="Featured game">
                     <div className="spotlight__thumb" style={fallbackStyle(featured.name)}>
                        {featured.thumbnail ? (
                           <img src={featured.thumbnail} alt="" loading="lazy" draggable={false} />
                        ) : (
                           <span className="game-card__fallback" aria-hidden="true">
                              {gameInitial(featured.name)}
                           </span>
                        )}
                        <span className="spotlight__badge">Featured</span>
                     </div>
                     <div className="spotlight__body">
                        <h2 className="spotlight__title" title={featured.name}>
                           {featured.name}
                        </h2>
                        <p className="spotlight__meta">
                           {featured.playing !== null ? (
                              <span>{formatPlayers(featured.playing)} playing</span>
                           ) : (
                              <span>{featured.creator}</span>
                           )}
                           {featured.rating !== null ? <span className="rating-dot">{Math.round(featured.rating)}%</span> : null}
                        </p>
                        <div className="spotlight__foot">
                           <span className="spotlight__creator" title={featured.creator}>
                              by {featured.creator}
                           </span>
                           <button
                              type="button"
                              className="spotlight__play"
                              disabled={launcher.busyPlaceId !== null}
                              onClick={() => void launcher.launch(featured)}
                           >
                              {launcher.busyPlaceId === featured.placeId ? (
                                 <span className="spinner" aria-hidden="true" />
                              ) : (
                                 <RiPlayFill size={13} aria-hidden="true" />
                              )}
                              Play
                           </button>
                        </div>
                     </div>
                  </section>
               ) : (
                  <section className="spotlight spotlight--empty" aria-label="Featured game">
                     <span className="side-card__title">Featured game</span>
                     <p>{feedLoading ? "Loading today’s picks from Roblox…" : "A featured game will appear here when the feed is available."}</p>
                  </section>
               )}

               <section className="side-card" aria-label="Setup checklist">
                  <div className="side-card__head">
                     <span className="side-card__title">Setup</span>
                     <span className="side-card__meta">
                        {readyCount} of {steps.length} ready
                     </span>
                  </div>
                  <SetupList steps={steps} onAction={(action) => void run(action)} />
                  {foundLaunchers.length > 0 ? (
                     <p className="side-card__note">
                        Works with {foundLaunchers.map((launcher) => launcher.name).join(", ")} and the Roblox app.
                     </p>
                  ) : null}
                  <div className="side-card__foot">
                     <button type="button" className="link-quiet" onClick={() => onNavigate("diagnostics")}>
                        Open diagnostics <RiArrowRightLine size={13} aria-hidden="true" />
                     </button>
                  </div>
               </section>

               <div className="brand-card" aria-hidden="true">
                  <span className="brand-card__mark">
                     <Logo size={52} />
                  </span>
                  <span className="brand-card__hint">
                     <kbd>Home</kbd> opens the in-game menu
                  </span>
               </div>
            </aside>
         </div>
      </div>
   );
}
