use std::collections::{HashMap, HashSet};
use std::fs;
use std::io::Read;
use std::path::PathBuf;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

const MEMORY_TTL_SECS: u64 = 5 * 60;
const DISK_TTL_SECS: u64 = 30 * 60;
const MAX_GAMES_PER_ROW: usize = 10;
const DETAIL_BATCH: usize = 40;
const THUMBNAIL_BATCH: usize = 40;
const THUMBNAIL_WORKERS: usize = 6;
const MAX_THUMBNAIL_BYTES: u64 = 400 * 1024;
const CONNECT_TIMEOUT: Duration = Duration::from_secs(4);
const REQUEST_TIMEOUT: Duration = Duration::from_secs(8);
const USER_AGENT: &str = "PrismShade-Launcher/0.1 (games feed)";

const SORTS: [(&str, &str); 5] = [
   ("top-playing-now", "Popular now"),
   ("top-trending", "Trending this week"),
   ("up-and-coming", "Up and coming"),
   ("fun-with-friends", "Fun with friends"),
   ("top-revisited", "Worth revisiting"),
];

const FALLBACK_ROW_ID: &str = "popular";
const FALLBACK_ROW_TITLE: &str = "Popular now";

// Real Roblox games from the top-playing-now sort, frozen here for offline
// startup.  No live counts: an offline card must not pretend it knows them.
const FALLBACK_GAMES: [(&str, u64, u64, &str); 10] = [
   ("Anime Pixel Legends", 127888232241302, 10774764208, "FairsGames"),
   ("Brookhaven RP", 4924922222, 1686885941, "Brookhaven by Voldex"),
   ("Steal An Egg", 107778070777162, 10563114921, "and Collect Rare Pets"),
   ("Murder Mystery 2", 142823291, 66654135, "Nikilis"),
   ("Blox Fruits", 2753915549, 994732206, "Gamer Robot Inc"),
   ("99 Nights in the Forest", 79546208627805, 7326934954, "Grandma's Favourite Games"),
   ("Adopt Me!", 920587237, 383310974, "Uplift Games"),
   ("RIVALS", 17625359962, 6035872082, "Nosniy Games"),
   ("Snipe For Animals", 134649509355224, 10776692342, "Marde Studios"),
   ("Fisch", 16732694052, 5750914919, "Fisching"),
];

#[derive(Serialize, Deserialize, Clone, Debug, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct Game {
   pub place_id: u64,
   pub universe_id: u64,
   pub name: String,
   pub creator: String,
   pub playing: Option<u64>,
   pub rating: Option<f64>,
   pub thumbnail: Option<String>,
   pub sort: String,
}

#[derive(Serialize, Deserialize, Clone, Debug, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct GameRow {
   pub id: String,
   pub title: String,
   pub games: Vec<Game>,
}

#[derive(Serialize, Deserialize, Clone, Debug, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct GamesFeed {
   pub rows: Vec<GameRow>,
   pub featured: Option<Game>,
   pub source: String,
}

#[derive(Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
struct DiskCache {
   saved_at: u64,
   feed: GamesFeed,
}

