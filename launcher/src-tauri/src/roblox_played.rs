// Games played on this PC, read from Roblox's player logs. Roblox deletes its
// older logs, so what they showed is kept in a file and merged with every
// read. A visit counts once Roblox confirms the join (see roblox_activity), so
// a join that was cancelled or failed is not listed.

use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::{Mutex, OnceLock};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use serde_json::Value;

use crate::games;
use crate::roblox_activity::{ActivityChange, ActivityTracker, Game, PLAYER_LOG_MARKER};

const MAXIMUM_GAMES: usize = 50;
// The newest games the Play page shows, and the only ones looked up online.
const SHOWN_GAMES: usize = 12;

// Places looked up online at once, each waiting up to roblox_games' request limit.
const LOOKUPS_AT_ONCE: usize = 4;
// A place whose lookup failed is not looked up again for this long, so a stalled
// network delays the Play page once rather than on every visit to it.
const RETRY_LOOKUP_AFTER: Duration = Duration::from_secs(5 * 60);

const MAX_LOG_BYTES: u64 = 16 * 1024 * 1024;
const MAX_LOGS: usize = 40;
const CRASH_HANDLER_MARKER: &str = "CrashHandler";
const STUDIO_MARKER: &str = "Studio";

const RECENT_TTL: Duration = Duration::from_secs(5);
const META_BATCH: usize = 40;

// One read or write of the history file at a time. Nothing waits on the network
// while it is held.
static HISTORY_FILE: Mutex<()> = Mutex::new(());
// Places whose lookup failed, and when.
static FAILED_LOOKUPS: Mutex<Vec<(u64, Instant)>> = Mutex::new(Vec::new());
// The whole page answer, so rapid page switches do not rescan the logs.
static RECENT_CACHE: Mutex<Option<(Instant, RecentGames)>> = Mutex::new(None);
// Successful metadata (and thumbnails) per universe, kept across page loads.
static META_CACHE: OnceLock<Mutex<HashMap<u64, CachedMeta>>> = OnceLock::new();
// Parsed visits per player log, keyed by path and invalidated by size/mtime so
// an unchanged log is not read and parsed again on every refresh.
static LOG_CACHE: OnceLock<Mutex<HashMap<PathBuf, CachedLog>>> = OnceLock::new();

fn meta_cache() -> &'static Mutex<HashMap<u64, CachedMeta>> {
   META_CACHE.get_or_init(|| Mutex::new(HashMap::new()))
}

#[derive(Clone)]
struct CachedLog {
   len: u64,
   modified: Option<SystemTime>,
   visits: Vec<Visit>,
}

fn log_cache() -> &'static Mutex<HashMap<PathBuf, CachedLog>> {
   LOG_CACHE.get_or_init(|| Mutex::new(HashMap::new()))
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct HistoryGame {
   #[serde(default)]
   pub universe_id: Option<u64>,
   // The place and server of the latest visit.
   pub place_id: u64,
   pub job_id: String,
   // Seconds since 1970 at the log line that confirmed the join.
   pub last_played: u64,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct History {
   // Newest first, one entry per game.
   #[serde(default)]
   pub games: Vec<HistoryGame>,
}

#[derive(Serialize, Clone, Debug, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct PlayedGame {
   pub place_id: u64,
   pub universe_id: u64,
   pub name: String,
   pub creator: String,
   pub playing: Option<u64>,
   pub rating: Option<f64>,
   pub thumbnail: Option<String>,
   pub sort: String,
   pub last_played: u64,
}

#[derive(Serialize, Clone, Debug, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct RecentGames {
   pub games: Vec<PlayedGame>,
}

#[derive(Clone, Debug, PartialEq)]
pub struct CachedMeta {
   pub name: String,
   pub creator: String,
   pub root_place_id: Option<u64>,
   pub playing: Option<u64>,
   pub rating: Option<f64>,
   pub thumbnail: Option<String>,
}

#[derive(Clone, Debug, PartialEq)]
struct Visit {
   game: Game,
   at: u64,
}

impl History {
   fn add(&mut self, visit: Visit) {
      let Visit { game, at } = visit;

      if game.place_id == 0 {
         return;
      }

      if let Some(played) = self.games.iter_mut().find(|played| is_same_game(played, &game)) {
         if played.last_played > at {
            played.universe_id = played.universe_id.or(game.universe_id);
         } else {
            played.universe_id = game.universe_id.or(played.universe_id);
            played.place_id = game.place_id;
            played.job_id = game.job_id;
            played.last_played = at;
         }
      } else {
         self.games.push(HistoryGame {
            universe_id: game.universe_id,
            place_id: game.place_id,
            job_id: game.job_id,
            last_played: at,
         });
      }

      self.tidy();
   }

   // The shown places whose log named no game.
   fn places_without_universe(&self) -> Vec<u64> {
      self.games
         .iter()
         .take(SHOWN_GAMES)
         .filter(|played| played.universe_id.is_none())
         .map(|played| played.place_id)
         .filter(|place_id| *place_id > 0)
         .collect()
   }

