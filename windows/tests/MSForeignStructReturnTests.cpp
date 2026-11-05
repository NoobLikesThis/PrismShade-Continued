#include "../addon/MSForeignStructReturn.h"
#include "../addon/MSImGuiVec2Returns.h"

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade_overlay.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>

struct Vector {
   float x, y;
   Vector() : x(0), y(0) {}
   Vector(float a, float b) : x(a), y(b) {}
};

struct Table {
   Vector (*position)();
   Vector (*text)(const char *, const char *, bool, float);
   Vector (*drag)(int, float);
   int (*unchanged)(int);
};

static void require(bool value, const char *message)
{
   if (value) return;
   std::fprintf(stderr, "%s\n", message);
   std::exit(1);
}

// These are the foreign ABI as actually called on the wire: the result's
// address first, then all arguments. Storing them in the table models MSVC's
// small C++ class return without needing a graphics device or Windows.
static void foreign_position(Vector *out) { *out = Vector(1920, 1080); }

static void foreign_text(Vector *out, const char *begin, const char *end, bool hidden, float wrap)
{
   require(std::strcmp(begin, "hello") == 0 && std::strcmp(end, "end") == 0, "pointer arguments shifted");
   require(hidden && wrap == 123.5f, "boolean or stack float argument shifted");
   *out = Vector(35, wrap);
}

static void foreign_drag(Vector *out, int button, float threshold)
{
   require(button == 2 && threshold == 7.5f, "integer or float argument shifted");
   *out = Vector(-9, 11);
}

static int unchanged(int value) { return value + 1; }

template <class Target, class Source>
static Target opaque(Source source)
{
   Target target = nullptr;
   static_assert(sizeof(target) == sizeof(source));
   std::memcpy(&target, &source, sizeof(target));
   return target;
}

template <class Signature>
struct ForeignVector;

template <class... Arguments>
struct ForeignVector<ImVec2 (*)(Arguments...)> {
   static void write(ImVec2 *out, Arguments...) { *out = ImVec2(17, 34); }
   static auto pointer() { return opaque<ImVec2 (*)(Arguments...)>(&write); }
   static ImVec2 invoke(ImVec2 (*function)(Arguments...)) { return function(Arguments{}...); }
};

static void test_real_imgui_table()
{
   using Bridge = prismshade::menu::ForeignStructReturn<imgui_function_table>;
   imgui_function_table foreign{};
#define FILL(name) foreign.name = ForeignVector<decltype(foreign.name)>::pointer();
   PRISMSHADE_IMGUI_VEC2_RETURNS(FILL)
#undef FILL
   require(Bridge::copy(&foreign), "real ImGui table rejected");
#define ADAPT(name) require(Bridge::adapt<&imgui_function_table::name>(), "ImGui entry rejected: " #name);
   PRISMSHADE_IMGUI_VEC2_RETURNS(ADAPT)
#undef ADAPT
   const auto *table = Bridge::table();
#define CHECK(name) { const ImVec2 value = ForeignVector<decltype(foreign.name)>::invoke(table->name); \
   require(value.x == 17 && value.y == 34, "ImGui return corrupted: " #name); }
   PRISMSHADE_IMGUI_VEC2_RETURNS(CHECK)
#undef CHECK
   imgui_function_table_instance() = table;
   require(ImGui::GetContentRegionAvail().x == 17, "upstream ImGui wrapper did not reach the adapted table");
   imgui_function_table_instance() = nullptr;
}

int main()
{
   test_real_imgui_table();
   using Bridge = prismshade::menu::ForeignStructReturn<Table>;
   require(!Bridge::copy(nullptr), "null foreign table accepted");
   Table foreign{
      opaque<decltype(Table::position)>(&foreign_position),
      opaque<decltype(Table::text)>(&foreign_text),
      opaque<decltype(Table::drag)>(&foreign_drag),
      &unchanged,
   };
   require(Bridge::copy(&foreign), "foreign table rejected");
   require(Bridge::adapt<&Table::position>() && Bridge::adapt<&Table::text>() && Bridge::adapt<&Table::drag>(), "valid entries rejected");
   const Table *table = Bridge::table();
   require(table->position().x == 1920 && table->position().y == 1080, "zero-argument return corrupted");
   require(table->text("hello", "end", true, 123.5f).y == 123.5f, "mixed-argument return corrupted");
   require(table->drag(2, 7.5f).x == -9, "drag return corrupted");
   require(table->unchanged(41) == 42 && table->unchanged == foreign.unchanged, "unadapted entry changed");
   require(Bridge::copy(table) && Bridge::adapt<&Table::position>(), "repeat binding rejected");
   require(table->position().y == 1080, "repeat binding recursively wrapped itself");
   require(foreign.position == opaque<decltype(Table::position)>(&foreign_position), "foreign table was mutated");
   Table incomplete = foreign;
   incomplete.drag = nullptr;
   require(Bridge::copy(&incomplete) && !Bridge::adapt<&Table::drag>(), "missing foreign function accepted");
   return 0;
}
