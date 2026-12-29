import { invoke } from "@tauri-apps/api/core";
import { listen, type UnlistenFn } from "@tauri-apps/api/event";
import { open } from "@tauri-apps/plugin-dialog";

import type { Game, GamesFeed, RecentGame } from "./games";

export type Theme = "charcoal" | "midnight" | "black" | "light";
export type Accent = "christmas" | "blue" | "violet" | "teal" | "rose" | "amber";
export type Animations = "full" | "reduced";
export type Quality = "high" | "balanced" | "low";
export type OutputScale = "off" | "p1080" | "p1440";
export type CaptureFps = "thirty" | "sixty" | "oneTwenty";
export type FrameGenBackend = "auto" | "dlss" | "fsr";
export interface Settings {
   onboarded: boolean;
   theme: Theme;
   accent: Accent;
   animatedBackground: boolean;
   snow: boolean;
   animations: Animations;
   quality: Quality;
   outputScale: OutputScale;
   captureFps: CaptureFps;
   frameGeneration: boolean;
   frameGenerationBackend: FrameGenBackend;
   kitDir: string | null;
   startWatcherWithApp: boolean;
   autoLaunchRoblox: boolean;
   closeRobloxWithApp: boolean;
   robloxTarget: string | null;
   recentGames: RecentGame[];
   settingsRevision: number;
}

export type AddonState = "unknown" | "loaded" | "limitedBuild" | "notLoaded";

export interface KitStatus {
   dir: string | null;
   overlayName: string | null;
   nvidia: boolean;
   injector: boolean;
   overlay: boolean;
   addonFile: boolean;
   engine: boolean;
   addon: AddonState;
   logsDir: string | null;
}

export type Stage =
   | "idle"
   | "waitingForRoblox"
   | "preparing"
   | "readyForOverlay"
   | "connecting"
   | "waitingForColor"
   | "hidden"
   | "rendering"
   | "needsFocus"
   | "stopping"
   | "failed";

export interface Running {
   injector: boolean;
   overlay: boolean;
   roblox: number[];
}

export interface Reading {
   stage: Stage;
   message: string | null;
}

export interface SessionStatus {
   running: Running;
   reading: Reading;
}

export interface Launcher {
   name: string;
   found: boolean;
}

export interface RobloxStatus {
   install: { client: string | null; launchers: Launcher[] };
   running: number[];
}

export interface OffsetsStatus {
   installed: string | null;
   cached: string | null;
   outdated: boolean;
   canUpdate: boolean;
}

export interface DepthDiagnosis {
   state: "ok" | "info" | "warning" | "error" | "idle";
   code: string;
   title: string;
   what: string;
   selfFix: string | null;
   report: string | null;
   evidence: string[];
}

export interface AppInfo {
   version: string;
   windows: boolean;
   kitBeside: string | null;
   bundledKit?: boolean;
}

export type Place = "kit" | "logs" | "shaders" | "presets";

export const SETTINGS_CHANGED = "prismshade:settings-changed";

export function appInfo(): Promise<AppInfo> {
   return invoke<AppInfo>("app_info");
}

export interface RobloxTarget {
   id: string;
   label: string;
   kind: "bootstrapper" | "client";
   detail: string;
}

// What can be booted: bootstrappers first, then the versions each one manages.
export function robloxTargets(): Promise<RobloxTarget[]> {
   return invoke<RobloxTarget[]>("roblox_targets");
}

// The Windows account name, shown in the hub greeting and account chip.
export function accountName(): Promise<string> {
   return invoke<string>("account_name");
}

export function getSettings(): Promise<Settings> {
   return invoke<Settings>("get_settings");
}

let saveSettingsSeq = 0;

// Returns what was stored, with a kit folder that no longer exists dropped, and tells the rest of the app.
export async function saveSettings(settings: Settings): Promise<Settings> {
   const seq = ++saveSettingsSeq;
   const stored = await invoke<Settings>("save_settings", { settings });

   if (seq === saveSettingsSeq) {
      window.dispatchEvent(new CustomEvent<Settings>(SETTINGS_CHANGED, { detail: stored }));
   }

   return stored;
}

export function kitStatus(): Promise<KitStatus> {
   return invoke<KitStatus>("kit_status");
}

export function setKitDir(path: string): Promise<KitStatus> {
   return invoke<KitStatus>("set_kit_dir", { path });
}

export function robloxStatus(): Promise<RobloxStatus> {
   return invoke<RobloxStatus>("roblox_status");
}

export function sessionStatus(): Promise<SessionStatus> {
   return invoke<SessionStatus>("session_status");
}

