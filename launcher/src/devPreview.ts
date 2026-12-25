import { emit } from "@tauri-apps/api/event";
import { mockIPC, mockWindows } from "@tauri-apps/api/mocks";

import type { CaptureEntry, CustomAssetKind, CustomizationStatus, DlssStatus, KitStatus, OffsetsStatus, RobloxAccount, RobloxStatus, SessionStatus, Settings, ShaderToInstall, Stage } from "./api";
import { effectPath } from "./effects";
import type { Game, GamesFeed } from "./games";

const KIT: KitStatus = {
   dir: "C:\\Users\\player\\PrismShade",
   overlayName: "overlay.exe",
   nvidia: false,
   injector: true,
   overlay: true,
   addonFile: true,
   engine: true,
   addon: "loaded",
   logsDir: "C:\\Users\\player\\PrismShade\\logs",
};

const NO_KIT: KitStatus = { ...KIT, dir: null, injector: false, overlay: false, addonFile: false, engine: false, addon: "unknown", logsDir: null };

let offsets: OffsetsStatus = {
   installed: "4f25c703-9368000",
   cached: "4f25c703-9368000",
   outdated: false,
   canUpdate: true,
};

const ROBLOX: RobloxStatus = {
   install: {
      client: "C:\\Users\\player\\AppData\\Local\\Roblox\\Versions\\version-5f2a\\RobloxPlayerBeta.exe",
      launchers: [
         { name: "Bloxstrap", found: false },
         { name: "Fishstrap", found: true },
         { name: "Froststrap", found: false },
         { name: "Voidstrap", found: false },
      ],
   },
   running: [],
};

