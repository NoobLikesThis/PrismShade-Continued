#pragma once

#include <algorithm>

// When the overlay draws over the game. On the window capture path the loop
// wakes when the capture hands over a frame and otherwise when `next_draw`
// says a draw is due, so a new frame is drawn the moment it arrives and the
// menu keeps moving while the game is still. On the hook path the loop runs
// once per display refresh and the refresh interval stays zero, so display
// pacing draws on every pass.
namespace prismshade::windows {

enum class FramePacing {
   display,
   match_game,
   limited,
};

class FramePacer {
public:
   // While the game shows no new frame, match mode still draws this often,
   // so the menu and effects that animate over time stay alive.
   static constexpr double kMatchFloorSeconds = 0.1;

   // A pass a fraction of a millisecond early still draws, so a limit that
   // divides the refresh rate does not slip a whole refresh now and then.
   static constexpr double kDueToleranceSeconds = 0.0005;

   // After a draw for a new game frame, the next one arrives a few
   // milliseconds after a composition, and later still when the game runs
   // slower than the display. The first draw without one waits this much
   // past its interval, so it neither lands just before the next frame nor
   // uses up the allowance a limit keeps for it.
   static constexpr double kIdleSlackShare = 0.5;
   static constexpr double kIdleSlackMinimumSeconds = 0.003;

   // A limit lets up to half a draw of unused allowance carry over, so game
   // frames that arrive unevenly at the limit's rate, as 60 frames a second
   // do on a 144 Hz display, are each drawn as they arrive.
   static constexpr double kLimitAllowance = 1.5;

   static constexpr unsigned kMinimumRate = 1;

   void configure(FramePacing pacing, unsigned rate)
   {
      pacing_ = pacing;
      rate_ = static_cast<double>(std::max(rate, kMinimumRate));
      allowance_ = 1.0;
      allowance_time_ = -1.0;
      last_draw_ = -1.0;
      last_draw_brought_frame_ = false;
   }

   // How often display pacing draws while no new game frame arrives, and
   // the most often a limit draws; zero draws on every pass.
   void set_refresh_interval(double seconds)
   {
      refresh_interval_ = std::max(seconds, 0.0);
   }

   FramePacing pacing() const
   {
      return pacing_;
   }

   double refresh_interval() const
   {
      return refresh_interval_;
   }

   // `now` in seconds on a steady clock. `arrived` when a game frame arrived
   // during this pass; `waiting` when one arrived since the last draw. A
   // limit (or display-refresh cap) draws an arriving frame at once or not at
   // all: a frame held back for the allowance would reach the screen late, and
   // every later one with it while the game runs at the cap's rate. Returns
   // true when this pass draws.
   bool should_draw(double now, bool arrived, bool waiting)
   {
      bool draws = false;
      const bool capped = pacing_ == FramePacing::limited || display_capped();
      const bool arrival_allowed = !capped
         || allowance_at(now) + kDueToleranceSeconds * cap_rate() >= 1.0;

      if (arrived && arrival_allowed) {
         draws = true;
      } else {
         draws = now + kDueToleranceSeconds >= next_draw(now, waiting);
      }

      if (draws) {
         spend_allowance(now, arrived || waiting);
         last_draw_ = now;
         last_draw_brought_frame_ = arrived || waiting;
      }

      return draws;
   }

   // A draw the loop made regardless of the pacing, such as the one that
   // fills a window before it is shown. It is not counted against a limit.
   void record_draw(double now)
   {
      last_draw_ = now;
      last_draw_brought_frame_ = false;
   }

   // When a pass that brings no newly arrived frame would draw next;
   // `waiting` when a game frame arrived since the last draw.
   double next_draw(double now, bool waiting) const
   {
      bool never_drawn = last_draw_ < 0.0;

      if (never_drawn) {
         return now;
      }

      if (pacing_ == FramePacing::limited) {
         double allowance = allowance_at(now);
         double allowed_at = allowance >= 1.0 ? now : now + (1.0 - allowance) / limit_rate();

         // A frame already waiting is due as soon as the limit allows, not
         // after the idle slack used to keep an idle draw off a fresh frame.
         if (waiting) {
            return allowed_at;
         }

         return last_draw_brought_frame_ ? std::max(allowed_at, idle_draw(1.0 / limit_rate())) : allowed_at;
      }

      if (waiting) {
         if (display_capped()) {
            double allowance = allowance_at(now);
            return allowance >= 1.0 ? now : now + (1.0 - allowance) / cap_rate();
         }
         return now;
      }

      if (pacing_ == FramePacing::match_game) {
         return last_draw_ + kMatchFloorSeconds;
      }

      bool every_pass = refresh_interval_ <= 0.0;

      return every_pass ? now : idle_draw(refresh_interval_);
   }

private:
   bool display_capped() const
   {
      return pacing_ == FramePacing::display && refresh_interval_ > 0.0;
   }

   // Effective cap rate in Hz for allowance accounting.
   double cap_rate() const
   {
      if (pacing_ == FramePacing::limited) {
         return limit_rate();
      }
      return refresh_interval_ > 0.0 ? (1.0 / refresh_interval_) : rate_;
   }

   // A draw without a new game frame, `interval` after the last draw, later
   // by the slack when that draw brought one.
   double idle_draw(double interval) const
   {
      const double slack = std::max(interval * kIdleSlackShare, kIdleSlackMinimumSeconds);
      return last_draw_ + interval + (last_draw_brought_frame_ ? slack : 0.0);
   }

   // The limit, held to the display's rate where that is known.
   double limit_rate() const
   {
      bool refresh_known = refresh_interval_ > 0.0;
      return refresh_known ? std::min(rate_, 1.0 / refresh_interval_) : rate_;
   }

   double allowance_at(double now) const
   {
      bool first = allowance_time_ < 0.0;

      if (first) {
         return allowance_;
      }

      double earned = std::max(now - allowance_time_, 0.0) * cap_rate();

      return std::min(allowance_ + earned, kLimitAllowance);
   }

   void spend_allowance(double now, bool brought_frame)
   {
      if (pacing_ != FramePacing::limited && !(display_capped() && brought_frame)) {
         return;
      }

      allowance_ = std::max(allowance_at(now) - 1.0, 0.0);
      allowance_time_ = now;
   }

   FramePacing pacing_ = FramePacing::display;
   double rate_ = 60.0;
   double refresh_interval_ = 0.0;
   double allowance_ = 1.0;
   double allowance_time_ = -1.0;
   double last_draw_ = -1.0;
   bool last_draw_brought_frame_ = false;
};

}
