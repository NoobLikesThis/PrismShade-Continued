import { RiCheckLine, RiDownloadLine, RiExternalLinkLine, RiSearchLine, RiSparklingLine } from "@remixicon/react";
import { listen, type UnlistenFn } from "@tauri-apps/api/event";
import { useEffect, useMemo, useRef, useState } from "react";

import { installShaders, shaderState, type InstallResult } from "../api";
import { effectKey, effectPath, groupEffects, selectEffects, selectionState, uniqueEffects, type EffectGroup, type FxEntry } from "../effects";
import { CURATED_PACKS, packInstallStats, type CuratedPack } from "../packs";

export { effectKey, uniqueEffects } from "../effects";

export function Shaders({ kitDir }: { kitDir: string | null }) {
   const [catalog, setCatalog] = useState<FxEntry[]>([]);
   const [catalogError, setCatalogError] = useState("");
   const [query, setQuery] = useState("");
   const [selected, setSelected] = useState<Set<string>>(() => new Set());
   const [installed, setInstalled] = useState<Set<string>>(() => new Set());
   const [installing, setInstalling] = useState(false);
   const [progress, setProgress] = useState<{ message: string; value: number } | null>(null);
   const [result, setResult] = useState<InstallResult | null>(null);
   const [stateError, setStateError] = useState("");
   const installActive = useRef(false);

   useEffect(() => {
      let active = true;
      setInstalled(new Set());
      setSelected(new Set());
      setResult(null);
      setStateError("");
      if (kitDir) void shaderState()
         .then((names) => { if (active) setInstalled(new Set(names)); })
         .catch((error) => { if (active) setStateError(String(error)); });
      return () => { active = false; };
   }, [kitDir]);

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
   // An effect is an .fx *file name*, counted once. The catalog lists one entry per
   // (repository, file), so the same effect carried by three collections read as
   // three effects - and headers, includes and textures are not effects at all.
   const effectCount = useMemo(() => {
      const names = new Set<string>();
      for (const entry of catalog) {
         if (!entry.name.toLowerCase().endsWith(".fx")) continue;
         const file = entry.name.split("/").pop() ?? entry.name;
         names.add(file.toLowerCase());
      }
      return names.size;
   }, [catalog]);
   const q = query.trim().toLowerCase();
   const visibleGroups = useMemo(() => groups.map((group) => ({
      group,
      matches: group.id.toLowerCase().includes(q) ? group.effects : group.effects.filter((entry) => entry.name.toLowerCase().includes(q)),
   })).filter(({ matches }) => matches.length > 0), [groups, q]);
   const matches = visibleGroups.flatMap(({ matches }) => matches);

   function choose(entries: FxEntry[], checked: boolean) {
      setSelected((previous) => selectEffects(previous, entries, checked));
   }

   async function installEntries(picked: FxEntry[], label: string) {
      if (!kitDir || picked.length === 0 || installActive.current) return;
      installActive.current = true;
      setInstalling(true);
      setResult(null);
      setProgress({ message: `Preparing ${label}…`, value: 0.02 });
      let unlisten: UnlistenFn | undefined;
      try {
         unlisten = await listen<{ collection: string; index: number; total: number }>("shader-install-progress", ({ payload }) => {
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

   if (!kitDir) return (
      <div className="prefs effects-page">
         <h1 className="page-title">Find your look</h1>
         <div className="banner banner--bad">Choose the kit folder in Settings before installing effects.</div>
      </div>
   );

   return (
      <div className="prefs effects-page">
         <div className="page-head">
            <h1 className="page-title">Find your look</h1>
            <p className="page-meta">Pick a few effects, a whole collection, or everything.</p>
         </div>

         <section className="prefs__section effects-starter">
            <h2>Ready to use</h2>
            <p className="muted">These effects come with PrismShade. Press Home in game to try them.</p>
            <div className="starter-effects"><span>Color grading</span><span>Sharpen</span><span>Vignette</span></div>
         </section>

         <section className="prefs__section" aria-label="Quick shader packs">
            <div className="effects-heading">
               <h2>Quick packs</h2>
               <span className="muted">Curated for fast shader compilation</span>
            </div>
            <p className="muted">Install just the essentials in one click instead of hundreds of unused shaders.</p>
            <div className="pack-grid pack-grid--compact">
               {CURATED_PACKS.filter((pack) => pack.collections.length > 0).map((pack) => {
                  const stats = packInstallStats(catalog, installed, pack);
                  const allInstalled = stats.total > 0 && stats.missing.length === 0;
                  return (
                     <div key={pack.id} className={`pack-card pack-card--static${allInstalled ? " pack-card--done" : ""}`}>
                        <div className="pack-card__head">
                           <span className="pack-card__title">
                              {pack.id === "essentials" ? <RiSparklingLine size={15} aria-hidden="true" /> : null}
                              {pack.title}
                           </span>
                           {allInstalled ? (
                              <span className="pack-card__badge pack-card__badge--ok">
                                 <RiCheckLine size={12} aria-hidden="true" /> Installed
                              </span>
                           ) : pack.badge ? (
                              <span className="pack-card__badge">{pack.badge}</span>
                           ) : null}
                        </div>
                        <p className="pack-card__summary">{pack.summary}</p>
                        <div className="pack-card__tags">
                           {pack.highlights.map((tag) => <span key={tag}>{tag}</span>)}
                        </div>
                        <div className="pack-card__foot">
                           <span className="muted">{pack.compileHint}</span>
                           <button
                              type="button"
                              className={`button button--small${allInstalled ? "" : " button--primary"}`}
                              disabled={installing || allInstalled || stats.missing.length === 0}
                              onClick={() => void installPack(pack)}
                           >
                              {allInstalled ? (
                                 <><RiCheckLine size={13} aria-hidden="true" /> Ready</>
                              ) : (
                                 <><RiDownloadLine size={13} aria-hidden="true" /> Install {stats.missing.length} files</>
                              )}
                           </button>
                        </div>
                     </div>
                  );
               })}
            </div>
         </section>

         <section className="prefs__section" aria-label="Community effect collections">
            <div className="effects-heading">
               <h2>Explore collections</h2>
               <span className="muted">{effectCount.toLocaleString()} effects · {groups.length} collections</span>
            </div>
            <p className="muted">Grouped by their GitHub project. Downloaded effects keep their shared headers and textures. No separate ReShade setup.</p>
            <p className="effects-note">Licenses and compatibility vary by project. Scene depth comes from inside the client and is on for every session, so depth-reading effects such as ambient occlusion and reflections work as they were written.</p>

            <div className="search">
               <RiSearchLine size={16} aria-hidden="true" />
               <input type="search" placeholder="Search effects or collections" aria-label="Search community effects" value={query} onChange={(event) => setQuery(event.target.value)} />
            </div>
            <fieldset className="effects-selection" disabled={installing || catalog.length === 0}>
               <SelectionCheckbox label={`Select all ${effectCount.toLocaleString()} effects`} state={selectionState(selected, catalog)} onChange={(checked) => choose(catalog, checked)} />
               {q && matches.length > 0 ? <button className="button button--small" type="button" onClick={() => choose(matches, true)}>Select {matches.length.toLocaleString()} matches</button> : null}
               <button className="button button--small" type="button" disabled={selected.size === 0} onClick={() => setSelected(new Set())}>Clear selection</button>
            </fieldset>
            <p className="effects-selection-count" role="status">{selected.size.toLocaleString()} selected{q ? ` · ${matches.length.toLocaleString()} matching files` : ""}{selected.size > 200 ? " · Large selections compile much slower — Quick packs above are faster." : ""}</p>
            {catalogError ? <div className="banner banner--bad" role="alert">{catalogError}</div> : null}
            {stateError ? <div className="banner banner--bad" role="alert">Could not read installed effects: {stateError}</div> : null}
            {catalog.length === 0 && !catalogError ? <p className="muted" role="status">Loading collections…</p> : null}
            {catalog.length > 0 && visibleGroups.length === 0 ? <p className="muted">No effects or collections match this search.</p> : null}
            <fieldset className="effects-groups" disabled={installing}>
               {visibleGroups.map(({ group, matches }) => (
                  <Collection key={group.id} group={group} matches={matches} query={q} selected={selected} installed={installed} choose={choose} />
               ))}
            </fieldset>
         </section>

         <div className="effects-install">
            <button type="button" className="play" disabled={selected.size === 0 || installing} onClick={() => void install()}>
               {installing ? <span className="spinner" aria-hidden="true" /> : <RiDownloadLine size={18} aria-hidden="true" />}
               {installing ? `Installing ${selected.size.toLocaleString()} effects…` : selected.size ? `Install ${selected.size.toLocaleString()} effect${selected.size === 1 ? "" : "s"}` : "Select effects to install"}
            </button>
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
            {result ? <span role="status">{result.installed.length} installed{result.failed.length ? ` · ${result.failed.length} failed` : ""}</span> : null}
         </div>
         {result?.installed.length ? <p className="muted">In game, press Home and choose Reload effects to load the new files.</p> : null}
         {result?.failed.length ? (
            <details className="effects-errors" open>
               <summary>Some effects could not be installed. Your failed selections are kept for retry.</summary>
               <ul>{result.failed.map((failure, index) => <li key={index}>{failure.name}: {failure.reason}</li>)}</ul>
            </details>
         ) : null}
      </div>
   );
}

function SelectionCheckbox({ label, state, onChange }: { label: string; state: "all" | "some" | "none"; onChange: (checked: boolean) => void }) {
   const ref = useRef<HTMLInputElement>(null);
   useEffect(() => { if (ref.current) ref.current.indeterminate = state === "some"; }, [state]);
   return <label className="effects-check"><input ref={ref} type="checkbox" checked={state === "all"} aria-checked={state === "some" ? "mixed" : state === "all"} onChange={(event) => onChange(event.target.checked)} />{label}</label>;
}

function Collection({ group, matches, query, selected, installed, choose }: {
   group: EffectGroup;
   matches: FxEntry[];
   query: string;
   selected: Set<string>;
   installed: Set<string>;
   choose: (entries: FxEntry[], checked: boolean) => void;
}) {
   const [expanded, setExpanded] = useState(false);
   const [limit, setLimit] = useState(60);
   useEffect(() => setLimit(60), [query]);
   const count = group.effects.filter((entry) => selected.has(effectKey(entry))).length;
   const open = !!query || expanded;
   return (
      <section className="prefs__card effects-group" aria-label={`${group.id} collection`}>
         <div className="effects-group__heading">
            <SelectionCheckbox label={`Select collection ${group.id}`} state={selectionState(selected, group.effects)} onChange={(checked) => choose(group.effects, checked)} />
            <a href={group.url} target="_blank" rel="noreferrer" className="icon-button icon-button--small" aria-label={`Open ${group.id} on GitHub`}><RiExternalLinkLine size={15} aria-hidden="true" /></a>
         </div>
         <button className="effects-group__expand" type="button" aria-expanded={open} onClick={() => setExpanded(!expanded)} disabled={!!query}>
            <span>{query ? `${matches.length} matching · ` : ""}{group.effects.length} effects{count ? ` · ${count} selected` : ""}</span>
            <span>{open ? "Hide effects" : "Browse effects"}</span>
         </button>
         {open ? <div className="effects-group__list">
            {matches.slice(0, limit).map((entry) => (
               <div className="prefs__row effects-row" key={effectKey(entry)}>
                  <SelectionCheckbox label={entry.name} state={selected.has(effectKey(entry)) ? "all" : "none"} onChange={(checked) => choose([entry], checked)} />
                  {installed.has(effectPath(entry)) ? <span className="pill pill--good"><RiCheckLine size={10} aria-hidden="true" /> installed</span> : null}
                  <a href={entry.github_url} target="_blank" rel="noreferrer" className="icon-button icon-button--small" aria-label={`Open ${entry.name} source on GitHub`}><RiExternalLinkLine size={13} aria-hidden="true" /></a>
               </div>
            ))}
            {matches.length > limit ? <button type="button" className="effects-show-more" onClick={() => setLimit((previous) => previous + 60)}>Show more ({matches.length - limit} remaining)</button> : null}
         </div> : null}
      </section>
   );
}
