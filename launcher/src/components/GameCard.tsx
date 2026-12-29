import { RiPlayFill, RiThumbUpFill } from "@remixicon/react";
import type { CSSProperties } from "react";

import { colourFromName, toCss } from "../colour";
import { formatPlayers, gameInitial, timeAgo, type Game } from "../games";

interface GameCardProps {
   game: Game;
   onPlay: (game: Game) => void;
   busy?: boolean;
   blocked?: boolean;
   showCreator?: boolean;
}

export function GameCard({ game, onPlay, busy = false, blocked = false, showCreator = false }: GameCardProps) {
   const colour = colourFromName(game.name);
   const fallback = {
      "--fallback-1": toCss(colour, 0.85),
      "--fallback-2": toCss({ r: Math.round(colour.r * 0.45), g: Math.round(colour.g * 0.45), b: Math.round(colour.b * 0.5) }, 0.9),
   } as CSSProperties;
   const players = formatPlayers(game.playing);
   const lastPlayed = game.lastPlayed != null ? timeAgo(game.lastPlayed) : "";

   return (
      <button
         type="button"
         className={busy ? "game-card game-card--busy" : blocked ? "game-card game-card--blocked" : "game-card"}
         disabled={busy || blocked}
         aria-busy={busy || undefined}
         aria-label={busy ? `Launching ${game.name}` : `Play ${game.name}`}
         title={`Play ${game.name}`}
         onClick={() => onPlay(game)}
      >
         <span className="game-card__thumb" style={fallback}>
            {game.thumbnail ? (
               <img src={game.thumbnail} alt="" loading="lazy" draggable={false} />
            ) : (
               <span className="game-card__fallback" aria-hidden="true">
                  {gameInitial(game.name)}
               </span>
            )}
            <span className={busy ? "game-card__play game-card__play--busy" : "game-card__play"} aria-hidden="true">
               {busy ? (
                  <span className="spinner" />
               ) : (
                  <>
                     <RiPlayFill size={12} />
                     <span>Launch</span>
                  </>
               )}
            </span>
         </span>
         <span className="game-card__title">{game.name}</span>
         {showCreator ? <span className="game-card__creator">{game.creator}</span> : null}
         <span className="game-card__meta">
            {lastPlayed !== "" ? (
               <span>Played {lastPlayed}</span>
            ) : players !== "" ? (
               <span>{players} playing</span>
            ) : game.creator ? (
               <span>{game.creator}</span>
            ) : null}
            {game.rating !== null ? (
               <span className="rating-dot">
                  <RiThumbUpFill size={11} aria-hidden="true" />
                  {Math.round(game.rating)}%
               </span>
            ) : null}
         </span>
      </button>
   );
}

export function GameCardSkeleton() {
   return (
      <div className="game-card game-card--skeleton" aria-hidden="true">
         <div className="game-card__skeleton-thumb" />
         <div className="game-card__skeleton-line" />
         <div className="game-card__skeleton-line game-card__skeleton-line--short" />
      </div>
   );
}
