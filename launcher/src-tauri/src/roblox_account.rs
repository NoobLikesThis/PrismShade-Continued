use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::time::Duration;

use serde::{Deserialize, Serialize};
use serde_json::Value;
use tauri::{AppHandle, Manager};

use crate::games;

const PROFILE_URL: &str = "https://users.roblox.com/v1/users/authenticated";
const PROFILE_FILE: &str = "roblox-account.json";
const LEGACY_SESSION_FILE: &str = "roblox-session.bin";
const USER_AGENT: &str = "PrismShade-Launcher/0.1 (account)";
const AUTH_TIMEOUT: Duration = Duration::from_secs(10);
const PROFILE_TIMEOUT: Duration = Duration::from_secs(4);
const AVATAR_TIMEOUT: Duration = Duration::from_secs(4);
const AVATAR_BYTES_LIMIT: u64 = 400 * 1024;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ProfileLookup {
   Ok { user_id: u64, username: String, display_name: String },
   Rejected,
   Unavailable,
}

enum AuthAnswer {
   Ok { user_id: u64, username: String, display_name: Option<String> },
   Rejected,
   Unavailable,
}

fn account_agent(timeout: Duration) -> ureq::Agent {
   ureq::AgentBuilder::new()
      .timeout_connect(Duration::from_secs(5))
      .timeout(timeout)
      .user_agent(USER_AGENT)
      .build()
}

fn display_name_in(profile: &Value) -> Option<String> {
   profile
      .get("displayName")
      .and_then(Value::as_str)
      .map(str::trim)
      .filter(|name| !name.is_empty())
      .map(str::to_string)
}

// Roblox answers 401 or 403 when a credential is no longer valid. Any other failure, such as a
// rate limit, an outage or no network, says nothing about the credential, so it is reported as
// unavailable and never as rejected.
fn classify_auth_response(status: Option<u16>, body: &[u8]) -> AuthAnswer {
   match status {
      None => return AuthAnswer::Unavailable,
      Some(401) | Some(403) => return AuthAnswer::Rejected,
      Some(code) if !(200..300).contains(&code) => return AuthAnswer::Unavailable,
      Some(_) => {}
   }

   let Ok(profile) = serde_json::from_slice::<Value>(body) else {
      return AuthAnswer::Unavailable;
   };
   let user_id = profile.get("id").and_then(Value::as_u64).filter(|id| *id > 0);
   let username = profile.get("name").and_then(Value::as_str).filter(|name| !name.is_empty());

   match (user_id, username) {
      (Some(user_id), Some(username)) => AuthAnswer::Ok {
         user_id,
         username: username.to_string(),
         display_name: display_name_in(&profile),
      },
      _ => AuthAnswer::Unavailable,
   }
}

#[cfg(test)]
pub fn classify_profile_response(status: Option<u16>, body: &[u8]) -> ProfileLookup {
   match classify_auth_response(status, body) {
      AuthAnswer::Ok { user_id, username, display_name } => ProfileLookup::Ok {
         display_name: display_name.unwrap_or_else(|| username.clone()),
         user_id,
         username,
      },
      AuthAnswer::Rejected => ProfileLookup::Rejected,
      AuthAnswer::Unavailable => ProfileLookup::Unavailable,
   }
}

fn authenticated_answer(agent: &ureq::Agent, cookie_value: &str) -> AuthAnswer {
   let cookie = format!(".ROBLOSECURITY={cookie_value}");
   let request = agent.get(PROFILE_URL).set("Cookie", &cookie);

   match request.call() {
      Ok(response) => {
         let status = response.status();
         let body = response.into_string().map(String::into_bytes).unwrap_or_default();

         classify_auth_response(Some(status), &body)
      }
      Err(ureq::Error::Status(code, _)) => classify_auth_response(Some(code), &[]),
      Err(_) => classify_auth_response(None, &[]),
   }
}

