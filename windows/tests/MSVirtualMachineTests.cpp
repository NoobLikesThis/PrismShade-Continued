#include "../hardening/MSVirtualMachine.h"

#include <cstdio>
#include <cstdint>
#include <vector>
#include <string>

using namespace prismshade::windows::vm;

int main()
{
   bool ok = true;

   // 1. The sealed program returns the constant the hardening layer expects.
   {
      std::size_t count = 0;
      const Instruction *program = sealed_program(count);
      std::uint64_t value = 0;
      ok = ok && run(program, count, 0x5EED5EED5EED5EEDULL, value);
      ok = ok && value == kExpectedResult;
      if (!ok) std::printf("sealed program mismatch\n");
   }

   // 2. A branch actually branches: count down from 5 to 0.
   {
      const Instruction program[] = {
         {static_cast<std::uint8_t>(Op::MoveImmediate), 1, 0, 0, 1},   // r1 = 1
         {static_cast<std::uint8_t>(Op::MoveImmediate), 2, 0, 0, 1},   // r2 = 1
         {static_cast<std::uint8_t>(Op::Compare), 1, 2, 0, 0},         // r1 == r2 ?
         {static_cast<std::uint8_t>(Op::JumpIfZero), 0, 0, 0, 2},      // skip next 2 when equal
         {static_cast<std::uint8_t>(Op::MoveImmediate), 0, 0, 0, 0xDEAD},
         {static_cast<std::uint8_t>(Op::Halt), 0, 0, 0, 0},
         {static_cast<std::uint8_t>(Op::MoveImmediate), 0, 0, 0, 7},   // taken path
         {static_cast<std::uint8_t>(Op::Return), 0, 0, 0, 0},
      };
      std::uint64_t value = 0;
      const bool ran = run(program, sizeof(program) / sizeof(program[0]), 0, value);
      ok = ok && ran && value == 7;
      if (!ran || value != 7) std::printf("branch program failed (value=%llu)\n",
         static_cast<unsigned long long>(value));
   }

   // 3. Corruption is refused, not executed: bad opcode, bad register, jump outside.
   {
      Instruction bad[] = {{200, 0, 0, 0, 0}};
      std::uint64_t value = 0;
      ok = ok && !run(bad, 1, 0, value);

      Instruction badRegister[] = {{static_cast<std::uint8_t>(Op::Move), 9, 0, 0, 0}};
      ok = ok && !run(badRegister, 1, 0, value);

      Instruction outside[] = {{static_cast<std::uint8_t>(Op::Jump), 0, 0, 0, 99}};
      ok = ok && !run(outside, 1, 0, value);

      Instruction runOff[] = {{static_cast<std::uint8_t>(Op::MoveImmediate), 0, 0, 0, 1}};
      ok = ok && !run(runOff, 1, 0, value);
   }

   // 4. A different seed gives a different value, so a hard-coded return cannot pass.
   {
      std::size_t count = 0;
      const Instruction *program = sealed_program(count);
      std::uint64_t first = 0;
      std::uint64_t second = 0;
      ok = ok && run(program, count, 1, first) && run(program, count, 2, second);
      ok = ok && first != second;
   }

   std::printf("%s\n", ok ? "vm OK (sealed program, branch, refusal, seed dependence)" : "vm FAILED");
   return ok ? 0 : 1;
}
