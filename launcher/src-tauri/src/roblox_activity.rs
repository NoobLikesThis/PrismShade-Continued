// Follows a Roblox log for the game being played, after Bloxstrap's
// ActivityWatcher (MIT): a join starts at "! Joining game", is confirmed by
// "Replicator created: ", and ends at "Time to disconnect replication data:".
// These lines are Roblox's own diagnostics, not an interface, so a Roblox
// update can change them; unrecognised lines are ignored.

const JOINING: &str = "[FLog::Output] ! Joining game '";
const JOIN_LOAD_TIME: &str = "[FLog::GameJoinLoadTime] Report game_join_loadtime:";
const JOINED: &str = "[FLog::Network] Replicator created: ";
const DISCONNECTED: &str = "[FLog::Network] Time to disconnect replication data:";
const BACK_TO_APP: &str = "[FLog::SingleSurfaceApp] leaveUGCGameInternal";
pub const PLAYER_LOG_MARKER: &str = "_Player_";

#[derive(Clone, Debug, PartialEq)]
pub struct Game {
   pub place_id: u64,
   pub universe_id: Option<u64>,
   // The server, which Roblox calls the game instance.
   pub job_id: String,
}

#[derive(Debug, PartialEq)]
pub enum ActivityChange {
   Joined(Game),
   Left,
}

#[derive(Default)]
pub struct ActivityTracker {
   joining: Option<Game>,
   playing: bool,
}

impl ActivityTracker {
   /// Reads one log line and reports whether the player joined or left a game.
   pub fn feed(&mut self, line: &str) -> Option<ActivityChange> {
      // Lines are "<time>,<uptime>,<thread>,<level> <message>".
      let (_, message) = line.split_once(' ')?;

      if message.starts_with(BACK_TO_APP) {
         self.joining = None;
         return None;
      }

      if self.playing {
         if message.starts_with(DISCONNECTED) {
            self.playing = false;
            return Some(ActivityChange::Left);
         }

         return None;
      }

      if let Some(rest) = message.strip_prefix(JOINING) {
         self.joining = join_of(rest).map(|(job_id, place_id)| Game {
            place_id,
            universe_id: None,
            job_id,
         });
         return None;
      }

      let joining = self.joining.as_mut()?;

      if message.starts_with(JOIN_LOAD_TIME) {
         // Windows loadtime lines carry universeid but no userid; the order of fields is not
         // relied on.
         joining.universe_id = number_after(message, "universeid:");
         return None;
      }

      if message.starts_with(JOINED) {
         self.playing = true;
         return self.joining.take().map(ActivityChange::Joined);
      }

      None
   }
}

// "<job id>' place <place id> at <address>"
fn join_of(rest: &str) -> Option<(String, u64)> {
   let (job_id, after_job) = rest.split_once("' place ")?;
   let digits: String = after_job.chars().take_while(char::is_ascii_digit).collect();

   Some((job_id.to_string(), digits.parse().ok()?))
}

fn number_after(text: &str, key: &str) -> Option<u64> {
   let (_, rest) = text.split_once(key)?;
   let digits: String = rest.chars().take_while(char::is_ascii_digit).collect();

   digits.parse().ok()
}