#[derive(Deserialize)]
struct SortsDocument {
   #[serde(default)]
   sorts: Vec<SortEntry>,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct SortEntry {
   sort_id: String,
   #[serde(default)]
   content_type: Option<String>,
   #[serde(default)]
   games: Vec<SortGame>,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct SortGame {
   #[serde(default)]
   universe_id: u64,
   #[serde(default)]
   root_place_id: u64,
   #[serde(default)]
   name: String,
   #[serde(default)]
   player_count: Option<u64>,
   #[serde(default)]
   total_up_votes: Option<u64>,
   #[serde(default)]
   total_down_votes: Option<u64>,
}

#[derive(Clone, Debug, Deserialize)]
#[serde(rename_all = "camelCase")]
struct GameDetail {
   #[serde(alias = "universeId")]
   id: u64,
   #[serde(default)]
   creator: Option<Creator>,
   #[serde(default)]
   playing: Option<u64>,
   #[serde(default)]
   total_up_votes: Option<u64>,
   #[serde(default)]
   total_down_votes: Option<u64>,
}

#[derive(Clone, Debug, Deserialize)]
struct Creator {
   #[serde(default)]
   name: Option<String>,
}

static MEMORY: Mutex<Option<(u64, GamesFeed)>> = Mutex::new(None);
static SESSION: OnceLock<String> = OnceLock::new();
static SESSION_COUNTER: AtomicU64 = AtomicU64::new(0);

fn unix_now() -> u64 {
   SystemTime::now()
      .duration_since(UNIX_EPOCH)
      .map(|duration| duration.as_secs())
      .unwrap_or(0)
}

fn is_fresh(saved_at: u64, now: u64, ttl_secs: u64) -> bool {
   now.saturating_sub(saved_at) < ttl_secs
}

fn cache_path() -> Option<PathBuf> {
   std::env::var_os("LOCALAPPDATA").map(|base| {
      PathBuf::from(base)
         .join("PrismShade")
         .join("games-cache.json")
   })
}

fn read_disk_cache(path: &std::path::Path) -> Option<(u64, GamesFeed)> {
   let text = fs::read_to_string(path).ok()?;
   let cache: DiskCache = serde_json::from_str(&text).ok()?;
   Some((cache.saved_at, cache.feed))
}

fn write_disk_cache(path: &std::path::Path, saved_at: u64, feed: &GamesFeed) {
   let Some(parent) = path.parent() else { return; };
   if fs::create_dir_all(parent).is_err() {
      return;
   }
   let cache = DiskCache {
      saved_at,
      feed: feed.clone(),
   };
   let Ok(text) = serde_json::to_string(&cache) else { return; };
   let _ = fs::write(path, text);
}

fn memory_get(now: u64) -> Option<GamesFeed> {
   let guard = MEMORY.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
   let (saved_at, feed) = guard.as_ref()?;
   is_fresh(*saved_at, now, MEMORY_TTL_SECS).then(|| feed.clone())
}

fn memory_put(now: u64, feed: &GamesFeed) {
   let mut guard = MEMORY.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
   *guard = Some((now, feed.clone()));
}

pub fn feed(force: bool) -> GamesFeed {
   let now = unix_now();
   if !force {
      if let Some(hit) = memory_get(now) {
         return hit;
      }
   }

   let path = cache_path();
   let cached = path.as_deref().and_then(read_disk_cache);
   if !force {
      if let Some((saved_at, feed)) = &cached {
         if is_fresh(*saved_at, now, DISK_TTL_SECS) {
            let mut hit = feed.clone();
            hit.source = "cache".to_string();
            memory_put(now, &hit);
            return hit;
         }
      }
   }

   match fetch_live() {
      Ok(feed) => {
         let saved_at = unix_now();
         if let Some(path) = &path {
            write_disk_cache(path, saved_at, &feed);
         }
         memory_put(saved_at, &feed);
         feed
      }
      Err(error) => {
         eprintln!("games feed: live fetch failed: {error}");
         if let Some((_, mut feed)) = cached {
            feed.source = "cache".to_string();
            memory_put(unix_now(), &feed);
            return feed;
         }
         fallback_feed()
      }
   }
}

pub(crate) fn http_agent() -> ureq::Agent {
   ureq::AgentBuilder::new()
      .timeout_connect(CONNECT_TIMEOUT)
      .timeout(REQUEST_TIMEOUT)
      .user_agent(USER_AGENT)
      .build()
}

fn thumbnail_agent() -> ureq::Agent {
   ureq::AgentBuilder::new()
      .timeout_connect(CONNECT_TIMEOUT)
      .timeout(REQUEST_TIMEOUT)
      .build()
}

pub(crate) fn fetch_json(agent: &ureq::Agent, url: &str) -> Result<serde_json::Value, String> {
   let response = agent.get(url).call().map_err(|error| error.to_string())?;
   let text = response.into_string().map_err(|error| error.to_string())?;
   serde_json::from_str(&text).map_err(|error| error.to_string())
}

fn session_id() -> &'static str {
   SESSION.get_or_init(|| {
      let nanos = SystemTime::now()
         .duration_since(UNIX_EPOCH)
         .map(|duration| duration.as_nanos() as u64)
         .unwrap_or(0);
      let mut seed = nanos
         ^ (std::process::id() as u64).rotate_left(32)
         ^ SESSION_COUNTER.fetch_add(1, Ordering::Relaxed);
      let mut next = || {
         seed = seed.wrapping_add(0x9E37_79B9_7F4A_7C15);
         let mut z = seed;
         z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
         z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
         z ^ (z >> 31)
      };
      let high = next();
      let low = next();
      format!(
         "{:08x}-{:04x}-4{:03x}-{:04x}-{:012x}",
         (high >> 32) as u32,
         ((high >> 16) & 0xffff) as u16,
         (high & 0x0fff) as u16,
         (0x8000 | ((low >> 48) & 0x0fff)) as u16,
         low & 0x0000_ffff_ffff_ffff,
      )
   })
}

pub(crate) fn clean_name(raw: &str) -> String {
   let trimmed = raw.trim();
   if trimmed.contains('\u{FFFD}') {
      let stripped: String = trimmed
         .chars()
         .filter(|character| *character != '\u{FFFD}')
         .collect();
      stripped.split_whitespace().collect::<Vec<_>>().join(" ")
   } else {
      trimmed.to_string()
   }
}

pub(crate) fn rating_from_votes(up: Option<u64>, down: Option<u64>) -> Option<f64> {
   let up = up?;
   let down = down?;
   let total = up.checked_add(down)?;
   if total == 0 {
      return None;
   }
   Some((100.0 * up as f64 / total as f64).round())
}

fn parse_rows(document: &serde_json::Value) -> Result<Vec<GameRow>, String> {
   let document: SortsDocument = serde_json::from_value(document.clone())
      .map_err(|error| format!("could not read Roblox sorts: {error}"))?;
   let mut rows = Vec::new();

   for (sort_id, title) in SORTS {
      let Some(entry) = document.sorts.iter().find(|entry| entry.sort_id == sort_id) else {
         continue;
      };
      if entry
         .content_type
         .as_deref()
         .is_some_and(|kind| !kind.eq_ignore_ascii_case("Games"))
      {
         continue;
      }

      let games: Vec<Game> = entry
         .games
         .iter()
         .filter(|game| game.universe_id != 0 && game.root_place_id != 0)
         .take(MAX_GAMES_PER_ROW)
         .map(|game| {
            let name = clean_name(&game.name);
            Game {
               place_id: game.root_place_id,
               universe_id: game.universe_id,
               name: if name.is_empty() { "Roblox game".to_string() } else { name },
               creator: "Roblox".to_string(),
               playing: game.player_count,
               rating: rating_from_votes(game.total_up_votes, game.total_down_votes),
               thumbnail: None,
               sort: sort_id.to_string(),
            }
         })
         .collect();

      if !games.is_empty() {
         rows.push(GameRow {
            id: sort_id.to_string(),
            title: title.to_string(),
            games,
         });
      }
   }

   Ok(rows)
}

fn details_from_json(document: &serde_json::Value) -> Vec<GameDetail> {
   document
      .get("data")
      .and_then(|data| data.as_array())
      .into_iter()
      .flatten()
      .filter_map(|item| serde_json::from_value::<GameDetail>(item.clone()).ok())
      .collect()
}

fn apply_details(rows: &mut [GameRow], details: &[GameDetail]) {
   let by_id: HashMap<u64, &GameDetail> = details.iter().map(|detail| (detail.id, detail)).collect();

   for row in rows {
      for game in &mut row.games {
         let Some(detail) = by_id.get(&game.universe_id) else {
            continue;
         };
         if let Some(name) = detail
            .creator
            .as_ref()
            .and_then(|creator| creator.name.as_deref())
            .map(str::trim)
            .filter(|name| !name.is_empty())
         {
            game.creator = name.to_string();
         }
         if let Some(playing) = detail.playing {
            game.playing = Some(playing);
         }
         if let Some(rating) = rating_from_votes(detail.total_up_votes, detail.total_down_votes) {
            game.rating = Some(rating);
         }
      }
   }
}

fn apply_thumbnails(rows: &mut [GameRow], thumbnails: &HashMap<u64, String>) {
   for row in rows {
      for game in &mut row.games {
         if let Some(data) = thumbnails.get(&game.universe_id) {
            game.thumbnail = Some(data.clone());
         }
      }
   }
}

fn featured_from(rows: &[GameRow]) -> Option<Game> {
   rows.iter()
      .find(|row| row.id == "top-trending")
      .and_then(|row| row.games.first())
      .or_else(|| rows.first().and_then(|row| row.games.first()))
      .cloned()
}

fn finish_feed(
   mut rows: Vec<GameRow>,
   details: &[GameDetail],
   thumbnails: &HashMap<u64, String>,
   source: &str,
) -> Result<GamesFeed, String> {
   apply_details(&mut rows, details);
   apply_thumbnails(&mut rows, thumbnails);
   let featured = featured_from(&rows).ok_or_else(|| "Roblox returned no games".to_string())?;
   Ok(GamesFeed {
      rows,
      featured: Some(featured),
      source: source.to_string(),
   })
}

fn unique_universe_ids(rows: &[GameRow]) -> Vec<u64> {
   let mut seen = HashSet::new();
   let mut ids = Vec::new();
   for row in rows {
      for game in &row.games {
         if game.universe_id != 0 && seen.insert(game.universe_id) {
            ids.push(game.universe_id);
         }
      }
   }
   ids
}

fn id_list(ids: &[u64]) -> String {
   ids.iter()
      .map(u64::to_string)
      .collect::<Vec<_>>()
      .join(",")
}

fn fetch_details(agent: &ureq::Agent, ids: &[u64]) -> Vec<GameDetail> {
   let mut details = Vec::new();
   for batch in ids.chunks(DETAIL_BATCH) {
      let url = format!(
         "https://games.roblox.com/v1/games?universeIds={}",
         id_list(batch)
      );
      match fetch_json(agent, &url) {
         Ok(document) => details.extend(details_from_json(&document)),
         Err(error) => eprintln!("games feed: details batch failed: {error}"),
      }
   }
   details
}

pub(crate) fn json_u64(value: &serde_json::Value) -> Option<u64> {
   value
      .as_u64()
      .or_else(|| value.as_str().and_then(|text| text.parse().ok()))
}

pub(crate) fn fetch_thumbnail_urls(agent: &ureq::Agent, ids: &[u64]) -> HashMap<u64, String> {
   let mut urls = HashMap::new();
   for batch in ids.chunks(THUMBNAIL_BATCH) {
      let url = format!(
         "https://thumbnails.roblox.com/v1/games/icons?universeIds={}&returnPolicy=PlaceHolder&size=256x256&format=Webp&isCircular=false",
         id_list(batch)
      );
      let document = match fetch_json(agent, &url) {
         Ok(document) => document,
         Err(error) => {
            eprintln!("games feed: thumbnail batch failed: {error}");
            continue;
         }
      };
      let Some(items) = document.get("data").and_then(|data| data.as_array()) else {
         continue;
      };
      for item in items {
         let Some(target) = item.get("targetId").and_then(json_u64) else {
            continue;
         };
         if let Some(state) = item.get("state").and_then(|state| state.as_str()) {
            if !state.eq_ignore_ascii_case("Completed") {
               continue;
            }
         }
         let Some(image) = item
            .get("imageUrl")
            .and_then(|url| url.as_str())
            .map(str::trim)
            .filter(|url| url.starts_with("https://"))
         else {
            continue;
         };
         urls.entry(target).or_insert_with(|| image.to_string());
      }
   }
   urls
}

fn download_icon(agent: &ureq::Agent, url: &str) -> Option<String> {
   let response = agent.get(url).call().ok()?;
   if response
      .header("Content-Length")
      .and_then(|value| value.trim().parse::<u64>().ok())
      .is_some_and(|length| length > MAX_THUMBNAIL_BYTES)
   {
      return None;
   }
   let mut bytes = Vec::new();
   response
      .into_reader()
      .take(MAX_THUMBNAIL_BYTES + 1)
      .read_to_end(&mut bytes)
      .ok()?;
   if bytes.is_empty() || bytes.len() as u64 > MAX_THUMBNAIL_BYTES {
      return None;
   }
   Some(format!("data:image/webp;base64,{}", base64_encode(&bytes)))
}

pub(crate) fn download_thumbnails(tasks: &[(u64, String)]) -> HashMap<u64, String> {
   if tasks.is_empty() {
      return HashMap::new();
   }

   let next = AtomicUsize::new(0);
   let done: Mutex<HashMap<u64, String>> = Mutex::new(HashMap::new());
   let workers = THUMBNAIL_WORKERS.min(tasks.len());

   std::thread::scope(|scope| {
      for _ in 0..workers {
         let next = &next;
         let done = &done;
         scope.spawn(move || {
            let agent = thumbnail_agent();
            loop {
               let index = next.fetch_add(1, Ordering::Relaxed);
               let Some((id, url)) = tasks.get(index) else {
                  break;
               };
               if let Some(data) = download_icon(&agent, url) {
                  if let Ok(mut map) = done.lock() {
                     map.insert(*id, data);
                  }
               }
            }
         });
      }
   });

   done.into_inner().unwrap_or_else(|poisoned| poisoned.into_inner())
}

fn fetch_live() -> Result<GamesFeed, String> {
   let agent = http_agent();
   let url = format!(
      "https://apis.roblox.com/explore-api/v1/get-sorts?sessionId={}",
      session_id()
   );
   let sorts = fetch_json(&agent, &url)?;
   let rows = parse_rows(&sorts)?;
   if rows.is_empty() {
      return Err("the sorts response had no games".to_string());
   }

   let ids = unique_universe_ids(&rows);
   let (details, urls) = std::thread::scope(|scope| {
      let details = scope.spawn(|| fetch_details(&agent, &ids));
      let urls = fetch_thumbnail_urls(&agent, &ids);
      (details.join().unwrap_or_default(), urls)
   });
   let tasks: Vec<(u64, String)> = urls.into_iter().collect();
   let thumbnails = download_thumbnails(&tasks);

   finish_feed(rows, &details, &thumbnails, "live")
}

pub(crate) fn fallback_feed() -> GamesFeed {
   let games: Vec<Game> = FALLBACK_GAMES
      .iter()
      .map(|(name, place_id, universe_id, creator)| Game {
         place_id: *place_id,
         universe_id: *universe_id,
         name: (*name).to_string(),
         creator: (*creator).to_string(),
         playing: None,
         rating: None,
         thumbnail: None,
         sort: FALLBACK_ROW_ID.to_string(),
      })
      .collect();
   let featured = games.first().cloned();

   GamesFeed {
      rows: vec![GameRow {
         id: FALLBACK_ROW_ID.to_string(),
         title: FALLBACK_ROW_TITLE.to_string(),
         games,
      }],
      featured,
      source: "offline".to_string(),
   }
}

pub(crate) fn base64_encode(input: &[u8]) -> String {
   const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

   let mut out = String::with_capacity((input.len() + 2) / 3 * 4);
   for chunk in input.chunks(3) {
      let first = chunk[0];
      let second = chunk.get(1).copied().unwrap_or(0);
      let third = chunk.get(2).copied().unwrap_or(0);

      out.push(TABLE[(first >> 2) as usize] as char);
      out.push(TABLE[(((first & 0x03) << 4) | (second >> 4)) as usize] as char);
      out.push(if chunk.len() > 1 {
         TABLE[(((second & 0x0f) << 2) | (third >> 6)) as usize] as char
      } else {
         '='
      });
      out.push(if chunk.len() > 2 {
         TABLE[(third & 0x3f) as usize] as char
      } else {
         '='
      });
   }
   out
}

#[cfg(test)]
fn build_feed_from_json(
   sorts: &serde_json::Value,
   details: &serde_json::Value,
   thumbnails: &HashMap<u64, String>,
) -> Result<GamesFeed, String> {
   let rows = parse_rows(sorts)?;
   let details = details_from_json(details);
   finish_feed(rows, &details, thumbnails, "live")
}

#[cfg(test)]
mod tests {
   use super::*;
   use serde_json::json;

