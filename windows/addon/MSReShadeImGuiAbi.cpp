#include "MSReShadeImGuiAbi.h"
#include "MSMenuImGui.h"
#include "MSForeignStructReturn.h"
#include "MSImGuiVec2Returns.h"

namespace prismshade::menu {

bool bind_reshade_imgui_abi()
{
#if defined(__MINGW32__) && !defined(_MSC_VER)
   static_assert(sizeof(ImVec2) == 8 && std::is_trivially_copyable_v<ImVec2>);
   using Bridge = ForeignStructReturn<imgui_function_table>;
   auto &table = imgui_function_table_instance();
   if (!Bridge::copy(table)) return false;
   bool complete = true;
#define PRISMSHADE_ADAPT_RETURN(name) complete = Bridge::adapt<&imgui_function_table::name>() && complete;
   PRISMSHADE_IMGUI_VEC2_RETURNS(PRISMSHADE_ADAPT_RETURN)
#undef PRISMSHADE_ADAPT_RETURN
   if (!complete) return false;
   table = Bridge::table();
   reshade::log::message(reshade::log::level::info, "Applied MinGW ImGui vector-return ABI bridge (14 functions).");
#endif
   return true;
}

}
