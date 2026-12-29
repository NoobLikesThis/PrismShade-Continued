#include "../overlay/MSFramePacer.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include <vector>

using namespace prismshade::windows;

static void require(bool value, const char *message)
{
   if (!value) {
      std::cerr << message << "\n";
      std::exit(1);
   }
}

// One second of loop passes at `refresh` Hz, counting the passes that draw.
// `game_every` passes bring a new game frame; zero brings none. This is the
// hook path, where the loop runs once per refresh.
static int draws_in_a_second(FramePacer &pacer, double refresh, int game_every)
{
   int draws = 0;
   int passes = static_cast<int>(refresh);

   for (int pass = 0; pass < passes; pass++) {
      bool new_frame = game_every > 0 && pass % game_every == 0;
      draws += pacer.should_draw(static_cast<double>(pass) / refresh, new_frame, new_frame) ? 1 : 0;
   }

   return draws;
}

struct CaptureRun {
   int draws = 0;
   int frames = 0;
   int frames_drawn = 0;
   int frames_drawn_late = 0;
   int compositions_drawn_twice = 0;
};

// One second of the window capture path. The game presents `game_rate`
// frames a second, each composed at the next refresh of a `refresh` Hz
// display and handed to the overlay `delivery` seconds after that
// composition; the loop wakes on each frame or when the pacer's next draw is
// due, whichever comes first.
static CaptureRun capture_second(FramePacer &pacer, double refresh, double game_rate)
{
   const double period = 1.0 / refresh;
   const double delivery = 0.0015;
   std::vector<double> arrivals;

   for (int frame = 0; game_rate > 0.0 && frame < static_cast<int>(game_rate); frame++) {
      double presented = static_cast<double>(frame) / game_rate;
      double composition = std::ceil(presented / period - 1e-9) * period;
      double arrival = composition + delivery;
      bool same_composition = !arrivals.empty() && std::fabs(arrivals.back() - arrival) < 1e-9;

      if (!same_composition) {
         arrivals.push_back(arrival);
      }
   }

   CaptureRun run;
   std::map<long, int> draws_per_composition;
   std::size_t next = 0;
   bool pending = false;
   // The overlay starts drawing with the first frame it receives.
   double now = arrivals.empty() ? 0.0 : arrivals.front();

   while (now < 1.0) {
      double wake = pacer.next_draw(now, pending);

      if (next < arrivals.size()) {
         wake = std::min(wake, arrivals[next]);
      }

      now = std::max(now, wake);

      if (now >= 1.0) {
         break;
      }

      bool arrived = false;

      while (next < arrivals.size() && arrivals[next] <= now + 1e-12) {
         arrived = true;
         next++;
         run.frames++;
      }

      bool waited = pending && !arrived;
      pending = pending || arrived;

      if (pacer.should_draw(now, arrived, pending)) {
         run.draws++;
         run.frames_drawn += arrived ? 1 : 0;
         run.frames_drawn_late += waited ? 1 : 0;
         draws_per_composition[static_cast<long>(std::floor(now / period))]++;
         pending = false;
      } else if (!arrived) {
         now += 1e-6;
      }
   }

   // The first composition also holds the draw the loop makes before any
   // frame has arrived.
   for (const auto &composition : draws_per_composition) {
      bool after_start = composition.first > 0;
      run.compositions_drawn_twice += after_start && composition.second > 1 ? 1 : 0;
   }

   return run;
}

static void test_display()
{
   FramePacer pacer;
   require(draws_in_a_second(pacer, 144.0, 0) == 144, "display pacing without a refresh interval draws on every pass");

   FramePacer idle;
   idle.set_refresh_interval(1.0 / 144.0);
   require(idle.should_draw(0.0, false, false), "the first pass draws");
   require(!idle.should_draw(0.003, false, false), "a pass sooner than a refresh without a new frame does not draw");
   require(idle.should_draw(0.003, true, true), "a new frame draws at once");
   double slack = std::max(1.0 / 144.0 * FramePacer::kIdleSlackShare, FramePacer::kIdleSlackMinimumSeconds);
   double expected = 0.003 + 1.0 / 144.0 + slack;
   require(std::fabs(idle.next_draw(0.004, false) - expected) < 1e-9, "the first idle draw after a frame waits past the refresh");
   double next_refresh = 0.003 + 1.0 / 144.0;
   require(std::fabs(idle.next_draw(0.004, true) - next_refresh) < 1e-9, "a waiting frame in display mode waits for the next refresh");
   require(!idle.should_draw(0.005, true, true), "a second frame inside the same refresh is capped in display mode");
   require(idle.should_draw(expected, false, false), "the idle draw comes when due");
   require(std::fabs(idle.next_draw(expected, false) - (expected + 1.0 / 144.0)) < 1e-9, "idle draws then follow the refresh");

   // High-FPS producer (500 FPS) on a 144 Hz display must be capped to ~144 Hz
   // in display mode instead of running the FX chain 500 times a second.
   FramePacer high_fps;
   high_fps.set_refresh_interval(1.0 / 144.0);
   int high_draws = 0;
   for (int f = 0; f < 500; ++f) {
      if (high_fps.should_draw(static_cast<double>(f) / 500.0, true, true)) {
         ++high_draws;
      }
   }
   require(high_draws >= 143 && high_draws <= 146, "display mode caps a 500 FPS game to the 144 Hz display refresh");
}