// Resolves false when the boot was held back because the offsets are out of date.
export function startSession(): Promise<boolean> {
   return invoke<boolean>("start_session");
}

export interface RobloxAccount {
   userId: number;
   username: string;
   displayName: string;
   avatarUrl: string | null;
}

// The linked Roblox profile (public name + avatar only), or null when not linked.
export function robloxAccount(): Promise<RobloxAccount | null> {
   return invoke<RobloxAccount | null>("roblox_account");
}

// Opens Roblox's own login page in a private, isolated window and resolves when the
// sign-in cookie confirms the account. Rejects on cancel/failure.
export function signInRoblox(): Promise<RobloxAccount> {
   return invoke<RobloxAccount>("sign_in_roblox");
}

export function signOutRoblox(): Promise<void> {
   return invoke<void>("sign_out_roblox");
}

export interface PlayedGames {
   games: Game[];
}

// Games that actually appear in this PC's Roblox player logs (confirmed joins), newest first.
export function playedGames(): Promise<PlayedGames> {
   return invoke<PlayedGames>("played_games");
}

// Real Roblox games: live explore feed, cached to disk, with offline picks as the last resort.
// force=true bypasses the in-memory and disk caches (the Refresh button).
export function gamesFeed(force = false): Promise<GamesFeed> {
   return invoke<GamesFeed>("games_feed", { force });
}

// Starts or reuses the PrismShade session, joins the place through Roblox's deep link and records it as recent.
export function playGame(placeId: number, name: string): Promise<void> {
   return invoke<void>("play_game", { placeId, name });
}

export function openUrl(url: string): Promise<void> {
   return invoke<void>("open_url", { url });
}

export interface CaptureEntry {
   preset: string | null;
   fps: number;
   name: string;
   path: string;
   bytes: number;
   frames: number;
   hasVideo: boolean;
   complete: boolean;
   renderedPath: string | null;
}

export function capturesList(): Promise<CaptureEntry[]> {
   return invoke<CaptureEntry[]>("captures_list");
}

export function capturePresets(): Promise<string[]> {
   return invoke<string[]>("capture_presets");
}

export function captureSetPreset(path: string, preset: string): Promise<void> {
   return invoke<void>("capture_set_preset", { path, preset });
}

// Renders the take again through the kit's renderer; height 0 keeps its size,
// interp 1..4 applies offline GPU optical-flow frame interpolation (1 = off).
export function captureRender(path: string, height: number, interp = 1): Promise<string> {
   return invoke<string>("capture_render", { path, height, interp });
}

export function captureOpen(path: string): Promise<void> {
   return invoke<void>("capture_open", { path });
}

export function captureReveal(path: string): Promise<void> {
   return invoke<void>("capture_reveal", { path });
}

export function captureDelete(path: string): Promise<void> {
   return invoke<void>("capture_delete", { path });
}

export function offsetsStatus(): Promise<OffsetsStatus> {
   return invoke<OffsetsStatus>("offsets_status");
}

export function updateOffsets(): Promise<OffsetsStatus> {
   return invoke<OffsetsStatus>("update_offsets");
}

// What the update is doing right now: booting a client, waiting for the depth
// host, or done.  Emitted by the Rust side as it works.
export function onOffsetsProgress(handler: (message: string) => void): Promise<UnlistenFn> {
   return listen<string>("offsets-progress", (event) => handler(event.payload));
}

export function openOverlay(): Promise<void> {
   return invoke("open_overlay");
}

export function stopSession(): Promise<number> {
   return invoke<number>("stop_session");
}

export function readLog(lines: number): Promise<string[]> {
   return invoke<string[]>("read_log", { lines });
}

export function readOverlayLog(lines: number): Promise<string[]> {
   return invoke<string[]>("read_overlay_log", { lines });
}

export function depthDiagnosis(): Promise<DepthDiagnosis> {
   return invoke<DepthDiagnosis>("depth_diagnosis");
}

export function openPlace(place: Place): Promise<void> {
   return invoke("open_place", { place });
}

export interface ShaderToInstall {
   name: string;
   githubUrl: string;
}

export interface FailedShader {
   name: string;
   reason: string;
}

export interface InstallResult {
   installed: string[];
   failed: FailedShader[];
}

export function installShaders(toInstall: ShaderToInstall[]): Promise<InstallResult> {
   return invoke<InstallResult>("install_shaders", { toInstall });
}

export function shaderState(): Promise<string[]> {
   return invoke<string[]>("shader_state");
}

export interface PresetStatus {
   name: string | null;
   techniques: string[];
}