   #[test]
   fn base64_encodes_standard_vectors() {
      assert_eq!(base64_encode(b""), "");
      assert_eq!(base64_encode(b"f"), "Zg==");
      assert_eq!(base64_encode(b"fo"), "Zm8=");
      assert_eq!(base64_encode(b"foo"), "Zm9v");
      assert_eq!(base64_encode(b"foobar"), "Zm9vYmFy");
      assert_eq!(base64_encode(&[0xff, 0x00, 0xfe]), "/wD+");
   }

   #[test]
   fn names_are_trimmed_and_replacement_characters_cleaned() {
      assert_eq!(clean_name("  Anime Pixel Legends  "), "Anime Pixel Legends");
      assert_eq!(clean_name("  Brookhaven \u{FFFD}\u{FFFD}RP  "), "Brookhaven RP");
      assert_eq!(
         clean_name("Chop a Tree \u{FFFD}  and Grow an Egg"),
         "Chop a Tree and Grow an Egg"
      );
      assert_eq!(
         clean_name("Fisch\u{FFFD}\u{FFFD}\u{FFFD}\u{FFFD}[NORTHERN]"),
         "Fisch[NORTHERN]"
      );
      assert_eq!(clean_name("Real  double space"), "Real  double space");
      assert_eq!(clean_name("Emoji \u{1F600} name"), "Emoji \u{1F600} name");
   }