const b = "https://tr.rbxcdn.com/180DAY-";
const PREVIEW_GAMES: Game[] = [
   { placeId: 127888232241302, universeId: 10774764208, name: "Anime Pixel Legends", creator: "FairsGames", playing: 1074161, rating: 93, thumbnail: `${b}20ed1e0d199285a9c1c432c94aefd72f/512/512/Image/Png/noFilter`, banner: `${b}77fbc13317bffbd53bca574d6e0ad42f/768/432/Image/Png/noFilter`, sort: "top-playing-now" },
   { placeId: 4924922222, universeId: 1686885941, name: "Brookhaven RP", creator: "Brookhaven by Voldex", playing: 549162, rating: 86, thumbnail: `${b}a72f8b3d58584246a52a6d75a6e1649d/512/512/Image/Png/noFilter`, banner: `${b}0e18b6e13b7362ff27e0fdb9f70cd516/768/432/Image/Png/noFilter`, sort: "top-playing-now" },
   { placeId: 107778070777162, universeId: 10563114921, name: "Steal An Egg", creator: "and Collect Rare Pets", playing: 428396, rating: 91, thumbnail: `${b}2f955d3cab2c635ab878eaa00c2fbfbb/512/512/Image/Png/noFilter`, banner: `${b}875b2a6dc156ce6dd64eb637e73238ce/768/432/Image/Png/noFilter`, sort: "top-playing-now" },
   { placeId: 142823291, universeId: 66654135, name: "Murder Mystery 2", creator: "Nikilis", playing: 396801, rating: 91, thumbnail: `${b}3ac5af325970a745b0156a5358174169/512/512/Image/Png/noFilter`, banner: `${b}fe7335c3ad752e84323cd81ae38de69a/768/432/Image/Png/noFilter`, sort: "top-playing-now" },
   { placeId: 2753915549, universeId: 994732206, name: "Blox Fruits", creator: "Gamer Robot Inc", playing: 354750, rating: 92, thumbnail: `${b}8c9483d381a2da30608e6b1bce490bef/512/512/Image/Png/noFilter`, banner: `${b}77b3430ced16006f6da18d6a77b95ea0/768/432/Image/Png/noFilter`, sort: "top-playing-now" },
   { placeId: 79546208627805, universeId: 7326934954, name: "99 Nights in the Forest", creator: "Grandma's Favourite Games", playing: 270333, rating: 91, thumbnail: `${b}19e3aaa1ae731446d75fee81a6a987fb/512/512/Image/Png/noFilter`, banner: `${b}ee923b1e9ac5564624ee9c484006166c/768/432/Image/Png/noFilter`, sort: "top-playing-now" },
   { placeId: 920587237, universeId: 383310974, name: "Adopt Me!", creator: "Uplift Games", playing: 244156, rating: 86, thumbnail: `${b}6cf4d2fa5ff7932a80d7af7550e93258/512/512/Image/Png/noFilter`, banner: `${b}fe96cd9097f5915f9678c706023ac002/768/432/Image/Png/noFilter`, sort: "top-playing-now" },
   { placeId: 17625359962, universeId: 6035872082, name: "RIVALS", creator: "Nosniy Games", playing: 219984, rating: 94, thumbnail: `${b}d7e4ba905578502a60dd492fa0929186/512/512/Image/Png/noFilter`, banner: `${b}85b58ec5987844cb7dd03d90a77a756c/768/432/Image/Png/noFilter`, sort: "top-playing-now" },
   { placeId: 111608858745844, universeId: 10779859122, name: "Thrift Off!", creator: "Thrift Alchemy", playing: 90639, rating: 94, thumbnail: `${b}34b487725100fee75319d16372b3487a/512/512/Image/Png/noFilter`, banner: `${b}e1d441f63dce8401b08ec7f0f21970b5/768/432/Image/Png/noFilter`, sort: "top-trending" },
   { placeId: 127962920034579, universeId: 10781882949, name: "THE BLEAK", creator: "Sime Interactive", playing: 65151, rating: 92, thumbnail: `${b}540072d3b786e1715d3477a131bebd5d/512/512/Image/Png/noFilter`, banner: `${b}90249bbc16746169bd361fd1d2924e53/768/432/Image/Png/noFilter`, sort: "top-trending" },
   { placeId: 128516664027669, universeId: 10775691788, name: "Throw An Egg Into Space", creator: "Port Studioz", playing: 78083, rating: 96, thumbnail: `${b}d94eb88850bc3ee16122ab4cee4457a7/512/512/Image/Png/noFilter`, banner: `${b}27abc9b5312dd3548cb4789b22d71b0e/768/432/Image/Png/noFilter`, sort: "top-trending" },
   { placeId: 115294138309655, universeId: 10779440287, name: "GOOF [HORROR]", creator: "Idealistic Studios", playing: 50120, rating: 90, thumbnail: `${b}599d5f52c9b7326262606277047200a6/512/512/Image/Png/noFilter`, banner: `${b}3bac02467a25f8e9816b2cb082b3880b/768/432/Image/Png/noFilter`, sort: "top-trending" },
   { placeId: 92528719214375, universeId: 10780320827, name: "Ragdoll Prison (MULTIPLAYER)", creator: "Ragdoll Prison Game", playing: 52188, rating: 63, thumbnail: `${b}ee351327b06e1ae20d0e0b26a13d5458/512/512/Image/Png/noFilter`, banner: `${b}b1efdf6398b4c742ad7db442982b700f/768/432/Image/Png/noFilter`, sort: "top-trending" },
   { placeId: 117141287453995, universeId: 10778937218, name: "Crash Down a Hill", creator: "ur so cool bro ur so cool xd", playing: 47633, rating: 76, thumbnail: `${b}27fdcda48b45df7f48e68dd6c03a702d/512/512/Image/Png/noFilter`, banner: `${b}d930622853e1f33185bba49af24ae0cf/768/432/Image/Png/noFilter`, sort: "top-trending" },
   { placeId: 123104944483519, universeId: 10773898062, name: "DON'T TRUST YOUR FRIENDS [SKINWALKER]", creator: "KAJA Survivals", playing: 64713, rating: 86, thumbnail: `${b}c9cd20062c9611e961d95b125741402c/512/512/Image/Png/noFilter`, banner: `${b}a49195f5253a59ee7952d3169a200e72/768/432/Image/Png/noFilter`, sort: "top-trending" },
   { placeId: 132831063119847, universeId: 10781957975, name: "[REPORT CARDS] Be a teacher!", creator: "Vast Studios!", playing: 36162, rating: 85, thumbnail: `${b}5bad3855be915b01747ed3040df4ddb1/512/512/Image/Png/noFilter`, banner: `${b}67d12669bd35941b65d1aa54ff4bb698/768/432/Image/Png/noFilter`, sort: "top-trending" },
];

const trendingGames = PREVIEW_GAMES.filter((game) => game.sort === "top-trending");
const popularGames = PREVIEW_GAMES.filter((game) => game.sort === "top-playing-now");