// The active shader preset named by the kit's engine config, with its enabled techniques.
export function presetStatus(): Promise<PresetStatus> {
   return invoke<PresetStatus>("preset_status");
}

export type CustomAssetKind = "cursor" | "emote" | "font";

export interface CustomAssetStatus {
   fileName: string | null;
   preview: string | null;
   active: boolean;
   applied: boolean;
   appliedFiles: number;
   targetFiles: number;
   versions: number;
}

export interface CustomizationStatus {
   cursor: CustomAssetStatus;
   emote: CustomAssetStatus;
   font: CustomAssetStatus;
   versions: number;
}

// Custom Roblox cursor / emote wheel PNGs and font files, stored under
// %LOCALAPPDATA%\PrismShade\customization and applied to installed versions.
export function customizationStatus(): Promise<CustomizationStatus> {
   return invoke<CustomizationStatus>("customization_status");
}

export function setCustomAsset(kind: CustomAssetKind, path: string): Promise<CustomizationStatus> {
   return invoke<CustomizationStatus>("set_custom_asset", { kind, path });
}

export function clearCustomAsset(kind: CustomAssetKind): Promise<CustomizationStatus> {
   return invoke<CustomizationStatus>("clear_custom_asset", { kind });
}

export function applyCustomizations(): Promise<CustomizationStatus> {
   return invoke<CustomizationStatus>("apply_customizations");
}

export async function chooseCustomAsset(kind: CustomAssetKind): Promise<string | null> {
   const filters =
      kind === "font"
         ? [{ name: "Font (.ttf, .otf)", extensions: ["ttf", "otf"] }]
         : [{ name: "PNG image", extensions: ["png"] }];
   const title =
      kind === "cursor" ? "Choose a custom cursor PNG" : kind === "emote" ? "Choose a custom emote wheel PNG" : "Choose a custom font";
   const picked = await open({ title, multiple: false, filters });

   return typeof picked === "string" ? picked : null;
}

export interface DlssFile {
   name: string;
   present: boolean;
   detail: string;
}

export interface DlssStatus {
   dir: string;
   gpuName: string;
   gpuVendor: string;
   series50: boolean;
   compatible: boolean;
   supportLevel: "dlss5" | "dlss" | "amd" | "unsupported";
   warning: string | null;
   feederDownloaded: boolean;
   feederVersion: string;
   neuralDownloaded: boolean;
   runtimes: DlssFile[];
   installed: boolean;
   enabled: boolean;
   missing: string[];
}

export function dlss5Status(kitDir: string | null): Promise<DlssStatus> {
   return invoke<DlssStatus>("dlss5_status", { kitDir });
}

export function dlss5Download(kitDir: string | null): Promise<DlssStatus> {
   return invoke<DlssStatus>("dlss5_download", { kitDir });
}

export function dlss5DownloadNeural(kitDir: string | null): Promise<DlssStatus> {
   return invoke<DlssStatus>("dlss5_download_neural", { kitDir });
}

export function dlss5DownloadRuntimes(kitDir: string | null): Promise<DlssStatus> {
   return invoke<DlssStatus>("dlss5_download_runtimes", { kitDir });
}

export function dlss5AddFiles(paths: string[], kitDir: string | null): Promise<DlssStatus> {
   return invoke<DlssStatus>("dlss5_add_files", { paths, kitDir });
}

export function dlss5Install(kitDir: string): Promise<DlssStatus> {
   return invoke<DlssStatus>("dlss5_install", { kitDir });
}

export function dlss5Remove(kitDir: string): Promise<DlssStatus> {
   return invoke<DlssStatus>("dlss5_remove", { kitDir });
}

export function dlss5SetEnabled(kitDir: string, enabled: boolean): Promise<DlssStatus> {
   return invoke<DlssStatus>("dlss5_set_enabled", { kitDir, enabled });
}

export function dlss5OpenFolder(): Promise<void> {
   return invoke("dlss5_open_folder");
}

// The two NVIDIA runtimes are not redistributable; the person points at the copies
// they already have and PrismShade keeps them beside its own download.
export async function chooseRuntimeFiles(): Promise<string[]> {
   const picked = await open({
      title: "Choose nvngx_dlss.dll and nvngx_dlssnr.dll",
      multiple: true,
      filters: [{ name: "DLSS runtime", extensions: ["dll"] }],
   });

   if (typeof picked === "string") return [picked];
   return Array.isArray(picked) ? picked : [];
}

export async function chooseKitFolder(): Promise<string | null> {
   const picked = await open({ title: "Choose the PrismShade kit folder", directory: true, multiple: false });

   return typeof picked === "string" ? picked : null;
}
