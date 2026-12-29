import { RiArrowLeftSLine, RiArrowRightSLine } from "@remixicon/react";
import { useCallback, useEffect, useRef, useState } from "react";

import type { Game } from "../games";
import { GameCard } from "./GameCard";

interface GameRowProps {
   title: string;
   meta?: string;
   games: readonly Game[];
   onPlay: (game: Game) => void;
   busyPlaceId?: number | null;
   blocked?: boolean;
   action?: React.ReactNode;
}

// A horizontal shelf of games. The arrow buttons scroll it a screen at a time and
// disable themselves at each end; no autoplay.
export function GameRow({ title, meta, games, onPlay, busyPlaceId = null, blocked = false, action }: GameRowProps) {
   const scroller = useRef<HTMLDivElement>(null);
   const [edges, setEdges] = useState({ left: false, right: false });

   const measure = useCallback(() => {
      const node = scroller.current;
      if (node === null) return;
      const left = node.scrollLeft > 2;
      const right = node.scrollLeft + node.clientWidth < node.scrollWidth - 2;
      setEdges((previous) => (previous.left === left && previous.right === right ? previous : { left, right }));
   }, []);

   useEffect(() => {
      const node = scroller.current;
      if (node === null) return;
      measure();
      node.addEventListener("scroll", measure, { passive: true });
      const observer = new ResizeObserver(measure);
      observer.observe(node);
      return () => {
         node.removeEventListener("scroll", measure);
         observer.disconnect();
      };
   }, [measure, games.length]);

   const scroll = (direction: 1 | -1) => {
      const node = scroller.current;
      if (node === null) return;
      const reduced = document.documentElement.dataset.motion === "reduced" || window.matchMedia("(prefers-reduced-motion: reduce)").matches;
      node.scrollBy({ left: direction * Math.max(240, node.clientWidth * 0.8), behavior: reduced ? "auto" : "smooth" });
   };

   if (games.length === 0) return null;

   return (
      <section className="game-row" aria-label={title}>
         <div className="section-head">
            <div className="section-head__text">
               <h2 className="section-title">{title}</h2>
               {meta !== undefined ? <span className="section-meta">{meta}</span> : null}
            </div>
            <div className="game-row__controls">
               {action}
               {(edges.left || edges.right) ? (
                  <>
                     <button
                        type="button"
                        className="icon-button icon-button--small"
                        aria-label={`Scroll ${title} left`}
                        disabled={!edges.left}
                        onClick={() => scroll(-1)}
                     >
                        <RiArrowLeftSLine size={17} aria-hidden="true" />
                     </button>
                     <button
                        type="button"
                        className="icon-button icon-button--small"
                        aria-label={`Scroll ${title} right`}
                        disabled={!edges.right}
                        onClick={() => scroll(1)}
                     >
                        <RiArrowRightSLine size={17} aria-hidden="true" />
                     </button>
                  </>
               ) : null}
            </div>
         </div>
         <div className={`game-row__scroll${edges.left ? " has-left" : ""}${edges.right ? " has-right" : ""}`} ref={scroller}>
            {games.map((game) => (
               <GameCard key={game.placeId} game={game} onPlay={onPlay} busy={busyPlaceId === game.placeId} blocked={blocked} />
            ))}
         </div>
      </section>
   );
}