   #[test]
   fn ratings_round_vote_share() {
      assert_eq!(rating_from_votes(Some(3), Some(1)), Some(75.0));
      assert_eq!(rating_from_votes(Some(2), Some(1)), Some(67.0));
      assert_eq!(rating_from_votes(Some(1), Some(2)), Some(33.0));
      assert_eq!(rating_from_votes(Some(0), Some(0)), None);
      assert_eq!(rating_from_votes(Some(0), Some(5)), Some(0.0));
      assert_eq!(rating_from_votes(None, Some(4)), None);
      assert_eq!(rating_from_votes(Some(4), None), None);
   }

   #[test]
   fn sorts_parse_in_order_and_skip_absent_rows() {
      let fixture = json!({
         "sorts": [
            {
               "sortId": "top-revisited",
               "sortDisplayName": "Top Revisited",
               "contentType": "Games",
               "games": [
                  {"universeId": 5, "rootPlaceId": 50, "name": "Fifth", "playerCount": 5, "totalUpVotes": 1, "totalDownVotes": 1}
               ]
            },
            {"sortId": "filters_v5", "contentType": "Filters", "games": []},
            {
               "sortId": "top-playing-now",
               "sortDisplayName": "Top Playing Now",
               "contentType": "Games",
               "games": [
                  {"universeId": 1, "rootPlaceId": 10, "name": "  Brookhaven \u{FFFD}\u{FFFD}RP  ", "playerCount": 1000, "totalUpVotes": 3, "totalDownVotes": 1},
                  {"universeId": 2, "rootPlaceId": 20, "name": "Second", "playerCount": 200, "totalUpVotes": 0, "totalDownVotes": 0},
                  {"universeId": 0, "rootPlaceId": 0, "name": "Not a game"}
               ]
            },
            {
               "sortId": "fun-with-friends",
               "contentType": "Games",
               "games": [
                  {"universeId": 4, "rootPlaceId": 40, "name": "Fourth", "playerCount": 4}
               ]
            }
         ]
      });

      let rows = parse_rows(&fixture).unwrap();

      assert_eq!(
         rows.iter().map(|row| row.id.as_str()).collect::<Vec<_>>(),
         vec!["top-playing-now", "fun-with-friends", "top-revisited"]
      );
      assert_eq!(rows[0].title, "Popular now");
      assert_eq!(rows[0].games.len(), 2);
      assert_eq!(rows[0].games[0].name, "Brookhaven RP");
      assert_eq!(rows[0].games[0].creator, "Roblox");
      assert_eq!(rows[0].games[0].playing, Some(1000));
      assert_eq!(rows[0].games[0].rating, Some(75.0));
      assert_eq!(rows[0].games[0].thumbnail, None);
      assert_eq!(rows[0].games[0].sort, "top-playing-now");
      assert_eq!(rows[0].games[1].rating, None);
      assert_eq!(rows[1].title, "Fun with friends");
      assert_eq!(rows[2].title, "Worth revisiting");
   }