   // Looks up the game of places whose log named none, which happens after a
   // teleport, and merges them into the game they belong to.
   fn find_universes(&mut self, universe_of_place: impl Fn(u64) -> Option<u64>) {
      for played in self.games.iter_mut().take(SHOWN_GAMES) {
         if played.universe_id.is_none() {
            played.universe_id = universe_of_place(played.place_id).filter(|universe| *universe > 0);
         }
      }

      self.tidy();
   }

   fn tidy(&mut self) {
      let mut seen = Vec::new();

      self.games.sort_by(|a, b| b.last_played.cmp(&a.last_played));
      self.games.retain(|played| {
         let key = (played.universe_id, played.universe_id.is_none().then_some(played.place_id));
         let is_first = !seen.contains(&key);

         seen.push(key);
         is_first
      });
      self.games.truncate(MAXIMUM_GAMES);
   }
}

// Places of one game share its universe; without a universe only the place
// can tell games apart.
fn is_same_game(played: &HistoryGame, game: &Game) -> bool {
   match (played.universe_id, game.universe_id) {
      (Some(known), Some(visited)) => known == visited,
      _ => played.place_id == game.place_id,
   }
}

fn played_game(entry: HistoryGame, meta: Option<&CachedMeta>) -> PlayedGame {
   let place_id = meta
      .and_then(|meta| meta.root_place_id)
      .filter(|place_id| *place_id > 0)
      .unwrap_or(entry.place_id);
   let name = meta
      .map(|meta| meta.name.trim())
      .filter(|name| !name.is_empty())
      .unwrap_or("Roblox game");
   let creator = meta
      .map(|meta| meta.creator.trim())
      .filter(|creator| !creator.is_empty())
      .unwrap_or("Roblox");

   PlayedGame {
      place_id,
      universe_id: entry.universe_id.filter(|universe| *universe > 0).unwrap_or(0),
      name: name.to_string(),
      creator: creator.to_string(),
      playing: meta.and_then(|meta| meta.playing),
      rating: meta.and_then(|meta| meta.rating),
      thumbnail: meta.and_then(|meta| meta.thumbnail.clone()),
      sort: "recent".to_string(),
      last_played: entry.last_played,
   }
}

fn build_recent(shown: Vec<HistoryGame>, metas: &HashMap<u64, CachedMeta>) -> RecentGames {
   RecentGames {
      games: shown
         .into_iter()
         .filter(|played| played.place_id > 0)
         .map(|played| {
            let meta = played
               .universe_id
               .filter(|universe| *universe > 0)
               .and_then(|universe| metas.get(&universe));

            played_game(played, meta)
         })
         .collect(),
   }
}

/// The newest games with what Roblox's web APIs say about them.
pub fn recent(logs: &Path, file: &Path) -> RecentGames {
   let history = stored_history(logs, file, universe_of_place);
   let shown: Vec<HistoryGame> = history.games.into_iter().take(SHOWN_GAMES).collect();
   let universe_ids: Vec<u64> = shown
      .iter()
      .filter_map(|played| played.universe_id)
      .filter(|universe| *universe > 0)
      .collect();
   let metas = fetch_metadata(&universe_ids);

   build_recent(shown, &metas)
}

/// The Windows logs and history file, with a short memory cache for rapid page switches.
pub fn recent_games() -> RecentGames {
   let now = Instant::now();
   {
      let cache = RECENT_CACHE.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
      if let Some((saved_at, games)) = cache.as_ref() {
         if now.duration_since(*saved_at) < RECENT_TTL {
            return games.clone();
         }
      }
   }

   let Some(local) = std::env::var_os("LOCALAPPDATA").map(PathBuf::from) else {
      return RecentGames { games: Vec::new() };
   };
   let logs = local.join("Roblox").join("logs");
   let file = local.join("PrismShade").join("played-history.json");
   let games = recent(&logs, &file);
   let mut cache = RECENT_CACHE.lock().unwrap_or_else(|poisoned| poisoned.into_inner());

   *cache = Some((Instant::now(), games.clone()));

   games
}

// The stored history with the visits the logs show, and the game of each shown
// place whose log named none. Places are looked up with the history file free and
// what was found merged into it as stored then, so visits saved meanwhile stay.
fn stored_history(logs: &Path, file: &Path, universe_of_place: impl Fn(u64) -> Option<u64> + Sync) -> History {
   let visits = visits_in_logs(logs);
   let add_visits = |history: &mut History| {
      for visit in &visits {
         history.add(visit.clone());
      }
   };
   let history = update_stored(file, add_visits);
   let found = look_up_universes(&history.places_without_universe(), &universe_of_place);

   if found.is_empty() {
      return history;
   }

   update_stored(file, |history| {
      add_visits(history);
      history.find_universes(|place| found.get(&place).copied());
   })
}

