import {
   RiArrowDownSLine,
   RiCheckLine,
   RiDownloadLine,
   RiExternalLinkLine,
   RiSearchLine,
   RiSparklingLine,
} from "@remixicon/react";
import { AnimatePresence, motion } from "motion/react";
import { listen, type UnlistenFn } from "@tauri-apps/api/event";
import { useEffect, useMemo, useRef, useState } from "react";

import { installShaders, openUrl, shaderState, type InstallResult } from "../api";
import { effectKey, effectPath, groupEffects, selectEffects, selectionState, uniqueEffects, type EffectGroup, type FxEntry } from "../effects";
import { CURATED_PACKS, packInstallStats, type CuratedPack } from "../packs";

export { effectKey, uniqueEffects } from "../effects";

export function Shaders({ kitDir, focusPack = null }: { kitDir: string | null; focusPack?: string | null }) {
   const [catalog, setCatalog] = useState<FxEntry[]>([]);
   const [catalogError, setCatalogError] = useState("");
   const [query, setQuery] = useState("");
   const [selected, setSelected] = useState<Set<string>>(() => new Set());
   const [installed, setInstalled] = useState<Set<string>>(() => new Set());
   const [installing, setInstalling] = useState(false);
   const [progress, setProgress] = useState<{ message: string; value: number } | null>(null);
   const [result, setResult] = useState<InstallResult | null>(null);
   const [stateError, setStateError] = useState("");
   const [linkError, setLinkError] = useState("");
   const installActive = useRef(false);

   useEffect(() => {
      let active = true;
      setInstalled(new Set());
      setSelected(new Set());
      setResult(null);
      setStateError("");
      setLinkError("");
      if (kitDir) void shaderState()
         .then((names) => { if (active) setInstalled(new Set(names)); })
         .catch((error) => { if (active) setStateError(String(error)); });
      return () => { active = false; };
   }, [kitDir]);

   useEffect(() => {
      if (focusPack === null) return;
      const node = document.querySelector<HTMLElement>(`[data-pack="${focusPack}"]`);
      if (node === null) return;
      const reduced = document.documentElement.dataset.motion === "reduced" || window.matchMedia("(prefers-reduced-motion: reduce)").matches;
      node.scrollIntoView({ behavior: reduced ? "auto" : "smooth", block: "nearest" });
   }, [focusPack, catalog.length]);

   useEffect(() => {
      const controller = new AbortController();
      void fetch("/fx-catalog.json", { signal: controller.signal })
         .then((response) => {
            if (!response.ok) throw new Error("The effect catalog could not be loaded.");
            return response.json() as Promise<{ effects: FxEntry[] }>;
         })
         .then((data) => setCatalog(uniqueEffects(data.effects)))
         .catch((error) => { if (!controller.signal.aborted) setCatalogError(String(error)); });
      return () => controller.abort();
   }, []);

   const groups = useMemo(() => groupEffects(catalog), [catalog]);
   // The catalog is one entry per (repository, effect file), and every entry is a
   // distinct installable effect. Count entries, not unique file names: the old
   // unique-name count disagreed with what "Select all" and Install acted on.
   const effectCount = catalog.length;
   const q = query.trim().toLowerCase();
   const visibleGroups = useMemo(() => groups.map((group) => ({
      group,
      matches: group.id.toLowerCase().includes(q) ? group.effects : group.effects.filter((entry) => entry.name.toLowerCase().includes(q)),
   })).filter(({ matches }) => matches.length > 0), [groups, q]);
   const matches = useMemo(() => visibleGroups.flatMap(({ matches }) => matches), [visibleGroups]);

   function choose(entries: FxEntry[], checked: boolean) {
      setSelected((previous) => selectEffects(previous, entries, checked));
   }

   function openLink(url: string) {
      setLinkError("");
      void openUrl(url).catch((error) => setLinkError(String(error)));
   }

   async function installEntries(picked: FxEntry[], label: string) {
      if (!kitDir || picked.length === 0 || installActive.current) return;
      installActive.current = true;
      setInstalling(true);
      setResult(null);
      setProgress({ message: `Preparing ${label}…`, value: 0.02 });
      let unlisten: UnlistenFn | undefined;
      let finished = false;
      try {
         unlisten = await listen<{ collection: string; index: number; total: number }>("shader-install-progress", ({ payload }) => {
            if (finished) return;
            setProgress({
               message: payload.total > 0 ? `${payload.collection} · ${payload.index} of ${payload.total} collections` : payload.collection,
               value: payload.total > 0 ? payload.index / payload.total : 0.03,
            });
         });
         const response = await installShaders(picked.map((entry) => ({ name: entry.name, githubUrl: entry.github_url })));
         setResult(response);
         setInstalled((previous) => new Set([...previous, ...response.installed]));
         const succeeded = picked.filter((entry) => response.installed.includes(effectPath(entry)));
         setSelected((previous) => selectEffects(previous, succeeded, false));
      } catch (error) {
         setResult({ installed: [], failed: [{ name: label, reason: String(error) }] });
      } finally {
         finished = true;
         unlisten?.();
         setProgress(null);
         setInstalling(false);
         installActive.current = false;
      }
   }

   async function install() {
      const picked = catalog.filter((entry) => selected.has(effectKey(entry)));
      await installEntries(picked, "collections");
   }

   async function installPack(pack: CuratedPack) {
      const stats = packInstallStats(catalog, installed, pack);
      await installEntries(stats.missing, pack.title);
   }

   if (!kitDir) {
      return (
         <div className="page-frame effects-page">
            <header className="page-header">
               <div className="page-header__text">
                  <h1 className="page-title">Effects</h1>
                  <p className="page-subtitle">Shape the look of every game with PrismShade’s own effect engine.</p>
               </div>
            </header>
            <div className="banner banner--bad">Choose the kit folder in Settings before installing effects.</div>
         </div>
      );
   }

   const showInstallBar = selected.size > 0 || installing || progress !== null || result !== null;

   return (
      <div className={`page-frame effects-page${showInstallBar ? " effects-page--bar-open" : ""}`}>
         <header className="page-header">
            <div className="page-header__text">
               <h1 className="page-title">Effects</h1>
               <p className="page-subtitle">Pick a quick pack, or build your own list from the community library.</p>
            </div>
            <div className="page-header__actions">
               <span className="section-meta">{effectCount.toLocaleString()} effects · {groups.length} collections</span>
            </div>
         </header>

         <p className="builtin-note" aria-label="Built-in effects">
            <RiSparklingLine size={14} className="builtin-note__icon" aria-hidden="true" />
            <span>
               <strong>Built-in effects:</strong> Color grading, Sharpen, and Vignette are always included — press <kbd>Home</kbd> in-game to try them.
            </span>
         </p>

         <section className="fx-section" aria-label="Quick effect packs">
            <div className="section-head">
               <div className="section-head__text">
                  <h2 className="section-title">Quick packs</h2>
                  <span className="section-meta">Curated for fast shader compilation</span>
               </div>
            </div>
            <p className="fx-lede">Install just the essentials in one click instead of hundreds of unused shaders.</p>
            <div className="pack-grid pack-grid--cols">
               {CURATED_PACKS.map((pack) => {
                  const builtIn = pack.collections.length === 0;
                  const featured = pack.id === "essentials";
                  const stats = packInstallStats(catalog, installed, pack);
                  const allInstalled = !builtIn && stats.total > 0 && stats.missing.length === 0;
                  const missingCount = stats.missing.length;
                  const missingLabel = `${missingCount} ${missingCount === 1 ? "file" : "files"}`;
                  const totalLabel = `${stats.total} ${stats.total === 1 ? "file" : "files"}`;
                  const buttonLabel = stats.installedCount > 0
                     ? `Install ${missingCount} remaining`
                     : `Install ${missingLabel}`;
                  return (
                     <div
                        key={pack.id}
                        data-pack={pack.id}
                        className={`pack-card pack-card--static${featured ? " pack-card--featured" : ""}${builtIn ? " pack-card--muted" : ""}${allInstalled ? " pack-card--done" : ""}${focusPack === pack.id ? " pack-card--focus" : ""}`}
                     >
                        <div className="pack-card__head">
                           <span className="pack-card__title">
                              {featured ? <RiSparklingLine size={15} className="pack-card__spark" aria-hidden="true" /> : null}
                              {pack.title}
                           </span>
                           {allInstalled ? (
                              <span className="pack-card__badge pack-card__badge--ok">
                                 <RiCheckLine size={12} aria-hidden="true" /> Installed
                              </span>
                           ) : builtIn ? (
                              <span className="pack-card__hint-badge">{pack.compileHint}</span>
                           ) : pack.badge ? (
                              <span className="pack-card__badge">{pack.badge}</span>
                           ) : null}
                        </div>
                        <p className="pack-card__summary">{pack.summary}</p>
                        <p className="pack-card__includes">
                           <span>Includes:</span> {pack.highlights.join(", ")}
                        </p>
                        {!builtIn && stats.total > 0 ? (
                           <div className="pack-card__meta">
                              <span>
                                 {stats.installedCount > 0 && !allInstalled
                                    ? `${stats.installedCount} of ${totalLabel} installed`
                                    : totalLabel}
                              </span>
                              <span>{pack.compileHint}</span>
                           </div>
                        ) : null}
                        <div className="pack-card__foot">
                           {builtIn ? (
                              <>
                                 <span className="muted">No download needed</span>
                                 <span className="pack-card__always"><RiCheckLine size={13} aria-hidden="true" /> Always on</span>
                              </>
                           ) : (
                              <>
                                 <span className="muted">
                                    {allInstalled ? "All pack files installed" : stats.installedCount > 0 ? `${missingLabel} left to download` : "Ready to install"}
                                 </span>
                                 <button
                                    type="button"
                                    className={`button button--small${featured && !allInstalled ? " button--primary" : ""}`}
                                    disabled={installing || allInstalled || missingCount === 0}
                                    title={stats.installedCount > 0 && missingCount > 0
                                       ? `${stats.installedCount} of ${totalLabel} in this pack are already installed (${missingLabel} remaining)`
                                       : undefined}
                                    onClick={() => void installPack(pack)}
                                 >
                                    {allInstalled ? (
                                       <><RiCheckLine size={13} aria-hidden="true" /> Ready</>
                                    ) : (
                                       <><RiDownloadLine size={13} aria-hidden="true" /> {buttonLabel}</>
                                    )}
                                 </button>
                              </>
                           )}
                        </div>
                     </div>
                  );
               })}
            </div>
         </section>

         <section className="fx-section" aria-label="Community effect collections">
            <div className="section-head">
               <div className="section-head__text">
                  <h2 className="section-title">Explore collections</h2>
                  <span className="section-meta">{groups.length} GitHub collections</span>
               </div>
            </div>
            <p className="fx-lede">
               Browse community shader packs from GitHub. Installed effects appear automatically in-game.
            </p>

            <div className="fx-toolbar-bar">
               <label className="search">
                  <RiSearchLine size={16} aria-hidden="true" />
                  <input
                     type="search"
                     placeholder="Search effects or collections"
                     aria-label="Search community effects"
                     value={query}
                     onChange={(event) => setQuery(event.target.value)}
                  />
               </label>
               <fieldset className="fx-toolbar-bar__controls" disabled={installing || catalog.length === 0}>
                  <SelectionCheckbox
                     label={`Select all ${effectCount.toLocaleString()}`}
                     state={selectionState(selected, catalog)}
                     onChange={(checked) => choose(catalog, checked)}
                  />
                  {q && matches.length > 0 ? (
                     <button className="button button--small" type="button" onClick={() => choose(matches, true)}>
                        Select {matches.length.toLocaleString()} {matches.length === 1 ? "match" : "matches"}
                     </button>
                  ) : null}
                  <span
                     className={`fx-selection-pill${selected.size > 0 ? " fx-selection-pill--active" : ""}`}
                     role="status"
                  >
                     {selected.size.toLocaleString()} selected
                     {q ? ` · ${matches.length.toLocaleString()} ${matches.length === 1 ? "match" : "matches"}` : ""}
                  </span>
                  {selected.size > 0 ? (
                     <button className="button button--ghost button--small" type="button" onClick={() => setSelected(new Set())}>
                        Clear
                     </button>
                  ) : null}
               </fieldset>
            </div>
            {selected.size > 200 ? (
               <p className="fx-selection-warn">
                  Large selections compile much slower — Quick packs above cover most presets in a few seconds.
               </p>
            ) : null}
            {catalogError ? <div className="banner banner--bad" role="alert">{catalogError}</div> : null}
            {stateError ? <div className="banner banner--bad" role="alert">Could not read installed effects: {stateError}</div> : null}
            {linkError ? <div className="banner banner--bad" role="alert">{linkError}</div> : null}
            {catalog.length === 0 && !catalogError ? <p className="muted" role="status">Loading collections…</p> : null}
            {catalog.length > 0 && visibleGroups.length === 0 ? <p className="muted">No effects or collections match this search.</p> : null}

            <fieldset className="fx-collections" disabled={installing}>
               {visibleGroups.map(({ group, matches }) => (
                  <Collection
                     key={group.id}
                     group={group}
                     matches={matches}
                     query={q}
                     selected={selected}
                     installed={installed}
                     choose={choose}
                     openLink={openLink}
                  />
               ))}
            </fieldset>

            <AnimatePresence>
               {showInstallBar ? (
                  <motion.div
                     className="fx-install-bar"
                     initial={{ opacity: 0, y: 18 }}
                     animate={{ opacity: 1, y: 0 }}
                     exit={{ opacity: 0, y: 18 }}
                     transition={{ duration: 0.2, ease: [0.22, 1, 0.36, 1] }}
                  >
                     {selected.size > 0 || installing ? (
                        <button type="button" className="play-button" disabled={selected.size === 0 || installing} onClick={() => void install()}>
                           {installing ? <span className="spinner" aria-hidden="true" /> : <RiDownloadLine size={16} aria-hidden="true" />}
                           {installing ? `Installing ${selected.size.toLocaleString()} effects…` : `Install ${selected.size.toLocaleString()} effect${selected.size === 1 ? "" : "s"}`}
                        </button>
                     ) : null}
                     {progress !== null ? (
                        <div className="progress-bar" role="status" aria-live="polite">
                           <div className="progress-bar__head">
                              <span>{progress.message}</span>
                              <span>{Math.round(progress.value * 100)}%</span>
                           </div>
                           <div className="progress-bar__track">
                              <span className="progress-bar__fill" style={{ width: `${Math.round(progress.value * 100)}%` }} />
                           </div>
                        </div>
                     ) : null}
                     {result ? (
                        <span className="fx-install-bar__result" role="status">
                           {result.installed.length} installed{result.failed.length ? ` · ${result.failed.length} failed` : ""}
                        </span>
                     ) : null}
                     {selected.size > 0 && !installing ? (
                        <button type="button" className="button button--ghost button--small fx-install-bar__clear" onClick={() => setSelected(new Set())}>
                           Clear
                        </button>
                     ) : null}
                  </motion.div>
               ) : null}
            </AnimatePresence>
            {result?.installed.length ? <p className="fx-hint">In game, press Home and choose Reload effects to load the new files.</p> : null}
            {result?.failed.length ? (
               <details className="effects-errors" open>
                  <summary>Some effects could not be installed. Your failed selections are kept for retry.</summary>
                  <ul>{result.failed.map((failure, index) => <li key={index}>{failure.name}: {failure.reason}</li>)}</ul>
               </details>
            ) : null}
         </section>
      </div>
   );
}

