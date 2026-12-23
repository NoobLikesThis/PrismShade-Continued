import { RiCursorLine, RiEmotionLine, RiFontSize } from "@remixicon/react";
import { useEffect, useState } from "react";

import {
   applyCustomizations,
   chooseCustomAsset,
   clearCustomAsset,
   customizationStatus,
   setCustomAsset,
   type CustomAssetKind,
   type CustomAssetStatus,
   type CustomizationStatus,
} from "../api";

const ITEMS: readonly {
   kind: CustomAssetKind;
   title: string;
   description: string;
   chooseLabel: string;
   icon: React.ReactNode;
}[] = [
   {
      kind: "cursor",
      title: "Custom cursor",
      description:
         "Replaces Roblox’s pointer, hover and virtual-cursor textures in every installed version. Use a PNG with a transparent background, around 64×64 to 128×128.",
      chooseLabel: "Choose PNG…",
      icon: <RiCursorLine size={21} aria-hidden="true" />,
   },
   {
      kind: "emote",
      title: "Custom emote wheel",
      description:
         "Replaces the emote wheel background textures (small, large and ten-foot, including @2x and @3x). A square PNG works best — 256×256 or 512×512.",
      chooseLabel: "Choose PNG…",
      icon: <RiEmotionLine size={21} aria-hidden="true" />,
   },
   {
      kind: "font",
      title: "Custom font",
      description:
         "Replaces Roblox’s Latin UI and in-experience font files with your .ttf or .otf. Emoji and fallback script fonts are left alone.",
      chooseLabel: "Choose font…",
      icon: <RiFontSize size={21} aria-hidden="true" />,
   },
];

function versionWord(count: number): string {
   return count === 1 ? "version" : "versions";
}

function statusLine(asset: CustomAssetStatus | null): string {
   if (asset === null) return "Checking installed Roblox versions…";
   if (asset.targetFiles === 0) {
      return asset.active
         ? `${asset.fileName ?? "Custom file"} saved — no matching Roblox content files found yet.`
         : "No Roblox content files found yet. Install or open Roblox once, then reopen Settings.";
   }
   const installs = `${asset.targetFiles} file${asset.targetFiles === 1 ? "" : "s"} across ${asset.versions} installed ${versionWord(asset.versions)}`;
   if (!asset.active) return `Default Roblox files · ${installs}`;
   if (asset.applied) return `${asset.fileName ?? "Custom file"} · applied to ${installs}`;
   return `${asset.fileName ?? "Custom file"} · ${asset.appliedFiles} of ${asset.targetFiles} files applied`;
}

export function CustomAssets() {
   const [status, setStatus] = useState<CustomizationStatus | null>(null);
   const [busy, setBusy] = useState<CustomAssetKind | "apply" | null>(null);
   const [problem, setProblem] = useState<string | null>(null);
   const [fontReady, setFontReady] = useState(false);

   useEffect(() => {
      let active = true;
      void customizationStatus().then(
         (next) => {
            if (active) setStatus(next);
         },
         (failure) => {
            if (active) setProblem(String(failure));
         },
      );
      return () => {
         active = false;
      };
   }, []);

   const fontPreview = status?.font.preview ?? null;
   useEffect(() => {
      setFontReady(false);
      if (fontPreview === null) return;
      let cancelled = false;
      const face = new FontFace("PrismCustomFontPreview", `url(${fontPreview})`);
      void face.load().then(
         (loaded) => {
            if (cancelled) return;
            document.fonts.add(loaded);
            setFontReady(true);
         },
         () => undefined,
      );
      return () => {
         cancelled = true;
         document.fonts.delete(face);
      };
   }, [fontPreview]);

   async function choose(kind: CustomAssetKind) {
      if (busy !== null) return;
      setProblem(null);
      let path: string | null;
      try {
         path = await chooseCustomAsset(kind);
      } catch (failure) {
         setProblem(String(failure));
         return;
      }
      if (path === null) return;
      setBusy(kind);
      try {
         setStatus(await setCustomAsset(kind, path));
      } catch (failure) {
         setProblem(String(failure));
         setStatus(await customizationStatus().catch(() => null));
      } finally {
         setBusy(null);
      }
   }

   async function restore(kind: CustomAssetKind) {
      if (busy !== null) return;
      setProblem(null);
      setBusy(kind);
      try {
         setStatus(await clearCustomAsset(kind));
      } catch (failure) {
         setProblem(String(failure));
         setStatus(await customizationStatus().catch(() => null));
      } finally {
         setBusy(null);
      }
   }

   async function apply() {
      if (busy !== null) return;
      setProblem(null);
      setBusy("apply");
      try {
         setStatus(await applyCustomizations());
      } catch (failure) {
         setProblem(String(failure));
         setStatus(await customizationStatus().catch(() => null));
      } finally {
         setBusy(null);
      }
   }

   return (
      <section className="settings__section" aria-labelledby="custom-assets-heading">
         <h2 className="settings__heading" id="custom-assets-heading">
            In-game customisation
         </h2>
         <div className="settings__card">
            {ITEMS.map((item) => {
               const asset = status?.[item.kind] ?? null;
               const rowBusy = busy === item.kind;
               return (
                  <div className="setting-row custom-asset-row" key={item.kind}>
                     <div className="setting-row__label">
                        <h3 className="setting-row__title">{item.title}</h3>
                        <p className="setting-row__text">{item.description}</p>
                        <p className={`custom-asset__state${asset?.applied ? " is-applied" : asset?.active ? " is-pending" : ""}`}>
                           {statusLine(asset)}
                        </p>
                     </div>
                     <div className="setting-row__control custom-asset__control">
                        <div className={`custom-asset__preview custom-asset__preview--${item.kind}`} aria-hidden="true">
                           {asset?.preview !== null && asset?.preview !== undefined ? (
                              item.kind === "font" ? (
                                 <span
                                    className="custom-asset__font"
                                    style={fontReady ? { fontFamily: '"PrismCustomFontPreview", var(--font-display)' } : undefined}
                                 >
                                    Aa
                                 </span>
                              ) : (
                                 <img src={asset.preview} alt="" draggable={false} />
                              )
                           ) : (
                              item.icon
                           )}
                        </div>
                        <div className="custom-asset__actions">
                           {asset?.active && !asset.applied ? (
                              <button type="button" className="button button--small" disabled={busy !== null || asset.targetFiles === 0} onClick={() => void apply()}>
                                 {busy === "apply" ? <span className="spinner" aria-hidden="true" /> : null}
                                 Apply
                              </button>
                           ) : null}
                           <button
                              type="button"
                              className="button button--small"
                              disabled={busy !== null}
                              aria-busy={rowBusy || undefined}
                              onClick={() => void choose(item.kind)}
                           >
                              {rowBusy ? <span className="spinner" aria-hidden="true" /> : null}
                              {asset?.active ? "Replace…" : item.chooseLabel}
                           </button>
                           {asset?.active ? (
                              <button
                                 type="button"
                                 className="button button--ghost button--small"
                                 disabled={busy !== null}
                                 onClick={() => void restore(item.kind)}
                              >
                                 Restore default
                              </button>
                           ) : null}
                        </div>
                     </div>
                  </div>
               );
            })}
            {problem !== null ? (
               <p className="setting-row__problem" role="alert">
                  {problem}
               </p>
            ) : null}
         </div>
         <p className="custom-asset__note">
            Close and reopen Roblox after changing these files. Roblox updates replace its content folder; PrismShade reapplies your
            choices next time the launcher or a game starts. Restore default puts the original files back.
         </p>
      </section>
   );
}