fn id_list(ids: &[u64]) -> String {
   ids.iter()
      .map(u64::to_string)
      .collect::<Vec<_>>()
      .join(",")
}

fn universe_of_place(place_id: u64) -> Option<u64> {
   let agent = games::http_agent();
   let url = format!("https://apis.roblox.com/universes/v1/places/{place_id}/universe");
   let document = games::fetch_json(&agent, &url).ok()?;

   document.get("universeId").and_then(games::json_u64).filter(|universe| *universe > 0)
}

// The game of each place, LOOKUPS_AT_ONCE at a time, skipping places whose lookup
// failed in the last RETRY_LOOKUP_AFTER.
fn look_up_universes(
   places: &[u64],
   universe_of_place: &(impl Fn(u64) -> Option<u64> + Sync),
) -> HashMap<u64, u64> {
   let failed_lately = |place: &u64| {
      let failed = FAILED_LOOKUPS.lock().unwrap_or_else(|poisoned| poisoned.into_inner());

      failed.iter().any(|(failed_place, at)| failed_place == place && at.elapsed() < RETRY_LOOKUP_AFTER)
   };
   let due: Vec<u64> = places.iter().copied().filter(|place| !failed_lately(place)).collect();
   let mut found = HashMap::new();

   for batch in due.chunks(LOOKUPS_AT_ONCE) {
      let results: Vec<(u64, Option<u64>)> = thread::scope(|scope| {
         let lookups: Vec<_> = batch
            .iter()
            .map(|&place| scope.spawn(move || (place, universe_of_place(place))))
            .collect();

         lookups.into_iter().filter_map(|lookup| lookup.join().ok()).collect()
      });
      let mut failed = FAILED_LOOKUPS.lock().unwrap_or_else(|poisoned| poisoned.into_inner());

      failed.retain(|(place, at)| at.elapsed() < RETRY_LOOKUP_AFTER && !batch.contains(place));

      for (place, universe) in results {
         match universe.filter(|universe| *universe > 0) {
            Some(universe) => {
               found.insert(place, universe);
            }
            None => failed.push((place, Instant::now())),
         }
      }
   }

   found
}

// Applies `change` to the history as stored, saving it if that changed it, with
// the history file held. Unsaved history is read again from the logs next time.
fn update_stored(file: &Path, change: impl FnOnce(&mut History)) -> History {
   let _held = HISTORY_FILE.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
   let stored = load(file);
   let mut history = stored.clone();

   change(&mut history);

   if history != stored {
      let _ = save(file, &history);
   }

   history
}

// History is rebuilt from the logs Roblox still has, so an unreadable file
// starts over instead of blocking the Play page.
fn load(file: &Path) -> History {
   fs::read(file)
      .ok()
      .and_then(|bytes| serde_json::from_slice(&bytes).ok())
      .unwrap_or_default()
}

fn save(file: &Path, history: &History) -> Result<(), String> {
   let describe = |error: std::io::Error| format!("{}: {error}", file.display());
   let partial = file.with_extension("json.partial");
   let text = serde_json::to_vec_pretty(history).map_err(|error| error.to_string())?;

   if let Some(folder) = file.parent() {
      fs::create_dir_all(folder).map_err(describe)?;
   }

   fs::write(&partial, text).map_err(describe)?;
   fs::rename(&partial, file).map_err(describe)
}

fn player_logs(folder: &Path) -> Vec<PathBuf> {
   let Ok(entries) = fs::read_dir(folder) else {
      return Vec::new();
   };

   let mut logs: Vec<(SystemTime, PathBuf)> = entries
      .flatten()
      .filter_map(|entry| {
         let name = entry.file_name().to_string_lossy().into_owned();

         if !name.contains(PLAYER_LOG_MARKER) || name.contains(CRASH_HANDLER_MARKER) || name.contains(STUDIO_MARKER) {
            return None;
         }

         let metadata = entry.metadata().ok()?;

         if !metadata.is_file() || metadata.len() > MAX_LOG_BYTES {
            return None;
         }

         let modified = metadata.modified().unwrap_or(UNIX_EPOCH);

         Some((modified, entry.path()))
      })
      .collect();

   logs.sort_by(|a, b| b.0.cmp(&a.0).then_with(|| b.1.cmp(&a.1)));
   logs.truncate(MAX_LOGS);
   logs.into_iter().map(|(_, path)| path).collect()
}

fn visits_in_logs(folder: &Path) -> Vec<Visit> {
   let paths = player_logs(folder);
   let mut visits = Vec::new();

   {
      let mut cache = log_cache().lock().unwrap_or_else(|poisoned| poisoned.into_inner());
      cache.retain(|path, _| paths.contains(path));

      for path in &paths {
         let Ok(metadata) = fs::metadata(path) else { continue };
         let len = metadata.len();
         let modified = metadata.modified().ok();

         if let Some(cached) = cache.get(path) {
            if cached.len == len && cached.modified == modified {
               visits.extend(cached.visits.iter().cloned());
               continue;
            }
         }

         let Ok(bytes) = fs::read(path) else { continue };
         let parsed = visits_in(&String::from_utf8_lossy(&bytes));
         visits.extend(parsed.iter().cloned());
         cache.insert(path.clone(), CachedLog { len, modified, visits: parsed });
      }
   }

   visits
}

