#pragma once

namespace prismshade::windows {

// Both the physical key-state poll and WM_HOTKEY describe the same press.
// Consume it once, and wait for release before accepting another.
class InputShortcut {
public:
   bool poll(bool down, bool active) {
      const bool pressed = down && !held_;
      held_ = down;
      return pressed && active;
   }

   bool message(bool active) {
      if (held_) return false;
      held_ = true;
      return active;
   }

private:
   bool held_ = false;
};

}