// Lines from a macOS Roblox 0.740 player log, with the addresses, IDs and
// join tickets replaced. The same line format is written by the Windows client.
#[cfg(test)]
pub(crate) const SESSION: &str = "\
2026-09-25T16:33:15.628Z,4.628560,6d53b000,6 [FLog::Output] ! Joining game '8d27399f-dc4a-48fe-818f-73dc911fc3f2' place 6516141723 at 10.0.0.1
2026-09-25T16:33:15.628Z,4.628588,6d53b000,6 [FLog::GameJoinLoadTime] Report game_join_loadtime: sid:0, clienttime:1790353995.69, join_time:0.26, referral_page:, placeid:6516141723, userid:1, universeid:2440500124,
2026-09-25T16:33:15.631Z,4.631150,6d53b000,7 [FLog::Network] UDMUX Address = 10.0.0.2, Port = 49570 | RCC Server Address = 10.0.0.1, Port = 49570
2026-09-25T16:33:15.742Z,4.742128,6c6cf000,7 [FLog::Network] Replicator created for player 10.0.0.2|49570
2026-09-25T16:33:15.742Z,4.742142,6c6cf000,7 [FLog::Network] Replicator created: 0x7119329d10
2026-09-25T16:33:41.699Z,30.699621,f403bf80,6,Info [FLog::UgcExperienceController] UgcExperienceController: doTeleport: joinScriptUrl https://assetgame.roblox.com/Game/Join.ashx
2026-09-25T16:33:41.728Z,30.728882,6df47000,7 [FLog::Network] Time to disconnect replication data: 0.373208
2026-09-25T16:33:41.824Z,30.824461,6c6cf000,6 [FLog::Output] ! Joining game '90b3fa75-9b50-4d28-bfec-5af0de855aa5' place 6839171747 at 10.0.0.3
2026-09-25T16:33:42.050Z,31.050777,6c6cf000,7 [FLog::Network] Replicator created: 0x71343143a8
2026-09-25T16:35:20.855Z,129.855850,f403bf80,6 [FLog::SingleSurfaceApp] leaveUGCGameInternal
2026-09-25T16:35:20.866Z,129.866257,6bcc3000,7 [FLog::Network] Time to disconnect replication data: 0.522667
";

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn follows_joins_teleports_and_leaves() {
      let mut tracker = ActivityTracker::default();
      let changes: Vec<ActivityChange> = SESSION.lines().filter_map(|line| tracker.feed(line)).collect();

      assert_eq!(
         changes,
         vec![
            ActivityChange::Joined(Game {
               place_id: 6516141723,
               universe_id: Some(2440500124),
               job_id: "8d27399f-dc4a-48fe-818f-73dc911fc3f2".to_string(),
            }),
            ActivityChange::Left,
            ActivityChange::Joined(Game {
               place_id: 6839171747,
               universe_id: None,
               job_id: "90b3fa75-9b50-4d28-bfec-5af0de855aa5".to_string(),
            }),
            ActivityChange::Left,
         ]
      );
   }

   #[test]
   fn a_cancelled_join_reports_nothing() {
      let mut tracker = ActivityTracker::default();
      let lines = [
         "t,0,0,6 [FLog::Output] ! Joining game 'job' place 42 at 10.0.0.1",
         "t,0,0,6 [FLog::SingleSurfaceApp] leaveUGCGameInternal",
         "t,0,0,7 [FLog::Network] Replicator created: 0x1",
      ];

      assert!(lines.iter().all(|line| tracker.feed(line).is_none()));
   }

   #[test]
   fn a_windows_loadtime_line_without_userid_still_names_the_universe() {
      let lines = [
         "2026-12-22T18:10:19.012Z,13.012353,d40c,6 [FLog::Output] ! Joining game '8d27399f-dc4a-48fe-818f-73dc911fc3f2' place 70670854739587 at 10.0.0.1",
         "2026-12-22T18:10:19.013Z,13.012400,d40c,6 [FLog::GameJoinLoadTime] Report game_join_loadtime: placeid:70670854739587, join_time:0.25, universeid:1234567890, referral_page:Home, sid:0, clienttime:1797953419.0,",
         "2026-12-22T18:10:19.100Z,13.012500,d410,7 [FLog::Network] Replicator created: 0x1234",
      ];
      let mut tracker = ActivityTracker::default();
      let changes: Vec<ActivityChange> = lines.iter().filter_map(|line| tracker.feed(line)).collect();

      assert_eq!(
         changes,
         vec![ActivityChange::Joined(Game {
            place_id: 70670854739587,
            universe_id: Some(1234567890),
            job_id: "8d27399f-dc4a-48fe-818f-73dc911fc3f2".to_string(),
         })]
      );
   }
}