fn visits_in(text: &str) -> Vec<Visit> {
   let mut tracker = ActivityTracker::default();

   text.lines()
      .filter_map(|line| match tracker.feed(line)? {
         ActivityChange::Joined(game) => Some(Visit {
            game,
            at: line_time(line)?,
         }),
         ActivityChange::Left => None,
      })
      .collect()
}

// Log lines start with a UTC time such as "2026-09-26T22:12:50.594Z,".
fn line_time(line: &str) -> Option<u64> {
   let stamp = line.get(..19)?.as_bytes();
   let has_separators = stamp[4] == b'-' && stamp[7] == b'-' && stamp[10] == b'T' && stamp[13] == b':' && stamp[16] == b':';
   let number = |start: usize, length: usize| -> Option<u64> {
      let digits = &stamp[start..start + length];

      digits
         .iter()
         .all(u8::is_ascii_digit)
         .then(|| digits.iter().fold(0, |value, digit| value * 10 + u64::from(digit - b'0')))
   };

   if !has_separators {
      return None;
   }

   let days = days_since_1970(number(0, 4)?, number(5, 2)?, number(8, 2)?)?;
   let (hour, minute, second) = (number(11, 2)?, number(14, 2)?, number(17, 2)?);

   Some(days * 86_400 + hour * 3_600 + minute * 60 + second)
}

// Howard Hinnant's days_from_civil, for dates from 1970 on.
fn days_since_1970(year: u64, month: u64, day: u64) -> Option<u64> {
   let is_valid = year >= 1970 && (1..=12).contains(&month) && (1..=31).contains(&day);

   if !is_valid {
      return None;
   }

   let year = if month <= 2 { year - 1 } else { year };
   let era = year / 400;
   let year_of_era = year - era * 400;
   let day_of_year = (153 * ((month + 9) % 12) + 2) / 5 + day - 1;
   let day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;

   Some(era * 146_097 + day_of_era - 719_468)
}

fn parse_metadata(document: &Value) -> HashMap<u64, CachedMeta> {
   let mut found = HashMap::new();
   let Some(items) = document.get("data").and_then(Value::as_array) else {
      return found;
   };

   for item in items {
      let Some(id) = item.get("id").and_then(games::json_u64).filter(|id| *id > 0) else {
         continue;
      };
      let cleaned = games::clean_name(item.get("name").and_then(Value::as_str).unwrap_or_default());
      let name = if cleaned.is_empty() { "Roblox game".to_string() } else { cleaned };
      let creator = item
         .get("creator")
         .and_then(|creator| creator.get("name"))
         .and_then(Value::as_str)
         .map(str::trim)
         .filter(|name| !name.is_empty())
         .unwrap_or("Roblox")
         .to_string();
      let root_place_id = item.get("rootPlaceId").and_then(games::json_u64).filter(|id| *id > 0);
      let playing = item.get("playing").and_then(games::json_u64);
      let rating = games::rating_from_votes(
         item.get("totalUpVotes").and_then(games::json_u64),
         item.get("totalDownVotes").and_then(games::json_u64),
      );

      found.insert(
         id,
         CachedMeta {
            name,
            creator,
            root_place_id,
            playing,
            rating,
            thumbnail: None,
         },
      );
   }

   found
}

fn fetch_metadata(ids: &[u64]) -> HashMap<u64, CachedMeta> {
   let mut wanted: Vec<u64> = Vec::new();
   for &id in ids {
      if id != 0 && !wanted.contains(&id) {
         wanted.push(id);
      }
   }

   let mut result = HashMap::new();
   if wanted.is_empty() {
      return result;
   }

   let mut missing_meta = Vec::new();
   let mut missing_thumbnail = Vec::new();
   {
      let cache = meta_cache().lock().unwrap_or_else(|poisoned| poisoned.into_inner());

      for &id in &wanted {
         match cache.get(&id) {
            Some(meta) => {
               if meta.thumbnail.is_none() {
                  missing_thumbnail.push(id);
               }
               result.insert(id, meta.clone());
            }
            None => missing_meta.push(id),
         }
      }
   }

   if !missing_meta.is_empty() {
      let agent = games::http_agent();
      let mut fetched = HashMap::new();

      for batch in missing_meta.chunks(META_BATCH) {
         let url = format!("https://games.roblox.com/v1/games?universeIds={}", id_list(batch));
         match games::fetch_json(&agent, &url) {
            Ok(document) => {
               for (id, meta) in parse_metadata(&document) {
                  if missing_meta.contains(&id) {
                     fetched.insert(id, meta);
                  }
               }
            }
            Err(error) => eprintln!("played games: metadata batch failed: {error}"),
         }
      }

      if !fetched.is_empty() {
         let mut cache = meta_cache().lock().unwrap_or_else(|poisoned| poisoned.into_inner());

         for (id, meta) in fetched {
            missing_thumbnail.push(id);
            result.insert(id, meta.clone());
            cache.insert(id, meta);
         }
      }
   }

   if !missing_thumbnail.is_empty() {
      let agent = games::http_agent();
      let urls = games::fetch_thumbnail_urls(&agent, &missing_thumbnail);

      if !urls.is_empty() {
         let tasks: Vec<(u64, String)> = urls.into_iter().collect();
         let downloaded = games::download_thumbnails(&tasks);

         if !downloaded.is_empty() {
            let mut cache = meta_cache().lock().unwrap_or_else(|poisoned| poisoned.into_inner());

            for (id, data) in downloaded {
               if let Some(meta) = cache.get_mut(&id) {
                  meta.thumbnail = Some(data.clone());
                  result.insert(id, meta.clone());
               }
            }
         }
      }
   }

   result
}

