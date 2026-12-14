import { emit } from "@tauri-apps/api/event";
import { mockIPC, mockWindows } from "@tauri-apps/api/mocks";

import type { KitStatus, OffsetsStatus, RobloxStatus, SessionStatus, Settings, ShaderToInstall, Stage } from "./api";
import { effectPath } from "./effects";

const KIT: KitStatus = {
   dir: "C:\\Users\\player\\PrismShade",
   overlayName: "overlay.exe",
   nvidia: false,
   injector: true,
   overlay: true,
   addonFile: true,
   reshade: true,
   addon: "loaded",
   logsDir: "C:\\Users\\player\\PrismShade\\logs",
};

const NO_KIT: KitStatus = { ...KIT, dir: null, injector: false, overlay: false, addonFile: false, reshade: false, addon: "unknown", logsDir: null };

let offsets: OffsetsStatus = {
   installed: "4f25c703-9368000",
   cached: "4f25c703-9368000",
   outdated: true,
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

const DEFAULTS: Settings = {
   onboarded: true,
   accent: "blue",
   animatedBackground: true,
   animations: "full",
   quality: "high",
   outputScale: "off",
   captureFps: "thirty",
   frameGeneration: false,
   snow: false,
   kitDir: KIT.dir,
   startWatcherWithApp: false,
   autoLaunchRoblox: false,
   closeRobloxWithApp: false,
   robloxTarget: null,
   settingsRevision: 0,
};

const LOG = [
   "BUILD 2026-10-13-window-capture process=20616",
   "LOGS C:\\Users\\player\\PrismShade\\logs",
   "MODE Window capture: one capture per Roblox session.",
   "STATUS Waiting for Roblox",
   "TARGET selected pid=26036 creation=134360466966255122 mode=window-capture",
   "STATUS Preparing window capture target=26036 creation=134360466966255122",
   "CAPTURE started cursor=excluded border=declined size=1920x1080 client=1920x1057",
   "STATUS Open overlay.exe target=26036",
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

   let settings: Settings = { ...DEFAULTS };
   let kit: KitStatus = KIT;
   let stage: Stage = "idle";
   let injector = false;
   let overlay = false;
   let roblox: RobloxStatus = ROBLOX;
   const installedEffects = new Set<string>();
   let failNextEffect = new URLSearchParams(window.location.search).has("effectsFailure");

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
   } else if (scene === "noreshade") {
      kit = { ...KIT, reshade: false, addon: "unknown" };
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
            case "shader_state":
               return [...installedEffects];
            case "install_shaders": {
               const entries = (payload as { toInstall: ShaderToInstall[] }).toInstall;
               const failed = failNextEffect ? [{ name: entries[0].name, reason: "Preview download failure" }] : [];
               const installed = entries.slice(failNextEffect ? 1 : 0).map((entry) => effectPath({ name: entry.name, github_url: entry.githubUrl }));
               installed.forEach((path) => installedEffects.add(path));
               failNextEffect = false;
               return { installed, failed };
            }
            case "app_info":
               return { version: "0.1.0", windows: true, kitBeside: "C:\\Users\\player\\PrismShade", bundledKit: scene === "singleexe" };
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
               void emit("offsets-progress", "Roblox started, collecting offsets");
               window.setTimeout(() => {
                  offsets = { ...offsets, outdated: false };
                  void emit("offsets-progress", "collected offsets");
               }, 1600);
               return offsets;
            case "session_status": {
               const status: SessionStatus = {
                  running: { injector, overlay, roblox: roblox.running },
                  reading: { stage: injector ? stage : "idle", message: injector ? messageFor(stage) : null },
               };

               return status;
            }
            case "start_session":
               injector = true;
               stage = "waitingForRoblox";
               window.setTimeout(() => {
                  roblox = { ...ROBLOX, running: [26036] };
                  stage = "readyForOverlay";
               }, 2200);
               return null;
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
            case "open_place":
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