   #[test]
   fn each_row_is_capped_at_ten_games() {
      let games: Vec<serde_json::Value> = (1..=12)
         .map(|id| {
            json!({
               "universeId": id,
               "rootPlaceId": id * 10,
               "name": format!("Game {id}"),
               "playerCount": id
            })
         })
         .collect();
      let fixture = json!({
         "sorts": [{"sortId": "top-playing-now", "contentType": "Games", "games": games}]
      });

      let rows = parse_rows(&fixture).unwrap();

      assert_eq!(rows.len(), 1);
      assert_eq!(rows[0].games.len(), 10);
      assert_eq!(rows[0].games[0].name, "Game 1");
      assert_eq!(rows[0].games[9].name, "Game 10");
   }

   #[test]
   fn feed_builder_merges_details_thumbnails_and_featured() {
      let sorts = json!({
         "sorts": [
            {
               "sortId": "top-playing-now",
               "contentType": "Games",
               "games": [
                  {"universeId": 1, "rootPlaceId": 10, "name": "Game One", "playerCount": 100, "totalUpVotes": 3, "totalDownVotes": 1},
                  {"universeId": 2, "rootPlaceId": 20, "name": "Game Two", "playerCount": 50, "totalUpVotes": 4, "totalDownVotes": 1}
               ]
            },
            {
               "sortId": "top-trending",
               "contentType": "Games",
               "games": [
                  {"universeId": 2, "rootPlaceId": 20, "name": "Game Two", "playerCount": 50, "totalUpVotes": 4, "totalDownVotes": 1}
               ]
            }
         ]
      });
      let details = json!({
         "data": [
            {"id": 1, "creator": {"name": "Studio One"}, "playing": 123, "totalUpVotes": 9, "totalDownVotes": 1},
            {"id": 2, "creator": {"name": "Studio Two"}, "playing": 77}
         ]
      });
      let mut thumbnails = HashMap::new();
      thumbnails.insert(1, "data:image/webp;base64,AAAA".to_string());

      let feed = build_feed_from_json(&sorts, &details, &thumbnails).unwrap();

      assert_eq!(feed.source, "live");
      assert_eq!(feed.rows.len(), 2);

      let one = &feed.rows[0].games[0];
      assert_eq!(one.creator, "Studio One");
      assert_eq!(one.playing, Some(123));
      assert_eq!(one.rating, Some(90.0));
      assert_eq!(one.thumbnail.as_deref(), Some("data:image/webp;base64,AAAA"));

      let two = &feed.rows[0].games[1];
      assert_eq!(two.creator, "Studio Two");
      assert_eq!(two.playing, Some(77));
      assert_eq!(two.rating, Some(80.0));
      assert_eq!(two.thumbnail, None);

      let featured = feed.featured.as_ref().unwrap();
      assert_eq!(featured, &feed.rows[1].games[0]);
      assert_eq!(featured.name, "Game Two");
      assert_eq!(featured.sort, "top-trending");
      assert_eq!(featured.creator, "Studio Two");
      assert_eq!(featured.playing, Some(77));
      assert_eq!(featured.thumbnail, None);
   }