#[cfg(test)]
mod tests {
   use super::*;
   use std::sync::atomic::{AtomicUsize, Ordering};
   use std::sync::mpsc;
   use serde_json::json;

   // A join, a teleport to another place of the same game, and a second game,
   // from a macOS Roblox 0.740 player log with the IDs and addresses replaced.
   const SESSION: &str = "\
2026-09-26T22:12:50.450Z,1.0,1,6 [FLog::Output] ! Joining game '11111111-1111-4111-8111-111111111111' place 100 at 10.0.0.1
2026-09-26T22:12:50.451Z,1.0,1,6 [FLog::GameJoinLoadTime] Report game_join_loadtime: sid:0, placeid:100, userid:7, universeid:900,
2026-09-26T22:12:50.594Z,1.1,1,7 [FLog::Network] Replicator created: 0x1
2026-09-26T22:13:00.000Z,2.0,1,7 [FLog::Network] Time to disconnect replication data: 0.2
2026-09-26T22:13:01.000Z,3.0,1,6 [FLog::Output] ! Joining game '22222222-2222-4222-8222-222222222222' place 101 at 10.0.0.2
2026-09-26T22:13:02.000Z,3.1,1,7 [FLog::Network] Replicator created: 0x2
2026-09-26T22:14:00.000Z,4.0,1,6 [FLog::SingleSurfaceApp] leaveUGCGameInternal
2026-09-26T22:14:00.100Z,4.0,1,7 [FLog::Network] Time to disconnect replication data: 0.2
2026-09-26T22:15:15.381Z,5.0,1,6 [FLog::Output] ! Joining game '33333333-3333-4333-8333-333333333333' place 200 at 10.0.0.3
2026-09-26T22:15:15.382Z,5.0,1,6 [FLog::GameJoinLoadTime] Report game_join_loadtime: sid:0, placeid:200, userid:8, universeid:950,
2026-09-26T22:15:15.600Z,5.2,1,7 [FLog::Network] Replicator created: 0x3
";

