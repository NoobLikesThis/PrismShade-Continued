import { RiFileCopyLine, RiFolderOpenLine } from "@remixicon/react";
import { motion } from "motion/react";
import { useEffect, useRef, useState } from "react";

import { openPlace, readLog, type KitStatus, type Place, type SessionStatus } from "../api";

interface DiagnosticsProps {
   kit: KitStatus;
   session: SessionStatus;
}

const POLL_MS = 2000;
const LINES = 200;

export function Diagnostics({ kit, session }: DiagnosticsProps) {
   const [lines, setLines] = useState<string[]>([]);
   const [problem, setProblem] = useState<string | null>(null);
   const [copied, setCopied] = useState(false);
   const end = useRef<HTMLDivElement>(null);

   useEffect(() => {
      let current = true;

      const load = () =>
         readLog(LINES)
            .then((next) => {
               if (current) {
                  setLines(next);
                  setProblem(null);
               }
            })
            .catch((failure: unknown) => current && setProblem(String(failure)));

      void load();

      const timer = window.setInterval(() => void load(), POLL_MS);

      return () => {
         current = false;
         window.clearInterval(timer);
      };
   }, []);

   useEffect(() => {
      end.current?.scrollIntoView({ block: "end" });
   }, [lines]);

   async function open(place: Place) {
      try {
         setProblem(null);
         await openPlace(place);
      } catch (failure) {
         setProblem(String(failure));
      }
   }

   async function copy() {
      await navigator.clipboard.writeText(lines.join("\n"));
      setCopied(true);
      window.setTimeout(() => setCopied(false), 1400);
   }

   const reading = session.reading;

   return (
      <motion.div className="diag" initial={{ opacity: 0 }} animate={{ opacity: 1 }}>
         <header className="page-head">
            <h1 className="page-title">Diagnostics</h1>
            <p className="page-meta">{kit.dir ?? "No kit folder"}</p>
         </header>

         <div className="diag__now">
            <span className="label">Now</span>
            <p className="diag__state">{reading.message ?? (session.running.injector ? "Running" : "Not running")}</p>
         </div>

         <div className="diag__tools">
            <button type="button" className="button" onClick={() => void open("logs")}>
               <RiFolderOpenLine size={14} aria-hidden="true" />
               Logs folder
            </button>
            <button type="button" className="button" onClick={() => void open("kit")}>
               Kit folder
            </button>
            <button type="button" className="button" disabled={lines.length === 0} onClick={() => void copy()}>
               <RiFileCopyLine size={14} aria-hidden="true" />
               {copied ? "Copied" : "Copy log"}
            </button>
         </div>

         {problem !== null ? <p className="banner banner--bad">{problem}</p> : null}

         <div className="log" role="log" aria-label="Controller log">
            {lines.length === 0 && problem === null ? <p className="muted">Nothing logged yet.</p> : null}
            {lines.map((line, index) => (
               <p key={`${index}:${line}`} className="log__line" data-kind={line.startsWith("STATUS") ? "status" : line.startsWith("ERROR") || line.includes("Failed") ? "bad" : "plain"}>
                  {line}
               </p>
            ))}
            <div ref={end} />
         </div>
      </motion.div>
   );
}
