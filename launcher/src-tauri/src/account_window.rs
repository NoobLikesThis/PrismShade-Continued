use std::time::{Duration, Instant};

use tauri::{AppHandle, Manager, WebviewUrl, WebviewWindowBuilder};

use crate::roblox_account::{self, AccountStore, ProfileLookup, RobloxAccount, StoredProfile};

const LOGIN_LABEL: &str = "roblox-login";
const LOGIN_URL: &str = "https://www.roblox.com/login";
const SECURITY_COOKIE_NAME: &str = ".ROBLOSECURITY";
const POLL_INTERVAL: Duration = Duration::from_millis(500);
const RETRY_AFTER_UNAVAILABLE: Duration = Duration::from_secs(3);
const RETRY_AFTER_REJECTED: Duration = Duration::from_secs(30);

fn login_url() -> Result<tauri::Url, String> {
   LOGIN_URL
      .parse::<tauri::Url>()
      .map_err(|_| "The sign-in address is not valid.".to_string())
}

fn close_login_window(app: &AppHandle) {
   if let Some(window) = app.get_webview_window(LOGIN_LABEL) {
      let _ = window.close();
   }
}

// Signing in opens Roblox's own login page in an incognito window with no access to the
// launcher's commands. The credential never passes through this process: only the resulting
// .ROBLOSECURITY cookie is read back, once, from that window, sent to Roblox's own endpoint to
// learn who signed in, and then dropped. It is never written to disk or given to the page.
pub async fn sign_in_with_roblox(app: &AppHandle) -> Result<RobloxAccount, String> {
   if app.get_webview_window(LOGIN_LABEL).is_some() {
      return Err("Sign-in is already open.".to_string());
   }

   let url = login_url()?;
   let make_builder = || {
      WebviewWindowBuilder::new(app, LOGIN_LABEL, WebviewUrl::External(url.clone()))
         .title("Sign in to Roblox")
         .inner_size(480.0, 720.0)
         .incognito(true)
   };

   if let Some(parent) = app.get_webview_window("main") {
      match make_builder().parent(&parent) {
         Ok(with_parent) => {
            with_parent.build().map_err(|error| error.to_string())?;
         }
         Err(error) => {
            eprintln!("roblox sign-in: the parent window was not applied: {error}");
            make_builder().build().map_err(|error| error.to_string())?;
         }
      }
   } else {
      make_builder().build().map_err(|error| error.to_string())?;
   }

   let cookie_url = login_url()?;
   let mut last_tried: Option<String> = None;
   let mut retry_at = Instant::now();

   loop {
      if let Err(error) = tauri::async_runtime::spawn_blocking(|| std::thread::sleep(POLL_INTERVAL)).await {
         close_login_window(app);
         return Err(error.to_string());
      }

      let Some(window) = app.get_webview_window(LOGIN_LABEL) else {
         return Err("Sign-in was closed before it finished.".to_string());
      };
      let Ok(cookies) = window.cookies_for_url(cookie_url.clone()) else {
         continue;
      };
      let Some(value) = cookies
         .iter()
         .find(|cookie| cookie.name() == SECURITY_COOKIE_NAME && !cookie.value().is_empty())
         .map(|cookie| cookie.value().to_string())
      else {
         continue;
      };

      if !should_try(last_tried.as_deref(), &value, retry_at, Instant::now()) {
         continue;
      }
      last_tried = Some(value.clone());

      let lookup = match tauri::async_runtime::spawn_blocking(move || {
         roblox_account::lookup_authenticated_profile(&value)
      })
      .await
      {
         Ok(lookup) => lookup,
         Err(error) => {
            close_login_window(app);
            return Err(error.to_string());
         }
      };

      match lookup {
         ProfileLookup::Ok { user_id, username, display_name } => {
            // The window has done its job: close it before any avatar download so the
            // person is not waiting on the login window for a CDN request.
            close_login_window(app);

            let avatar_url = tauri::async_runtime::spawn_blocking(move || roblox_account::avatar_url_for(user_id))
               .await
               .map_err(|error| error.to_string())?;
            let profile = StoredProfile {
               user_id,
               username: username.clone(),
               display_name: Some(display_name.clone()),
               avatar_url: avatar_url.clone(),
            };
            let store = AccountStore::for_app(app)?;

            tauri::async_runtime::spawn_blocking(move || store.store_profile(&profile))
               .await
               .map_err(|error| error.to_string())??;

            return Ok(RobloxAccount {
               user_id,
               username,
               display_name,
               avatar_url,
            });
         }
         ProfileLookup::Unavailable => retry_at = Instant::now() + RETRY_AFTER_UNAVAILABLE,
         ProfileLookup::Rejected => retry_at = Instant::now() + RETRY_AFTER_REJECTED,
      }
   }
}

fn should_try(last_tried: Option<&str>, value: &str, retry_at: Instant, now: Instant) -> bool {
   last_tried != Some(value) || now >= retry_at
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn a_new_cookie_is_tried_at_once_and_the_same_cookie_waits_for_its_retry() {
      let now = Instant::now();
      let retry_at = now + RETRY_AFTER_UNAVAILABLE;

      assert!(should_try(None, "a", retry_at, now));
      assert!(!should_try(Some("a"), "a", retry_at, now));
      assert!(should_try(Some("a"), "b", retry_at, now));
      assert!(should_try(Some("a"), "a", retry_at, retry_at));
   }
}