function SelectionCheckbox({
   label,
   ariaLabel,
   state,
   onChange,
}: {
   label: React.ReactNode;
   ariaLabel?: string;
   state: "all" | "some" | "none";
   onChange: (checked: boolean) => void;
}) {
   const ref = useRef<HTMLInputElement>(null);
   useEffect(() => { if (ref.current) ref.current.indeterminate = state === "some"; }, [state]);
   return (
      <label className="effects-check">
         <input
            ref={ref}
            type="checkbox"
            checked={state === "all"}
            aria-label={ariaLabel}
            aria-checked={state === "some" ? "mixed" : state === "all"}
            onChange={(event) => onChange(event.target.checked)}
         />
         <span>{label}</span>
      </label>
   );
}

function Collection({ group, matches, query, selected, installed, choose, openLink }: {
   group: EffectGroup;
   matches: FxEntry[];
   query: string;
   selected: Set<string>;
   installed: Set<string>;
   choose: (entries: FxEntry[], checked: boolean) => void;
   openLink: (url: string) => void;
}) {
   const [expanded, setExpanded] = useState(false);
   const [limit, setLimit] = useState(60);
   useEffect(() => setLimit(60), [query]);
   const count = group.effects.filter((entry) => selected.has(effectKey(entry))).length;
   const open = !!query || expanded;
   const slashIndex = group.id.indexOf("/");
   const owner = slashIndex > 0 ? group.id.slice(0, slashIndex) : "";
   const repo = slashIndex > 0 ? group.id.slice(slashIndex + 1) : group.id;
   const totalText = `${group.effects.length.toLocaleString()} ${group.effects.length === 1 ? "effect" : "effects"}`;
   return (
      <section className="fx-collection" aria-label={`${group.id} collection`}>
         <div className="fx-collection__row">
            <SelectionCheckbox
               ariaLabel={`Select ${group.id}`}
               label={
                  owner !== "" ? (
                     <>
                        <span className="fx-collection__owner">{owner}/</span>
                        <span className="fx-collection__repo">{repo}</span>
                     </>
                  ) : (
                     <span className="fx-collection__repo">{repo}</span>
                  )
               }
               state={selectionState(selected, group.effects)}
               onChange={(checked) => choose(group.effects, checked)}
            />
            <span className="fx-collection__meta">
               <span>{query ? `${matches.length.toLocaleString()} matching · ` : ""}{totalText}</span>
               {count > 0 ? <span className="fx-collection__selected">· {count.toLocaleString()} selected</span> : null}
            </span>
            <button type="button" className="icon-button icon-button--small" title={`Open ${group.id} on GitHub`} aria-label={`Open ${group.id} on GitHub`} onClick={() => openLink(group.url)}>
               <RiExternalLinkLine size={14} aria-hidden="true" />
            </button>
            <button
               className="fx-collection__browse"
               type="button"
               aria-expanded={open}
               onClick={() => setExpanded(!expanded)}
               disabled={!!query}
            >
               <span>{open ? "Hide" : "Browse"}</span>
               <RiArrowDownSLine size={14} aria-hidden="true" />
            </button>
         </div>
         {open ? <div className="fx-collection__list">
            {matches.slice(0, limit).map((entry) => (
               <div className="fx-row" key={effectKey(entry)}>
                  <SelectionCheckbox label={entry.name} state={selected.has(effectKey(entry)) ? "all" : "none"} onChange={(checked) => choose([entry], checked)} />
                  {installed.has(effectPath(entry)) ? <span className="pill pill--good"><RiCheckLine size={10} aria-hidden="true" /> Installed</span> : null}
                  <button type="button" className="icon-button icon-button--small" aria-label={`Open ${entry.name} source on GitHub`} onClick={() => openLink(entry.github_url)}>
                     <RiExternalLinkLine size={13} aria-hidden="true" />
                  </button>
               </div>
            ))}
            {matches.length > limit ? <button type="button" className="fx-show-more" onClick={() => setLimit((previous) => previous + 60)}>Show more ({(matches.length - limit).toLocaleString()} remaining)</button> : null}
         </div> : null}
      </section>
   );
}
