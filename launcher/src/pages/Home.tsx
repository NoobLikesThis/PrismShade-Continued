import {
   RiArrowLeftSLine,
   RiArrowRightLine,
   RiArrowRightSLine,
   RiBrushLine,
   RiCloseLine,
   RiFlashlightLine,
   RiGroupLine,
   RiPlayFill,
   RiRefreshLine,
   RiSparklingLine,
   RiStopFill,
   RiThumbUpFill,
} from "@remixicon/react";
import { AnimatePresence, motion } from "motion/react";
import { useCallback, useEffect, useRef, useState } from "react";

import {
   chooseKitFolder,
   onOffsetsProgress,
   openOverlay,
   setKitDir,
   startSession,
   stopSession,
   updateOffsets,
   type KitStatus,
   type OffsetsStatus,
   type RobloxAccount,
   type RobloxStatus,
   type SessionStatus,
   type Settings,
} from "../api";
import previewFallback from "../assets/shader-preview.jpg";
import { GameCardSkeleton } from "../components/GameCard";
import { GameRow } from "../components/GameRow";
import type { Page } from "../components/Sidebar";
import { heroArtworkFor, recentGameCards, useGameLauncher, useGamesFeed, withoutGames, type Game } from "../games";
import { CURATED_PACKS } from "../packs";
import { heroFor, type Action } from "../status";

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
   onRefresh: () => void;
   onReloadSettings: () => void;
   onGameLaunched: () => void;
   onOpenPack: (packId: string) => void;
   onNavigate: (page: Page) => void;
   autoBootRoblox?: boolean;
   statusError?: string | null;
}

const BANNER_DISMISSED = "prismshade.dismissAccountBanner";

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

const QUICK_ICONS: Record<string, React.ReactNode> = {
   essentials: <RiSparklingLine size={16} aria-hidden="true" />,
   cinematic: <RiBrushLine size={16} aria-hidden="true" />,
   minimal: <RiFlashlightLine size={16} aria-hidden="true" />,
};

function formatPlaying(count: number): string {
   if (count >= 1_000_000) return `${(count / 1_000_000).toFixed(1)}M playing`;
   if (count >= 1_000) return `${count.toLocaleString()} playing`;
   return `${count} playing`;
}