// The sign-in cookie is used once to learn who signed in, then dropped. It is never written to
// disk or included in any log line.
pub fn lookup_authenticated_profile(cookie_value: &str) -> ProfileLookup {
   let agent = account_agent(AUTH_TIMEOUT);

   match authenticated_answer(&agent, cookie_value) {
      AuthAnswer::Ok { user_id, username, display_name: Some(display_name) } => {
         ProfileLookup::Ok { user_id, username, display_name }
      }
      AuthAnswer::Ok { user_id, username, display_name: None } => {
         let display_name = public_display_name(user_id).unwrap_or_else(|| username.clone());

         ProfileLookup::Ok { user_id, username, display_name }
      }
      AuthAnswer::Rejected => ProfileLookup::Rejected,
      AuthAnswer::Unavailable => ProfileLookup::Unavailable,
   }
}

fn public_display_name(user_id: u64) -> Option<String> {
   let agent = account_agent(PROFILE_TIMEOUT);
   let url = format!("https://users.roblox.com/v1/users/{user_id}");
   let document = games::fetch_json(&agent, &url).ok()?;

   display_name_in(&document)
}

fn headshot_url(document: &Value) -> Option<String> {
   let item = document.get("data")?.as_array()?.first()?;
   let state = item.get("state")?.as_str()?;

   if !state.eq_ignore_ascii_case("Completed") {
      return None;
   }

   let url = item.get("imageUrl")?.as_str()?.trim();

   url.starts_with("https://").then(|| url.to_string())
}

fn download_png_data_url(agent: &ureq::Agent, url: &str) -> Option<String> {
   let response = agent.get(url).call().ok()?;

   if response
      .header("Content-Length")
      .and_then(|value| value.trim().parse::<u64>().ok())
      .is_some_and(|length| length > AVATAR_BYTES_LIMIT)
   {
      return None;
   }

   let mut bytes = Vec::new();
   response
      .into_reader()
      .take(AVATAR_BYTES_LIMIT + 1)
      .read_to_end(&mut bytes)
      .ok()?;

   if bytes.is_empty() || bytes.len() as u64 > AVATAR_BYTES_LIMIT {
      return None;
   }

   Some(format!("data:image/png;base64,{}", games::base64_encode(&bytes)))
}