   #[test]
   fn details_without_votes_keep_sort_ratings_and_missing_details_keep_roblox_creator() {
      let sorts = json!({
         "sorts": [{
            "sortId": "top-playing-now",
            "contentType": "Games",
            "games": [
               {"universeId": 1, "rootPlaceId": 10, "name": "Known", "playerCount": 100, "totalUpVotes": 3, "totalDownVotes": 1},
               {"universeId": 2, "rootPlaceId": 20, "name": "Missing", "playerCount": 50, "totalUpVotes": 2, "totalDownVotes": 1}
            ]
         }]
      });
      let details = json!({
         "data": [{"id": 1, "creator": {"name": "Studio One"}, "playing": 123}]
      });

      let feed = build_feed_from_json(&sorts, &details, &HashMap::new()).unwrap();

      assert_eq!(feed.rows[0].games[0].rating, Some(75.0));
      assert_eq!(feed.rows[0].games[0].creator, "Studio One");
      assert_eq!(feed.rows[0].games[1].rating, Some(67.0));
      assert_eq!(feed.rows[0].games[1].creator, "Roblox");
      assert_eq!(feed.rows[0].games[1].playing, Some(50));
   }

   #[test]
   fn fallback_games_are_real_and_honest() {
      let feed = fallback_feed();

      assert_eq!(feed.source, "offline");
      assert_eq!(feed.rows.len(), 1);
      assert_eq!(feed.rows[0].id, "popular");
      assert_eq!(feed.rows[0].title, "Popular now");
      assert_eq!(feed.rows[0].games.len(), 10);
      assert_eq!(feed.featured.as_ref(), feed.rows[0].games.first());

      for game in &feed.rows[0].games {
         assert_ne!(game.place_id, 0);
         assert_ne!(game.universe_id, 0);
         assert!(!game.name.is_empty());
         assert!(!game.creator.is_empty());
         assert_eq!(game.playing, None);
         assert_eq!(game.rating, None);
         assert_eq!(game.thumbnail, None);
         assert_eq!(game.sort, "popular");
      }
      assert!(feed.rows[0]
         .games
         .iter()
         .any(|game| game.name == "Brookhaven RP" && game.place_id == 4_924_922_222));
   }

   #[test]
   fn freshness_window_is_exclusive_at_the_ttl() {
      assert!(is_fresh(100, 100 + MEMORY_TTL_SECS - 1, MEMORY_TTL_SECS));
      assert!(!is_fresh(100, 100 + MEMORY_TTL_SECS, MEMORY_TTL_SECS));
      assert!(is_fresh(500, 100, DISK_TTL_SECS));
   }

   #[test]
   fn disk_cache_round_trips_through_json() {
      let cache = DiskCache {
         saved_at: 123,
         feed: fallback_feed(),
      };
      let text = serde_json::to_string(&cache).unwrap();
      let back: DiskCache = serde_json::from_str(&text).unwrap();

      assert_eq!(back.saved_at, 123);
      assert_eq!(back.feed, cache.feed);
   }
}