   fn scratch(name: &str) -> PathBuf {
      let folder = std::env::temp_dir().join(format!("prismshade-played-{name}-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();
      folder
   }

   fn history_of(text: &str) -> History {
      let mut history = History::default();

      for visit in visits_in(text) {
         history.add(visit);
      }

      history
   }

   #[test]
   fn reads_utc_times_from_log_lines() {
      // The log's own "clienttime:1790460770.608" for this join.
      assert_eq!(line_time("2026-09-26T22:12:50.594Z,1.1,1,7 x"), Some(1_790_460_770));
      assert_eq!(line_time("2000-02-29T00:00:00.000Z"), Some(951_782_400));
      assert_eq!(line_time("1970-01-01T00:00:00.000Z"), Some(0));
      assert_eq!(line_time("2026-13-01T00:00:00.000Z"), None);
      assert_eq!(line_time("2026-09-26 22:12:50.594Z"), None);
      assert_eq!(line_time("[FLog::Output] ! Joining"), None);
   }

   #[test]
   fn lists_each_game_once_newest_first() {
      let history = history_of(SESSION);

      assert_eq!(
         history.games,
         vec![
            HistoryGame {
               universe_id: Some(950),
               place_id: 200,
               job_id: "33333333-3333-4333-8333-333333333333".to_string(),
               last_played: 1_790_460_915,
            },
            // The teleport's log names no universe, so it stays apart until
            // the universe is looked up.
            HistoryGame {
               universe_id: None,
               place_id: 101,
               job_id: "22222222-2222-4222-8222-222222222222".to_string(),
               last_played: 1_790_460_782,
            },
            HistoryGame {
               universe_id: Some(900),
               place_id: 100,
               job_id: "11111111-1111-4111-8111-111111111111".to_string(),
               last_played: 1_790_460_770,
            },
         ]
      );
   }

   #[test]
   fn a_found_universe_merges_the_teleport_into_its_game() {
      let mut history = history_of(SESSION);

      history.find_universes(|place| (place == 101).then_some(900));

      assert_eq!(history.games.len(), 2);
      assert_eq!(history.games[1].place_id, 101);
      assert_eq!(history.games[1].universe_id, Some(900));
      assert_eq!(history.games[1].job_id, "22222222-2222-4222-8222-222222222222");
   }

   #[test]
   fn an_older_visit_never_replaces_a_newer_one() {
      let lines: Vec<&str> = SESSION.lines().collect();
      let newest_game = lines[8..].join("\n");
      let first_game = lines[..4].join("\n");
      let mut history = history_of(&newest_game);

      for visit in visits_in(&first_game) {
         history.add(visit);
      }

      // Reading the same logs again changes nothing.
      for visit in visits_in(SESSION) {
         history.add(visit);
      }

      assert_eq!(history.games[0].place_id, 200);
      assert_eq!(history, history_of(SESSION));

      // An earlier visit to the same game, from a log read later.
      history.add(Visit {
         game: Game {
            place_id: 201,
            universe_id: Some(950),
            job_id: "44444444-4444-4444-8444-444444444444".to_string(),
         },
         at: 1_790_000_000,
      });

      assert_eq!(history, history_of(SESSION));
   }

   #[test]
   fn a_cancelled_join_is_not_a_visit() {
      let text = "\
2026-09-26T22:12:50.450Z,1.0,1,6 [FLog::Output] ! Joining game '11111111-1111-4111-8111-111111111111' place 100 at 10.0.0.1
2026-09-26T22:12:51.000Z,1.0,1,6 [FLog::SingleSurfaceApp] leaveUGCGameInternal
";

      assert!(visits_in(text).is_empty());
   }

   #[test]
   fn a_windows_log_without_userid_records_the_game_and_universe() {
      let sample = "\
2026-12-22T18:10:19.012Z,13.012353,d40c,6 [FLog::Output] ! Joining game 'aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa' place 70670854739587 at 10.0.0.1
2026-12-22T18:10:19.013Z,13.012400,d40c,6 [FLog::GameJoinLoadTime] Report game_join_loadtime: placeid:70670854739587, join_time:0.25, universeid:1234567890, referral_page:Home, sid:0, clienttime:1797953419.0,
2026-12-22T18:10:19.100Z,13.012500,d410,7 [FLog::Network] Replicator created: 0x1234
2026-12-22T18:20:00.000Z,613.0,d410,7 [FLog::Network] Time to disconnect replication data: 0.2
";
      let history = history_of(sample);

      assert_eq!(
         history.games,
         vec![HistoryGame {
            universe_id: Some(1234567890),
            place_id: 70670854739587,
            job_id: "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa".to_string(),
            last_played: line_time("2026-12-22T18:10:19.012Z").unwrap(),
         }]
      );
   }

   #[test]
   fn keeps_what_roblox_deleted_and_skips_other_logs() {
      let folder = scratch("merge");
      let logs = folder.join("Logs");
      let file = folder.join("history.json");
      let lines: Vec<&str> = SESSION.lines().collect();

      fs::create_dir_all(&logs).unwrap();
      fs::write(logs.join("0.740_Player_a_last.log"), lines[..4].join("\n")).unwrap();
      fs::write(logs.join("0.740_Studio_b_last.log"), lines[8..].join("\n")).unwrap();

      let mut history = load(&file);

      for visit in visits_in_logs(&logs) {
         history.add(visit);
      }

      save(&file, &history).unwrap();
      fs::remove_file(logs.join("0.740_Player_a_last.log")).unwrap();

      assert_eq!(load(&file), history);
      assert_eq!(history.games.len(), 1);
      assert_eq!(history.games[0].place_id, 100);
      assert!(!folder.join("history.json.partial").exists());
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn an_unchanged_log_is_reused_and_an_appended_one_is_reread() {
      let folder = scratch("log-cache");
      let logs = folder.join("logs");
      let lines: Vec<&str> = SESSION.lines().collect();
      fs::create_dir_all(&logs).unwrap();
      let path = logs.join("0.740_Player_a_last.log");
      fs::write(&path, lines[..4].join("\n")).unwrap();

      assert_eq!(visits_in_logs(&logs).len(), 1);
      assert_eq!(visits_in_logs(&logs).len(), 1, "the cached parse gives the same visits");

      let mut grown = lines[..4].join("\n");
      grown.push('\n');
      grown.push_str(&lines[8..].join("\n"));
      fs::write(&path, grown).unwrap();

      let visits = visits_in_logs(&logs);
      assert_eq!(visits.len(), 2);
      assert_eq!(visits[1].game.place_id, 200);
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn player_logs_skip_studio_crash_handler_and_oversized_logs() {
      let folder = scratch("log-filter");
      let logs = folder.join("logs");
      fs::create_dir_all(&logs).unwrap();

      fs::write(logs.join("0.740_Player_keep_last.log"), SESSION).unwrap();
      fs::write(logs.join("0.740_Player_Studio_skip_last.log"), SESSION).unwrap();
      fs::write(logs.join("CrashHandler_Player_skip_last.log"), SESSION).unwrap();
      fs::write(logs.join("0.740_Studio_other_last.log"), SESSION).unwrap();
      let big = fs::File::create(logs.join("0.740_Player_big_last.log")).unwrap();
      big.set_len(MAX_LOG_BYTES + 1).unwrap();

      let names: Vec<String> = player_logs(&logs)
         .iter()
         .map(|path| path.file_name().unwrap().to_string_lossy().into_owned())
         .collect();

      assert_eq!(names, vec!["0.740_Player_keep_last.log".to_string()]);
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn player_logs_take_the_newest_forty_by_modified_time() {
      let folder = scratch("log-cap");
      let logs = folder.join("logs");
      fs::create_dir_all(&logs).unwrap();

      for index in 0..45u64 {
         let path = logs.join(format!("0.740_Player_{index:02}_last.log"));
         let file = fs::File::create(&path).unwrap();
         file.set_modified(UNIX_EPOCH + Duration::from_secs(1_700_000_000 + index)).unwrap();
      }

      let paths = player_logs(&logs);
      let names: Vec<String> = paths
         .iter()
         .map(|path| path.file_name().unwrap().to_string_lossy().into_owned())
         .collect();

      assert_eq!(names.len(), MAX_LOGS);
      assert_eq!(names.first().map(String::as_str), Some("0.740_Player_44_last.log"));
      assert_eq!(names.last().map(String::as_str), Some("0.740_Player_05_last.log"));
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn places_are_looked_up_without_holding_the_history_file() {
      let folder = scratch("lookup-lock");
      let logs = folder.join("Logs");
      let file = folder.join("history.json");
      let (started, lookup_started) = mpsc::channel();
      let (release, released) = mpsc::channel::<()>();
      let released = Mutex::new(released);

      fs::create_dir_all(&logs).unwrap();
      fs::write(logs.join("0.740_Player_a_last.log"), SESSION.replace("place 101", "place 7101")).unwrap();

      thread::scope(|scope| {
         let reading = scope.spawn(|| {
            stored_history(&logs, &file, |place| {
               let _ = started.send(place);
               let _ = released.lock().unwrap().recv_timeout(Duration::from_secs(10));

               (place == 7101).then_some(900)
            })
         });

         assert_eq!(lookup_started.recv_timeout(Duration::from_secs(10)), Ok(7101));

         let (finished, other_finished) = mpsc::channel();
         let other_file = file.clone();

         scope.spawn(move || {
            update_stored(&other_file, |_| {});
            let _ = finished.send(());
         });

         let other_waited = other_finished.recv_timeout(Duration::from_secs(2)).is_err();
         let _ = release.send(());
         let history = reading.join().unwrap();

         assert!(!other_waited, "another read waited while a place was looked up");
         assert_eq!(history.games.len(), 2);
         assert_eq!(history.games[1].universe_id, Some(900));
         assert_eq!(load(&file), history);
      });
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn looks_up_a_few_places_at_once() {
      let places: Vec<u64> = (8000..8012).collect();
      let running = AtomicUsize::new(0);
      let most = AtomicUsize::new(0);
      let found = look_up_universes(&places, &|place| {
         let now = running.fetch_add(1, Ordering::SeqCst) + 1;

         most.fetch_max(now, Ordering::SeqCst);
         thread::sleep(Duration::from_millis(30));
         running.fetch_sub(1, Ordering::SeqCst);

         Some(place + 1)
      });
      let most = most.load(Ordering::SeqCst);

      assert_eq!(found.len(), 12);
      assert_eq!(found.get(&8005), Some(&8006));
      assert!(most > 1 && most <= LOOKUPS_AT_ONCE, "{most} lookups ran at once");
   }

   #[test]
   fn a_place_whose_lookup_failed_waits_before_the_next() {
      let calls = AtomicUsize::new(0);
      let failing = |_| {
         calls.fetch_add(1, Ordering::SeqCst);

         None
      };

      assert!(look_up_universes(&[8101], &failing).is_empty());
      assert!(look_up_universes(&[8101], &failing).is_empty());
      assert_eq!(calls.load(Ordering::SeqCst), 1);
      assert_eq!(look_up_universes(&[8102], &|place| Some(place + 1)).get(&8102), Some(&8103));
   }

   #[test]
   fn an_unreadable_file_starts_over() {
      let folder = scratch("unreadable");
      let file = folder.join("history.json");

      fs::write(&file, "{ not json").unwrap();

      assert_eq!(load(&file), History::default());
      assert_eq!(load(&folder.join("missing.json")), History::default());
      let _ = fs::remove_dir_all(&folder);
   }

   #[test]
   fn keeps_the_newest_fifty_games() {
      let mut history = History::default();

      for place in 0..60u64 {
         history.add(Visit {
            game: Game {
               place_id: place,
               universe_id: Some(place),
               job_id: String::new(),
            },
            at: place,
         });
      }

      assert_eq!(history.games.len(), MAXIMUM_GAMES);
      assert_eq!(history.games[0].place_id, 59);
      assert_eq!(history.games[MAXIMUM_GAMES - 1].place_id, 10);
   }

   #[test]
   fn metadata_json_is_matched_by_universe_id_with_creator_and_rating() {
      let document = json!({
         "data": [
            {
               "id": 2,
               "name": " Second \u{FFFD} Game ",
               "creator": { "name": " Two Studio " },
               "rootPlaceId": 222,
               "playing": 50,
               "totalUpVotes": 3,
               "totalDownVotes": 1
            },
            {
               "id": 1,
               "name": "First",
               "creator": { "name": "" },
               "rootPlaceId": 111,
               "playing": 9,
               "totalUpVotes": 0,
               "totalDownVotes": 0
            },
            { "id": 0, "name": "Dropped" }
         ]
      });
      let parsed = parse_metadata(&document);

      assert_eq!(parsed.len(), 2);
      assert_eq!(
         parsed[&2],
         CachedMeta {
            name: "Second Game".to_string(),
            creator: "Two Studio".to_string(),
            root_place_id: Some(222),
            playing: Some(50),
            rating: Some(75.0),
            thumbnail: None,
         }
      );
      assert_eq!(parsed[&1].creator, "Roblox");
      assert_eq!(parsed[&1].rating, None);
      assert_eq!(parsed[&1].root_place_id, Some(111));

      let empty = parse_metadata(&json!({
         "data": [{ "id": 3, "name": " \u{FFFD} ", "creator": { "name": "X" } }]
      }));
      assert_eq!(empty[&3].name, "Roblox game");
      assert!(parse_metadata(&json!({})).is_empty());
   }

   #[test]
   fn recent_games_use_the_camel_case_shape_the_page_reads() {
      let mut metas = HashMap::new();
      metas.insert(
         900,
         CachedMeta {
            name: "Game".to_string(),
            creator: "Studio".to_string(),
            root_place_id: Some(100),
            playing: Some(12),
            rating: Some(75.0),
            thumbnail: Some("data:image/webp;base64,AAAA".to_string()),
         },
      );
      let recent = build_recent(
         vec![HistoryGame {
            universe_id: Some(900),
            place_id: 101,
            job_id: "job".to_string(),
            last_played: 1_790_460_782,
         }],
         &metas,
      );
      let value = serde_json::to_value(&recent).unwrap();
      let game = &value["games"][0];

      assert_eq!(game["placeId"], 100);
      assert_eq!(game["universeId"], 900);
      assert_eq!(game["name"], "Game");
      assert_eq!(game["creator"], "Studio");
      assert_eq!(game["playing"], 12);
      assert_eq!(game["rating"], 75.0);
      assert_eq!(game["thumbnail"], "data:image/webp;base64,AAAA");
      assert_eq!(game["sort"], "recent");
      assert_eq!(game["lastPlayed"], 1_790_460_782);
      assert!(game.get("place_id").is_none());
      assert!(game.get("last_played").is_none());

      let fallback = build_recent(
         vec![
            HistoryGame {
               universe_id: None,
               place_id: 55,
               job_id: String::new(),
               last_played: 9,
            },
            HistoryGame {
               universe_id: None,
               place_id: 0,
               job_id: String::new(),
               last_played: 10,
            },
         ],
         &HashMap::new(),
      );

      assert_eq!(fallback.games.len(), 1);
      assert_eq!(fallback.games[0].place_id, 55);
      assert_eq!(fallback.games[0].universe_id, 0);
      assert_eq!(fallback.games[0].name, "Roblox game");
      assert_eq!(fallback.games[0].creator, "Roblox");
      assert_eq!(fallback.games[0].playing, None);
      assert_eq!(fallback.games[0].rating, None);
      assert_eq!(fallback.games[0].thumbnail, None);
      assert_eq!(fallback.games[0].sort, "recent");
   }

   #[test]
   fn history_file_uses_the_stored_camel_case_shape() {
      let history = History {
         games: vec![HistoryGame {
            universe_id: None,
            place_id: 10,
            job_id: "job".to_string(),
            last_played: 5,
         }],
      };
      let value = serde_json::to_value(&history).unwrap();
      let entry = value["games"][0].as_object().unwrap();

      assert!(entry.contains_key("universeId"));
      assert_eq!(entry["placeId"], 10);
      assert_eq!(entry["jobId"], "job");
      assert_eq!(entry["lastPlayed"], 5);
      assert!(!entry.contains_key("place_id"));
      assert!(value.get("userId").is_none());
      assert_eq!(serde_json::from_value::<History>(value).unwrap(), history);
   }
}