const PREVIEW_AVATAR =
   "data:image/svg+xml;charset=utf-8," +
   encodeURIComponent(
      '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64"><rect width="64" height="64" rx="32" fill="#1c46a6"/><circle cx="32" cy="25" r="12" fill="#cfe0ff"/><path d="M12 60c2-13 10-19 20-19s18 6 20 19" fill="#cfe0ff"/></svg>',
   );

const CURSOR_PREVIEW =
   "data:image/svg+xml;charset=utf-8," +
   encodeURIComponent(
      '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64"><path d="M14 8l32 24-15 2 9 18-7 3-9-18-10 11z" fill="#f1f3f8" stroke="#090a0d" stroke-width="3" stroke-linejoin="round"/></svg>',
   );

const WHEEL_PREVIEW =
   "data:image/svg+xml;charset=utf-8," +
   encodeURIComponent(
      '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 96 96"><circle cx="48" cy="48" r="42" fill="#121722" stroke="#ff858e" stroke-width="5"/><circle cx="48" cy="48" r="17" fill="#0b0e15" stroke="#ff858e" stroke-width="3"/><path d="M48 6v24M48 66v24M6 48h24M66 48h24M18 18l17 17M61 61l17 17M78 18L61 35M35 61L18 78" stroke="#ff858e" stroke-width="3" opacity=".65"/></svg>',
   );

const PREVIEW_ACCOUNT: RobloxAccount = {
   userId: 26036,
   username: "KaiPlays",
   displayName: "Kai",
   avatarUrl: PREVIEW_AVATAR,
};

// Recently played list as the player-log history would return it (newest first).
const nowSeconds = Math.floor(Date.now() / 1000);
const previewPlayed = (): Game[] =>
   [PREVIEW_GAMES[1], PREVIEW_GAMES[4], PREVIEW_GAMES[3], PREVIEW_GAMES[8], PREVIEW_GAMES[11], PREVIEW_GAMES[6]].map((game, index) => ({
      ...game,
      sort: "recent",
      lastPlayed: nowSeconds - [2 * 3600, 5 * 3600, 26 * 3600, 2 * 86400, 4 * 86400, 8 * 86400][index],
   }));

const FEED: GamesFeed = {
   source: "live",
   featured: trendingGames[0],
   rows: [
      { id: "top-playing-now", title: "Popular now", games: popularGames },
      { id: "top-trending", title: "Trending this week", games: trendingGames },
      {
         id: "up-and-coming",
         title: "Up and coming",
         games: [PREVIEW_GAMES[8], PREVIEW_GAMES[1], PREVIEW_GAMES[2], PREVIEW_GAMES[10], PREVIEW_GAMES[13]],
      },
   ],
};

const CAPTURES: CaptureEntry[] = [
   { preset: "Cinematic.ini", fps: 60, name: "take-20261222-183412", path: "C:\\Users\\player\\Videos\\PrismShade Captures\\take-20261222-183412", bytes: 184_320_000, frames: 1440, hasVideo: true, complete: true, renderedPath: "C:\\Users\\player\\Videos\\PrismShade Captures\\take-20261222-183412\\rendered.mp4" },
   { preset: "PrismShadePreset.ini", fps: 60, name: "take-20261221-210944", path: "C:\\Users\\player\\Videos\\PrismShade Captures\\take-20261221-210944", bytes: 98_500_000, frames: 720, hasVideo: true, complete: true, renderedPath: null },
   { preset: null, fps: 30, name: "take-20261220-164905", path: "C:\\Users\\player\\Videos\\PrismShade Captures\\take-20261220-164905", bytes: 42_180_000, frames: 390, hasVideo: true, complete: false, renderedPath: null },
];

const DLSS: DlssStatus = {
   dir: "C:\\Users\\player\\AppData\\Local\\PrismShade\\dlss5",
   gpuName: "NVIDIA GeForce RTX 4070",
   gpuVendor: "NVIDIA",
   series50: false,
   compatible: true,
   supportLevel: "dlss",
   warning: null,
   feederDownloaded: true,
   feederVersion: "2.0.0",
   neuralDownloaded: false,
   runtimes: [
      { name: "nvngx_dlss.dll", present: true, detail: "Present" },
      { name: "nvngx_dlssnr.dll", present: false, detail: "Missing" },
   ],
   installed: false,
   enabled: false,
   missing: ["nvngx_dlssnr.dll"],
};