// The app's CSP allows img-src 'self' data:, so the avatar travels as a PNG data URL. Any failure
// here only means the account shows without an avatar.
pub fn avatar_url_for(user_id: u64) -> Option<String> {
   let agent = account_agent(AVATAR_TIMEOUT);
   let url = format!(
      "https://thumbnails.roblox.com/v1/users/avatar-headshot?userIds={user_id}&size=150x150&format=Png&isCircular=true"
   );
   let document = games::fetch_json(&agent, &url).ok()?;
   let image_url = headshot_url(&document)?;

   download_png_data_url(&agent, &image_url)
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct StoredProfile {
   pub user_id: u64,
   pub username: String,
   #[serde(default)]
   pub display_name: Option<String>,
   // Cached data URL, so returning to the launcher does not hit Roblox's CDN again.
   #[serde(default)]
   pub avatar_url: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RobloxAccount {
   pub user_id: u64,
   pub username: String,
   pub display_name: String,
   pub avatar_url: Option<String>,
}

// The account card needs a name and an avatar, nothing that acts as the account. Only the
// public profile is kept; the sign-in cookie never reaches this store.
pub struct AccountStore {
   pub profile_path: PathBuf,
   pub legacy_session_path: PathBuf,
}

impl AccountStore {
   pub fn in_config_dir(folder: &Path) -> AccountStore {
      AccountStore {
         profile_path: folder.join(PROFILE_FILE),
         legacy_session_path: folder.join(LEGACY_SESSION_FILE),
      }
   }

   pub fn for_app(app: &AppHandle) -> Result<AccountStore, String> {
      let folder = app
         .path()
         .app_config_dir()
         .map_err(|error| format!("the account folder could not be found: {error}"))?;

      Ok(AccountStore::in_config_dir(&folder))
   }

   pub fn read_profile(&self) -> Option<StoredProfile> {
      let profile: StoredProfile = serde_json::from_str(&fs::read_to_string(&self.profile_path).ok()?).ok()?;

      (profile.user_id > 0 && !profile.username.trim().is_empty()).then_some(profile)
   }

   pub fn store_profile(&self, profile: &StoredProfile) -> Result<(), String> {
      let text = serde_json::to_string_pretty(profile).map_err(|error| error.to_string())?;

      if let Some(parent) = self.profile_path.parent() {
         fs::create_dir_all(parent).map_err(|error| format!("could not create {}: {error}", parent.display()))?;
      }

      let temporary = self.profile_path.with_extension("json.tmp");
      fs::write(&temporary, text).map_err(|error| format!("could not write the account: {error}"))?;
      fs::rename(&temporary, &self.profile_path).map_err(|error| format!("could not replace the account: {error}"))
   }

   pub fn sign_out(&self) {
      let _ = fs::remove_file(&self.profile_path);
      let _ = fs::remove_file(&self.legacy_session_path);
   }
}

pub fn account(app: &AppHandle) -> Option<RobloxAccount> {
   let store = AccountStore::for_app(app).ok()?;
   let mut profile = store.read_profile()?;
   let mut changed = false;

   let display_name = match profile
      .display_name
      .as_deref()
      .map(str::trim)
      .filter(|name| !name.is_empty())
      .map(str::to_string)
   {
      Some(name) => name,
      None => {
         let name = public_display_name(profile.user_id).unwrap_or_else(|| profile.username.clone());
         profile.display_name = Some(name.clone());
         changed = true;
         name
      }
   };

   if profile.avatar_url.is_none() {
      if let Some(avatar) = avatar_url_for(profile.user_id) {
         profile.avatar_url = Some(avatar);
         changed = true;
      }
   }

   if changed {
      let _ = store.store_profile(&profile);
   }

   Some(RobloxAccount {
      user_id: profile.user_id,
      username: profile.username,
      display_name,
      avatar_url: profile.avatar_url,
   })
}

pub fn sign_out(app: &AppHandle) -> Result<(), String> {
   let store = AccountStore::for_app(app)?;

   store.sign_out();

   Ok(())
}

#[cfg(test)]
mod tests {
   use super::*;
   use serde_json::json;

   fn scratch(name: &str) -> PathBuf {
      let folder = std::env::temp_dir().join(format!("prismshade-account-{name}-{}", std::process::id()));
      let _ = fs::remove_dir_all(&folder);
      fs::create_dir_all(&folder).unwrap();
      folder
   }

   fn body(text: &str) -> Vec<u8> {
      text.as_bytes().to_vec()
   }

   #[test]
   fn a_rejected_credential_is_only_a_401_or_a_403() {
      assert_eq!(classify_profile_response(Some(401), b""), ProfileLookup::Rejected);
      assert_eq!(classify_profile_response(Some(403), b""), ProfileLookup::Rejected);
      assert_eq!(classify_profile_response(Some(429), b""), ProfileLookup::Unavailable);
      assert_eq!(classify_profile_response(Some(500), b""), ProfileLookup::Unavailable);
      assert_eq!(classify_profile_response(None, b""), ProfileLookup::Unavailable);
   }

   #[test]
   fn a_good_answer_names_the_account_and_a_broken_one_is_unavailable() {
      assert_eq!(
         classify_profile_response(Some(200), &body("{\"id\": 42, \"name\": \"Builder\"}")),
         ProfileLookup::Ok { user_id: 42, username: "Builder".to_string(), display_name: "Builder".to_string() }
      );
      assert_eq!(
         classify_profile_response(Some(200), &body("{\"id\": 42, \"name\": \"Builder\", \"displayName\": \" Master Builder \"}")),
         ProfileLookup::Ok { user_id: 42, username: "Builder".to_string(), display_name: "Master Builder".to_string() }
      );
      assert_eq!(
         classify_profile_response(Some(200), &body("{\"id\": 42, \"name\": \"Builder\", \"displayName\": \"\"}")),
         ProfileLookup::Ok { user_id: 42, username: "Builder".to_string(), display_name: "Builder".to_string() }
      );
      assert_eq!(classify_profile_response(Some(200), &body("not json")), ProfileLookup::Unavailable);
      assert_eq!(classify_profile_response(Some(200), &body("{\"id\": 0, \"name\": \"x\"}")), ProfileLookup::Unavailable);
      assert_eq!(classify_profile_response(Some(200), &body("{\"id\": 5, \"name\": \"\"}")), ProfileLookup::Unavailable);
      assert_eq!(classify_profile_response(Some(200), &body("{}")), ProfileLookup::Unavailable);
   }

   #[test]
   fn the_profile_is_kept_and_signing_out_removes_it_and_any_old_cookie() {
      let directory = scratch("store");
      let store = AccountStore::in_config_dir(&directory.join("support"));
      let profile = StoredProfile {
         user_id: 7,
         username: "Me".into(),
         display_name: Some("My Name".into()),
         avatar_url: Some("data:image/png;base64,AAAA".into()),
      };

      assert_eq!(store.read_profile(), None);

      store.store_profile(&profile).unwrap();
      fs::write(&store.legacy_session_path, b"old").unwrap();

      assert_eq!(store.read_profile(), Some(profile));
      assert!(!store.profile_path.with_extension("json.tmp").exists());

      store.sign_out();

      assert_eq!(store.read_profile(), None);
      assert!(!store.legacy_session_path.exists());
      assert!(!store.profile_path.exists());
      let _ = fs::remove_dir_all(&directory);
   }

   #[test]
   fn old_profiles_without_a_display_name_still_load() {
      let directory = scratch("legacy-profile");
      let store = AccountStore::in_config_dir(&directory);

      fs::write(&store.profile_path, "{\"userId\": 5, \"username\": \"Old\"}").unwrap();

      assert_eq!(
         store.read_profile(),
         Some(StoredProfile { user_id: 5, username: "Old".into(), display_name: None, avatar_url: None })
      );

      fs::write(&store.profile_path, "{\"userId\": 0, \"username\": \"Broken\"}").unwrap();
      assert_eq!(store.read_profile(), None);
      let _ = fs::remove_dir_all(&directory);
   }

   #[test]
   fn the_stored_file_and_the_card_use_the_names_the_page_reads() {
      let stored = serde_json::to_value(StoredProfile {
         user_id: 1,
         username: "a".into(),
         display_name: Some("A".into()),
         avatar_url: None,
      })
      .unwrap();
      let card = serde_json::to_value(RobloxAccount {
         user_id: 1,
         username: "a".into(),
         display_name: "A".into(),
         avatar_url: None,
      })
      .unwrap();

      assert_eq!(stored["userId"], 1);
      assert_eq!(stored["username"], "a");
      assert_eq!(stored["displayName"], "A");
      assert!(stored.get("user_id").is_none());
      assert_eq!(card["userId"], 1);
      assert_eq!(card["username"], "a");
      assert_eq!(card["displayName"], "A");
      assert!(card.as_object().unwrap().contains_key("avatarUrl"));
      assert!(card.get("display_name").is_none());
   }

   #[test]
   fn the_headshot_needs_a_completed_https_image() {
      assert_eq!(
         headshot_url(&json!({
            "data": [{ "state": "Completed", "imageUrl": "https://tr.rbxcdn.com/face.png" }]
         })),
         Some("https://tr.rbxcdn.com/face.png".to_string())
      );
      assert_eq!(
         headshot_url(&json!({
            "data": [{ "state": "Pending", "imageUrl": "https://tr.rbxcdn.com/face.png" }]
         })),
         None
      );
      assert_eq!(
         headshot_url(&json!({
            "data": [{ "state": "Completed", "imageUrl": "http://tr.rbxcdn.com/face.png" }]
         })),
         None
      );
      assert_eq!(
         headshot_url(&json!({
            "data": [{ "state": "Completed", "imageUrl": "" }]
         })),
         None
      );
      assert_eq!(headshot_url(&json!({ "data": [] })), None);
      assert_eq!(headshot_url(&json!({})), None);
   }
}
