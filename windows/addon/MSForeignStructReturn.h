#pragma once

#include <cstring>
#include <type_traits>
#include <utility>

namespace prismshade::menu {

// MSVC returns small classes with user-provided constructors through a hidden
// first output pointer. GNU C++ instead returns these trivial-copy classes in
// a register. Normalize only those foreign function-table entries; local C++
// calls and the rest of the table keep their compiler's normal convention.
template <class Table>
class ForeignStructReturn {
   template <auto Member, class Signature>
   struct Wrapper;

   template <auto Member, class Result, class... Arguments>
   struct Wrapper<Member, Result (*)(Arguments...)> {
      static Result call(Arguments... arguments) {
         static_assert(sizeof(Result) == 8 && std::is_class_v<Result> && std::is_trivially_copyable_v<Result>);
         Result result{};
         using ForeignCall = void (*)(Result *, Arguments...);
         const auto original = source_.*Member;
         ForeignCall foreign = nullptr;
         static_assert(sizeof(foreign) == sizeof(original));
         std::memcpy(&foreign, &original, sizeof(foreign));
         foreign(&result, std::forward<Arguments>(arguments)...);
         return result;
      }
   };

public:
   static bool copy(const Table *source) {
      if (!source) return false;
      // Rebinding the already-adapted table must not wrap our own wrappers.
      if (source != &adapted_) {
         source_ = *source;
         adapted_ = *source;
      }
      return true;
   }

   template <auto Member>
   static bool adapt() {
      if (!(source_.*Member)) return false;
      using Signature = std::remove_reference_t<decltype(source_.*Member)>;
      adapted_.*Member = &Wrapper<Member, Signature>::call;
      return true;
   }

   static const Table *table() { return &adapted_; }

private:
   inline static Table source_{};
   inline static Table adapted_{};
};

}