const DEFAULTS: Settings = {
   onboarded: true,
   theme: "charcoal",
   accent: "christmas",
   animatedBackground: true,
   animations: "full",
   quality: "high",
   outputScale: "off",
   captureFps: "thirty",
   frameGeneration: false,
   frameGenerationBackend: "auto",
   snow: true,
   kitDir: KIT.dir,
   startWatcherWithApp: false,
   autoLaunchRoblox: false,
   closeRobloxWithApp: false,
   robloxTarget: null,
   recentGames: [
      { placeId: 4924922222, name: "Brookhaven RP" },
      { placeId: 142823291, name: "Murder Mystery 2" },
   ],
   settingsRevision: 2,
};

const LOG = [
   "BUILD 2026-10-13-window-capture process=20616",
   "LOGS C:\\Users\\player\\PrismShade\\logs",
   "MODE injection, depth and color",
   "STATUS Waiting for Roblox",
   "TARGET selected pid=26036 creation=134360466966255122 mode=window-capture",
   "STATUS Preparing window capture target=26036 creation=134360466966255122",
   "CAPTURE started cursor=excluded border=declined size=1920x1080 client=1920x1057",
   "STATUS Open overlay.exe target=26036",
];

const OVERLAY_LOG = [
   "START mode=game target=26036",
   "START backend=d3d11 frame-queue=1",
   "TARGET pid=26036",
   "CAPTURE mode=supported=1",
   "CAPTURE started backend=wgc",
   "PASSES 430/s",
   "DEPTH status=7 reason=Scene depth available frame=5424 size=1920x1080",
   "FRAME t=5657ms client=1920x1080 present=264.0fps capture=140.0fps",
];

function messageFor(stage: Stage): string | null {
   const messages: Partial<Record<Stage, string>> = {
      waitingForRoblox: "Waiting for Roblox",
      readyForOverlay: "Open overlay.exe target=26036",
      rendering: "Rendering target=26036 renderer=9120 code=0",
      failed: "Failed: window capture reservation target=26036 code=5",
      hidden: "Hidden: game inactive or minimized target=26036",
   };

   return messages[stage] ?? null;
}

