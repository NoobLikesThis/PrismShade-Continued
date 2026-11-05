#pragma once

// Every ImVec2 return in ReShade's pinned 19250 function table. The regression
// control compares this list against the actual vendored table declarations.
#define PRISMSHADE_IMGUI_VEC2_RETURNS(X) \
   X(GetWindowPos) \
   X(GetWindowSize) \
   X(GetFontTexUvWhitePixel) \
   X(GetCursorScreenPos) \
   X(GetContentRegionAvail) \
   X(GetCursorPos) \
   X(GetCursorStartPos) \
   X(GetItemRectMin) \
   X(GetItemRectMax) \
   X(GetItemRectSize) \
   X(CalcTextSize) \
   X(GetMousePos) \
   X(GetMousePosOnOpeningCurrentPopup) \
   X(GetMouseDragDelta)
