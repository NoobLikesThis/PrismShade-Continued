#include "../overlay/MSInputShortcut.h"

#include <cstdlib>

using prismshade::windows::InputShortcut;

static void require(bool value) { if (!value) std::abort(); }

int main()
{
   InputShortcut key;
   require(!key.poll(false, true));
   require(key.poll(true, true));
   require(!key.message(true));
   require(!key.poll(true, true));
   require(!key.poll(false, true));
   require(key.message(true));
   require(!key.poll(true, true));
   require(!key.message(true));
   require(!key.poll(false, false));
   require(!key.poll(true, false));
   require(!key.poll(true, true));
   require(!key.poll(false, true));
   require(key.poll(true, true));
   return 0;
}