static void test_display_capture()
{
   FramePacer slower;
   slower.set_refresh_interval(1.0 / 144.0);
   CaptureRun sixty = capture_second(slower, 144.0, 60.0);
   require(sixty.frames == 60, "the simulated game hands over sixty frames");
   require(sixty.frames_drawn == sixty.frames && sixty.frames_drawn_late == 0, "every captured frame is drawn the moment it arrives");
   require(sixty.compositions_drawn_twice == 0, "no composition gets two draws when the game is slower than the display");
   require(sixty.draws >= 140 && sixty.draws <= 145, "the menu keeps the display's rate between the game's frames");

   FramePacer matched;
   matched.set_refresh_interval(1.0 / 144.0);
   CaptureRun full = capture_second(matched, 144.0, 144.0);
   require(full.frames_drawn_late == 0 && full.compositions_drawn_twice == 0, "a game at the refresh rate is drawn frame for frame");
   require(full.draws >= 143 && full.draws <= 145, "a game at the refresh rate gets one draw per refresh");

   FramePacer still;
   still.set_refresh_interval(1.0 / 60.0);
   CaptureRun stalled = capture_second(still, 60.0, 0.0);
   require(stalled.draws >= 59 && stalled.draws <= 61, "a still game is drawn once per refresh");
}

static void test_match_game()
{
   FramePacer pacer;
   pacer.configure(FramePacing::match_game, 0);
   int draws = draws_in_a_second(pacer, 144.0, 2);
   require(draws == 72, "match pacing draws once per game frame");

   FramePacer still;
   still.configure(FramePacing::match_game, 0);
   int floor_draws = draws_in_a_second(still, 144.0, 0);
   require(floor_draws >= 10 && floor_draws <= 11, "a still game is still drawn ten times a second");

   FramePacer captured;
   captured.configure(FramePacing::match_game, 0);
   captured.set_refresh_interval(1.0 / 144.0);
   CaptureRun sixty = capture_second(captured, 144.0, 60.0);
   require(sixty.draws <= 61 && sixty.frames_drawn_late == 0, "match pacing on the capture path draws each frame as it arrives");
}

static void test_limited()
{
   FramePacer sixty;
   sixty.configure(FramePacing::limited, 60);
   int draws = draws_in_a_second(sixty, 144.0, 0);
   require(draws >= 59 && draws <= 61, "a 60 limit draws about 60 times on a 144 Hz display");

   FramePacer exact;
   exact.configure(FramePacing::limited, 72);
   require(draws_in_a_second(exact, 144.0, 0) == 72, "a limit that halves the refresh draws on every other refresh");

   FramePacer high;
   high.configure(FramePacing::limited, 240);
   require(draws_in_a_second(high, 144.0, 0) == 144, "a limit above the refresh draws on every refresh");

   FramePacer late;
   late.configure(FramePacing::limited, 30);
   require(late.should_draw(0.0, false, false), "the first pass draws");
   require(!late.should_draw(0.01, false, false), "a pass before the next frame is due does not draw");
   require(late.should_draw(5.0, false, false), "a pass after a long stall draws");
   require(!late.should_draw(5.01, false, false) && late.should_draw(5.034, false, false), "after a stall the limit restarts from that pass");
   require(std::fabs(late.next_draw(5.04, false) - (5.034 + 0.5 / 30.0)) < 1e-9, "half a draw of unused allowance carries over");

   FramePacer forced;
   forced.configure(FramePacing::limited, 30);
   forced.should_draw(0.0, false, false);
   forced.record_draw(0.01);
   require(!forced.should_draw(0.02, false, false), "a draw made out of turn does not open the limit early");
   require(forced.should_draw(0.034, false, false), "a draw made out of turn is not counted against the limit");

   FramePacer skipping;
   skipping.configure(FramePacing::limited, 30);
   skipping.should_draw(0.0, true, true);
   require(!skipping.should_draw(0.01, true, true), "a frame arriving before the limit allows is not drawn then");
   require(!skipping.should_draw(0.02, false, true), "nor drawn late while the limit still holds");

   FramePacer captured;
   captured.configure(FramePacing::limited, 30);
   captured.set_refresh_interval(1.0 / 144.0);
   CaptureRun run = capture_second(captured, 144.0, 60.0);
   require(run.draws >= 29 && run.draws <= 31, "a 30 limit holds while the game hands over sixty frames");

   FramePacer even;
   even.configure(FramePacing::limited, 60);
   even.set_refresh_interval(1.0 / 144.0);
   CaptureRun matched = capture_second(even, 144.0, 60.0);
   require(matched.frames_drawn_late == 0 && matched.frames_drawn >= 59, "a 60 limit draws a 60 frames a second game frame for frame as frames arrive");
   require(matched.draws >= 59 && matched.draws <= 62, "a 60 limit with a 60 frames a second game draws about 60 times");

   FramePacer above;
   above.configure(FramePacing::limited, 240);
   above.set_refresh_interval(1.0 / 144.0);
   CaptureRun capped = capture_second(above, 144.0, 0.0);
   require(capped.draws >= 143 && capped.draws <= 146, "a limit above the display's rate draws at the display's rate");
}

int main()
{
   test_display();
   test_display_capture();
   test_match_game();
   test_limited();
   std::cout << "frame pacer: ok\n";
   return 0;
}