// Scenes for the browser preview, where there is no real kit or Roblox to read.
export function installPreview(scene: string): void {
   mockWindows("main");

   let settings: Settings = { ...DEFAULTS, recentGames: DEFAULTS.recentGames.map((game) => ({ ...game })) };
   let kit: KitStatus = KIT;
   let stage: Stage = "idle";
   let injector = false;
   let overlay = false;
   let roblox: RobloxStatus = ROBLOX;
   let captures: CaptureEntry[] = CAPTURES.map((entry) => ({ ...entry }));
   let dlss: DlssStatus = { ...DLSS, runtimes: DLSS.runtimes.map((file) => ({ ...file })), missing: [...DLSS.missing] };
   const params = new URLSearchParams(window.location.search);
   offsets = { ...offsets, outdated: params.has("outdated") };
   let account: RobloxAccount | null = params.has("unlinked") ? null : PREVIEW_ACCOUNT;
   let played: Game[] = previewPlayed();
   const installedEffects = new Set<string>();
   let failNextEffect = params.has("effectsFailure");
   const customEmpty = (targets: number) => ({
      fileName: null,
      preview: null,
      active: false,
      applied: false,
      appliedFiles: 0,
      targetFiles: targets,
      versions: 2,
   });
   let customization: CustomizationStatus = {
      cursor: customEmpty(48),
      emote: customEmpty(18),
      font: customEmpty(142),
      versions: 2,
   };

   if (scene === "setup") {
      kit = NO_KIT;
      settings = { ...settings, kitDir: null };
   } else if (scene === "singleexe") {
      settings = { ...settings, onboarded: false };
   } else if (scene === "onboarding") {
      kit = NO_KIT;
      settings = { ...settings, kitDir: null, onboarded: false };
   } else if (scene === "limited") {
      kit = { ...KIT, addon: "limitedBuild" };
   } else if (scene === "noengine") {
      kit = { ...KIT, engine: false, addon: "unknown" };
   } else if (scene === "waiting") {
      injector = true;
      stage = "waitingForRoblox";
   } else if (scene === "ready") {
      injector = true;
      stage = "readyForOverlay";
      roblox = { ...ROBLOX, running: [26036] };
   } else if (scene === "rendering") {
      injector = true;
      overlay = true;
      stage = "rendering";
      roblox = { ...ROBLOX, running: [26036] };
   } else if (scene === "failed") {
      injector = true;
      stage = "failed";
   }

   mockIPC(
      (command, payload) => {
         switch (command) {
            case "roblox_account":
               return account;
            case "sign_in_roblox":
               return new Promise((resolve) => {
                  window.setTimeout(() => {
                     account = PREVIEW_ACCOUNT;
                     resolve(PREVIEW_ACCOUNT);
                  }, 650);
               });
            case "sign_out_roblox":
               account = null;
               return null;
            case "played_games":
               return { games: played };
            case "games_feed": {
               const args = payload as { force?: boolean } | undefined;
               return args?.force ? { ...FEED, source: "live" } : FEED;
            }
            case "play_game": {
               const args = payload as { placeId: number; name: string };
               settings = {
                  ...settings,
                  recentGames: [
                     { placeId: args.placeId, name: args.name },
                     ...settings.recentGames.filter((game) => game.placeId !== args.placeId),
                  ].slice(0, 8),
               };
               const known = PREVIEW_GAMES.find((game) => game.placeId === args.placeId);
               const playedEntry: Game = {
                  ...(known ?? {
                     placeId: args.placeId,
                     universeId: 0,
                     name: args.name,
                     creator: "Roblox",
                     playing: null,
                     rating: null,
                     thumbnail: null,
                     sort: "recent",
                  }),
                  sort: "recent",
                  lastPlayed: Math.floor(Date.now() / 1000),
               };
               played = [playedEntry, ...played.filter((game) => game.placeId !== args.placeId)].slice(0, 12);
               injector = true;
               stage = "readyForOverlay";
               roblox = { ...ROBLOX, running: [26036] };
               return null;
            }
            case "open_url":
               return null;
            case "shader_state":
               return [...installedEffects];
            case "preset_status":
               return kit.dir === null
                  ? { name: null, techniques: [] }
                  : { name: "PrismShadePreset", techniques: ["Blooming_HDR", "MXAO", "SSR", "RimLight", "HDR_Saturation", "HDR"] };
            case "customization_status":
               return customization;
            case "set_custom_asset": {
               const kind = (payload as { kind: CustomAssetKind }).kind;
               const preset: Record<CustomAssetKind, { fileName: string; preview: string | null }> = {
                  cursor: { fileName: "my-cursor.png", preview: CURSOR_PREVIEW },
                  emote: { fileName: "my-wheel.png", preview: WHEEL_PREVIEW },
                  font: { fileName: "MyFont.ttf", preview: null },
               };
               const current = customization[kind];
               customization = {
                  ...customization,
                  [kind]: {
                     ...current,
                     ...preset[kind],
                     active: true,
                     applied: true,
                     appliedFiles: current.targetFiles,
                  },
               };
               return customization;
            }
            case "clear_custom_asset": {
               const kind = (payload as { kind: CustomAssetKind }).kind;
               customization = {
                  ...customization,
                  [kind]: { ...customization[kind], fileName: null, preview: null, active: false, applied: false, appliedFiles: 0 },
               };
               return customization;
            }
            case "apply_customizations": {
               const apply = (asset: CustomizationStatus["cursor"]) =>
                  asset.active ? { ...asset, applied: true, appliedFiles: asset.targetFiles } : asset;
               customization = {
                  ...customization,
                  cursor: apply(customization.cursor),
                  emote: apply(customization.emote),
                  font: apply(customization.font),
               };
               return customization;
            }
            case "install_shaders": {
               const entries = (payload as { toInstall: ShaderToInstall[] }).toInstall;
               const first = entries[0];
               const failed = failNextEffect && first ? [{ name: first.name, reason: "Preview download failure" }] : [];
               const installed = entries.slice(failNextEffect && first ? 1 : 0).map((entry) => effectPath({ name: entry.name, github_url: entry.githubUrl }));
               installed.forEach((path) => installedEffects.add(path));
               failNextEffect = false;
               return { installed, failed };
            }
            case "app_info":
               return { version: "0.3.0", windows: true, kitBeside: "C:\\Users\\player\\PrismShade", bundledKit: scene === "singleexe" };
            case "account_name":
               return "Kai";
            case "roblox_targets":
               return [
                  { id: "C:/Users/player/AppData/Local/Bloxstrap/Bloxstrap.exe", label: "Bloxstrap", kind: "bootstrapper", detail: "Boots the version it manages" },
                  { id: "C:/Users/player/AppData/Local/Bloxstrap/Versions/version-abc/RobloxPlayerBeta.exe", label: "Bloxstrap abc123", kind: "client", detail: "Its own installed copy" },
                  { id: "C:/Users/player/AppData/Local/Roblox/Versions/version-def/RobloxPlayerBeta.exe", label: "Roblox def456", kind: "client", detail: "Official install" },
               ];
            case "get_settings":
               return settings;
            case "save_settings":
               settings = (payload as { settings: Settings }).settings;
               return settings;
            case "kit_status":
               return kit;
            case "set_kit_dir":
               kit = KIT;
               settings = { ...settings, kitDir: KIT.dir };
               return kit;
            case "roblox_status":
               return roblox;
            case "offsets_status":
               return offsets;
            case "update_offsets":
               return new Promise((resolve) => {
                  void emit("offsets-progress", "Roblox started, collecting offsets");
                  window.setTimeout(() => {
                     offsets = { ...offsets, outdated: false };
                     void emit("offsets-progress", "collected offsets");
                     resolve(offsets);
                  }, 1500);
               });
            case "session_status": {
               const status: SessionStatus = {
                  running: { injector, overlay, roblox: roblox.running },
                  reading: { stage: injector ? stage : "idle", message: injector ? messageFor(stage) : null },
               };

               return status;
            }
            case "depth_diagnosis":
               return {
                  state: "info",
                  code: "no_roblox",
                  title: "Roblox isn't running",
                  what: "Depth starts when Roblox opens and enters a 3D place.",
                  selfFix: "Press Start PrismShade on Home and join any 3D Roblox experience.",
                  report: null,
                  evidence: ["kit=C:\\Users\\player\\PrismShade"],
               };
            case "start_session":
               injector = true;
               stage = "waitingForRoblox";
               window.setTimeout(() => {
                  roblox = { ...ROBLOX, running: [26036] };
                  stage = "readyForOverlay";
               }, 2200);
               return true;
            case "open_overlay":
               overlay = true;
               stage = "rendering";
               return null;
            case "stop_session":
               injector = false;
               overlay = false;
               stage = "idle";
               roblox = ROBLOX;
               return 2;
            case "read_log":
               return LOG;
            case "read_overlay_log":
               return OVERLAY_LOG;
            case "open_place":
               return null;
            case "captures_list":
               return captures;
            case "capture_presets":
               return ["Cinematic.ini", "Clean.ini", "PrismShadePreset.ini"];
            case "capture_set_preset": {
               const args = payload as { path: string; preset: string };
               captures = captures.map((entry) => (entry.path === args.path ? { ...entry, preset: args.preset || null } : entry));
               return null;
            }
            case "capture_render": {
               const args = payload as { path: string; height: number };
               return `${args.path}\\rendered`;
            }
            case "capture_delete": {
               const args = payload as { path: string };
               captures = captures.filter((entry) => entry.path !== args.path);
               return null;
            }
            case "capture_open":
            case "capture_reveal":
               return null;
            case "dlss5_status":
               return dlss;
            case "dlss5_download":
               dlss = { ...dlss, feederDownloaded: true };
               return dlss;
            case "dlss5_download_neural":
               dlss = { ...dlss, neuralDownloaded: true, missing: dlss.missing.filter((name) => name !== "nvngx_dlssnr.dll") };
               return dlss;
            case "dlss5_download_runtimes":
               dlss = { ...dlss, runtimes: dlss.runtimes.map((file) => ({ ...file, present: true, detail: "Present" })), missing: [] };
               return dlss;
            case "dlss5_install":
               dlss = { ...dlss, installed: true, enabled: true };
               return dlss;
            case "dlss5_remove":
               dlss = { ...dlss, installed: false, enabled: false };
               return dlss;
            case "dlss5_set_enabled": {
               const args = payload as { enabled: boolean };
               dlss = { ...dlss, enabled: args.enabled };
               return dlss;
            }
            case "dlss5_add_files":
               dlss = { ...dlss, runtimes: dlss.runtimes.map((file) => ({ ...file, present: true, detail: "Present" })), missing: [] };
               return dlss;
            case "dlss5_open_folder":
               return null;
            case "plugin:dialog|open":
               return "C:\\Users\\player\\PrismShade";
            default:
               return null;
         }
      },
      { shouldMockEvents: true },
   );
}