export function Home({
   kit,
   roblox,
   session,
   offsets,
   settings,
   account,
   accountBusy,
   accountError,
   played,
   onSignIn,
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
   const [selectedPlaceId, setSelectedPlaceId] = useState<number | null>(null);
   const [hideAccountBanner, setHideAccountBanner] = useState(() => {
      try {
         return window.localStorage.getItem(BANNER_DISMISSED) === "1";
      } catch {
         return false;
      }
   });

   const shelfRef = useRef<HTMLDivElement>(null);
   const [shelfEdges, setShelfEdges] = useState({ left: false, right: false });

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
   const pending = hero.pending === true;
   const launchers = roblox?.install.launchers ?? [];
   const foundLaunchers = launchers.filter((entry) => entry.found);
   const kitReady = kit.dir !== null && kit.injector && kit.overlay && (kit.nvidia || kit.engine);
   const engineMissing = !kit.nvidia && !kit.engine;
   const setupAlert =
      kit.dir === null
         ? "PrismShade kit not found. Choose your kit folder to enable effects."
         : !kit.injector || !kit.overlay
           ? "The PrismShade kit is incomplete. Re-extract the kit into one folder."
           : engineMissing
             ? "The PrismShade engine is missing from the kit folder."
             : null;

   const fromHistory = played.length > 0;
   const recents = fromHistory ? played : recentGameCards(feed, settings.recentGames ?? []);
   const recentIds = new Set(recents.map((game) => game.placeId));
   const feedRows = withoutGames(feed?.rows ?? [], recentIds);
   const popular = feedRows.find((row) => row.id === "top-playing-now") ?? feedRows[0] ?? null;
   const trending = feedRows.find((row) => row.id === "top-trending") ?? feedRows[1] ?? null;
   const shelfGames = recents.length > 0 ? recents : (popular?.games ?? []);

   const featuredGame =
      shelfGames.find((game) => game.placeId === selectedPlaceId) ?? shelfGames[0] ?? null;

   const measureShelf = useCallback(() => {
      const node = shelfRef.current;
      if (!node) return;
      setShelfEdges({
         left: node.scrollLeft > 2,
         right: node.scrollLeft + node.clientWidth < node.scrollWidth - 2,
      });
   }, []);

   useEffect(() => {
      const node = shelfRef.current;
      if (!node) return;
      measureShelf();
      node.addEventListener("scroll", measureShelf, { passive: true });
      const observer = new ResizeObserver(measureShelf);
      observer.observe(node);
      return () => {
         node.removeEventListener("scroll", measureShelf);
         observer.disconnect();
      };
   }, [measureShelf, shelfGames.length]);

   function scrollShelf(dir: -1 | 1) {
      const node = shelfRef.current;
      if (!node) return;
      const reduced = document.documentElement.dataset.motion === "reduced" || window.matchMedia("(prefers-reduced-motion: reduce)").matches;
      node.scrollBy({ left: dir * Math.max(260, node.clientWidth * 0.72), behavior: reduced ? "auto" : "smooth" });
   }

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

   function dismissAccountBanner() {
      setHideAccountBanner(true);
      try {
         window.localStorage.setItem(BANNER_DISMISSED, "1");
      } catch {
         // Storage unavailable; dismissal holds for this session.
      }
   }

   const banner = problem ?? launcher.problem ?? statusError;
   const showAccountBanner = account === null && !hideAccountBanner;
   const backdropUrl = heroArtworkFor(featuredGame) ?? previewFallback;
   const heroNeedsFix = offsetsOutdated || !kitReady;
   const launchingFeatured = featuredGame !== null && launcher.busyPlaceId === featuredGame.placeId;

   return (
      <div className="cinema-home">
         {/* Subtle Lanczos-style edge crispness filter for full-bleed lossless PNG banners */}
         <svg width="0" height="0" aria-hidden="true" style={{ position: "absolute", pointerEvents: "none" }}>
            <defs>
               <filter id="prism-banner-crisp" colorInterpolationFilters="sRGB">
                  <feConvolveMatrix
                     order="3"
                     kernelMatrix="0 -0.18 0 -0.18 1.72 -0.18 0 -0.18 0"
                     preserveAlpha="true"
                  />
               </filter>
            </defs>
         </svg>

         {/* Full-bleed lossless PNG Cinema Hero */}
         <section className="cinema-hero" data-tone={hero.tone} aria-label="Featured game and PrismShade status">
            <div className="cinema-hero__bg" aria-hidden="true">
               <AnimatePresence mode="sync">
                  <motion.img
                     key={backdropUrl}
                     src={backdropUrl}
                     alt=""
                     className="cinema-hero__img"
                     initial={{ opacity: 0, scale: 1.03 }}
                     animate={{ opacity: 1, scale: 1 }}
                     exit={{ opacity: 0 }}
                     transition={{ duration: 0.42, ease: [0.22, 1, 0.36, 1] }}
                  />
               </AnimatePresence>
               <div className="cinema-hero__prism" />
               <div className="cinema-hero__scrim" />
            </div>

            <div className="cinema-hero__inner">
               <div className="cinema-hero__copy">
                  {/* Clean editorial eyebrow — zero dark pill clutter */}
                  <div className="cinema-hero__eyebrow">
                     <span className="cinema-hero__dot" aria-hidden="true" />
                     <span>{heroNeedsFix ? hero.kicker : session.running.injector ? "Shaders active" : hero.kicker}</span>
                     {fromHistory && !heroNeedsFix ? (
                        <>
                           <span className="cinema-hero__sep" aria-hidden="true">·</span>
                           <span className="cinema-hero__eyebrow-dim">Recently played</span>
                        </>
                     ) : null}
                  </div>

                  <h1 className="cinema-hero__title">
                     {heroNeedsFix || !featuredGame ? hero.title : featuredGame.name}
                  </h1>

                  <p className="cinema-hero__meta">
                     {heroNeedsFix || !featuredGame ? (
                        hero.text
                     ) : (
                        <>
                           {featuredGame.creator ? <span>By {featuredGame.creator}</span> : null}
                           {featuredGame.creator && featuredGame.playing ? <span className="cinema-hero__sep" aria-hidden="true">·</span> : null}
                           {featuredGame.playing ? (
                              <span className="cinema-hero__stat">
                                 <RiGroupLine size={14} aria-hidden="true" />
                                 {formatPlaying(featuredGame.playing)}
                              </span>
                           ) : null}
                           {featuredGame.rating ? (
                              <>
                                 <span className="cinema-hero__sep" aria-hidden="true">·</span>
                                 <span className="cinema-hero__stat cinema-hero__stat--rating">
                                    <RiThumbUpFill size={13} aria-hidden="true" />
                                    {featuredGame.rating}%
                                 </span>
                              </>
                           ) : null}
                        </>
                     )}
                  </p>

                  <div className="cinema-hero__actions">
                     {offsetsOutdated ? (
                        <button
                           type="button"
                           className="cinema-btn cinema-btn--accent"
                           disabled={offsetsBusy || busy}
                           onClick={() => void refreshOffsets()}
                        >
                           {offsetsBusy ? <span className="spinner" aria-hidden="true" /> : <RiRefreshLine size={16} aria-hidden="true" />}
                           {offsetsBusy ? "Updating…" : "Update offsets"}
                        </button>
                     ) : !kitReady ? (
                        <button
                           type="button"
                           className="cinema-btn cinema-btn--accent"
                           disabled={busy || hero.action.kind === "none"}
                           onClick={() => void run(hero.action)}
                        >
                           {busy ? <span className="spinner" aria-hidden="true" /> : <RiArrowRightLine size={16} aria-hidden="true" />}
                           {busy ? "Working…" : hero.action.label}
                        </button>
                     ) : featuredGame ? (
                        <button
                           type="button"
                           className="cinema-btn cinema-btn--accent"
                           disabled={launchingFeatured || launcher.busyPlaceId !== null}
                           onClick={() => launcher.launch(featuredGame)}
                        >
                           {launchingFeatured ? <span className="spinner" aria-hidden="true" /> : <RiPlayFill size={16} aria-hidden="true" />}
                           {launchingFeatured ? "Launching…" : fromHistory ? "Launch" : "Play"}
                        </button>
                     ) : (
                        <button
                           type="button"
                           className="cinema-btn cinema-btn--accent"
                           disabled={pending || busy}
                           onClick={() => void run(hero.action)}
                        >
                           {busy || pending ? <span className="spinner" aria-hidden="true" /> : <RiPlayFill size={16} aria-hidden="true" />}
                           {busy ? "Working…" : hero.action.label}
                        </button>
                     )}

                     {hero.canStop ? (
                        <button
                           type="button"
                           className="cinema-btn cinema-btn--glass"
                           disabled={busy}
                           onClick={() => void stop()}
                        >
                           <RiStopFill size={13} aria-hidden="true" />
                           Stop Shaders
                        </button>
                     ) : (
                        <button
                           type="button"
                           className="cinema-btn cinema-btn--glass"
                           onClick={() => onNavigate("shaders")}
                        >
                           Browse Effects
                        </button>
                     )}
                  </div>

                  {offsetsBusy || offsetsOutdated ? (
                     <p className="cinema-hero__note" role="status">
                        {offsetsBusy
                           ? (offsetsNote ?? "Updating offsets…")
                           : "Update offsets before starting a session. Roblox can stay open."}
                     </p>
                  ) : null}
               </div>

               {/* Frosted BLOWOUT Dock Shelf with HD 16:9 banners & luminous accent highlight */}
               {shelfGames.length > 0 ? (
                  <div className="cinema-dock">
                     <div className="cinema-shelf__head">
                        <h2 className="cinema-shelf__title">{fromHistory ? "Continue playing" : "Featured"}</h2>
                        {shelfEdges.left || shelfEdges.right ? (
                           <div className="cinema-shelf__arrows">
                              <button
                                 type="button"
                                 className="cinema-arrow"
                                 aria-label="Scroll left"
                                 disabled={!shelfEdges.left}
                                 onClick={() => scrollShelf(-1)}
                              >
                                 <RiArrowLeftSLine size={16} aria-hidden="true" />
                              </button>
                              <button
                                 type="button"
                                 className="cinema-arrow"
                                 aria-label="Scroll right"
                                 disabled={!shelfEdges.right}
                                 onClick={() => scrollShelf(1)}
                              >
                                 <RiArrowRightSLine size={16} aria-hidden="true" />
                              </button>
                           </div>
                        ) : null}
                     </div>

                     <div
                        className={`cinema-shelf__scroll${shelfEdges.left ? " has-left" : ""}${shelfEdges.right ? " has-right" : ""}`}
                        ref={shelfRef}
                     >
                        {shelfGames.map((game) => {
                           const isSelected = featuredGame?.placeId === game.placeId;
                           const isLaunching = launcher.busyPlaceId === game.placeId;
                           const cardArt = heroArtworkFor(game);
                           return (
                              <div
                                 key={game.placeId}
                                 className={`cinema-card${isSelected ? " is-selected" : ""}`}
                                 role="button"
                                 tabIndex={0}
                                 aria-pressed={isSelected}
                                 onClick={() => {
                                    if (isSelected) launcher.launch(game);
                                    else setSelectedPlaceId(game.placeId);
                                 }}
                                 onMouseEnter={() => setSelectedPlaceId(game.placeId)}
                                 onKeyDown={(event) => {
                                    if (event.key === "Enter" || event.key === " ") {
                                       event.preventDefault();
                                       if (isSelected) launcher.launch(game);
                                       else setSelectedPlaceId(game.placeId);
                                    }
                                 }}
                              >
                                 <div className="cinema-card__thumb">
                                    {cardArt ? (
                                       <img src={cardArt} alt="" loading="lazy" />
                                    ) : (
                                       <span className="cinema-card__fallback">{game.name.slice(0, 2).toUpperCase()}</span>
                                    )}
                                    <button
                                       type="button"
                                       className={`cinema-card__play${isLaunching ? " is-busy" : ""}`}
                                       aria-label={`Play ${game.name}`}
                                       disabled={launcher.busyPlaceId !== null}
                                       onClick={(event) => {
                                          event.stopPropagation();
                                          launcher.launch(game);
                                       }}
                                    >
                                       {isLaunching ? <span className="spinner" aria-hidden="true" /> : <RiPlayFill size={13} aria-hidden="true" />}
                                    </button>
                                 </div>
                                 <span className="cinema-card__title">{game.name}</span>
                                 <span className="cinema-card__sub">{game.creator || "Roblox"}</span>
                              </div>
                           );
                        })}
                     </div>
                  </div>
               ) : null}
            </div>
         </section>

         {/* Lower Velvet Canvas: Alerts, Discovery Shelves, Quick Packs & Quiet Footer */}
         <div className="cinema-body">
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
               <p className="banner banner--bad" role="alert">{accountError}</p>
            ) : null}

            {setupAlert !== null ? (
               <div className="home-alert" role="status">
                  <span>{setupAlert}</span>
                  <button type="button" className="link-quiet" onClick={() => onNavigate("diagnostics")}>
                     Open diagnostics <RiArrowRightLine size={13} aria-hidden="true" />
                  </button>
               </div>
            ) : null}

            {banner !== null ? (
               <p className="banner banner--bad" role="alert">{banner}</p>
            ) : null}

            {feed?.source === "offline" ? (
               <p className="banner banner--warn">
                  The live Roblox feed is not reachable right now, so the shelves below are PrismShade’s offline picks.
               </p>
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
                     <span className="section-meta">Quick shader packs</span>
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

            <footer className="cinema-foot">
               <span>Press <kbd>Home</kbd> in Roblox for the in-game shader menu</span>
               {foundLaunchers.length > 0 ? (
                  <>
                     <span aria-hidden="true">·</span>
                     <span>Works with {foundLaunchers.map((entry) => entry.name).join(", ")}</span>
                  </>
               ) : null}
            </footer>
         </div>
      </div>
   );
}
