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

   // 5. FNV-1a 64 over a buffer, as bytecode against a C reference. Arithmetic,
   //    a loop, and reads confined to the buffer the caller declares.
   {
      std::vector<Instruction> code;
      std::vector<std::pair<int, int>> patches;
      auto emit = [&](Op op, int dst, int src, std::uint64_t imm = 0) {
         code.push_back(Instruction{static_cast<std::uint8_t>(op),
            static_cast<std::uint8_t>(dst), static_cast<std::uint8_t>(src), 0, imm});
         return static_cast<int>(code.size()) - 1;
      };

      emit(Op::Move, 1, 0);                        // r1 = seed (pointer)
      emit(Op::MoveImmediate, 0, 0, 1469598103934665603ULL);   // FNV offset basis
      emit(Op::MoveImmediate, 2, 0, 9);            // size
      emit(Op::MoveImmediate, 3, 0, 0);            // index
      emit(Op::MoveImmediate, 4, 0, 1099511628211ULL);         // prime

      const int loop = static_cast<int>(code.size());
      emit(Op::Compare, 3, 2);
      const int done = emit(Op::JumpIfZero, 0, 0);
      emit(Op::Move, 5, 1);
      emit(Op::Add, 5, 3);
      emit(Op::Load8, 6, 5);
      emit(Op::Xor, 0, 6);
      emit(Op::Multiply, 0, 4);
      emit(Op::MoveImmediate, 5, 0, 1);
      emit(Op::Add, 3, 5);
      const int again = emit(Op::Jump, 0, 0);
      patches.push_back({again, loop});

      const int tail = static_cast<int>(code.size());
      emit(Op::Return, 0, 0);
      patches.push_back({done, tail});

      for (const auto &patch : patches) {
         code[patch.first].immediate = static_cast<std::uint64_t>(
            static_cast<std::int64_t>(patch.second - patch.first - 1));
      }

      const std::string data = "123456789";
      std::uint64_t expected = 1469598103934665603ULL;
      for (unsigned char byte : data) {
         expected ^= byte;
         expected *= 1099511628211ULL;
      }

      std::uint64_t value = 0;
      const bool ran = run(code.data(), code.size(),
         reinterpret_cast<std::uint64_t>(data.data()), value, data.data(), data.size());
      ok = ok && ran && value == expected;
      if (!ran || value != expected) {
         std::printf("vm fnv failed: ran=%d got=%llu want=%llu fault pc=%d reason=%d\n",
            ran ? 1 : 0, static_cast<unsigned long long>(value),
            static_cast<unsigned long long>(expected), last_fault().pc, last_fault().reason);
      }
   }

   // 6. The hardening check hashes 256 bytes at start-up. That is 2,560 loop steps
   //    for a 17-instruction program; the old count-based budget refused it.
   {
      unsigned char sample[256];
      for (int index = 0; index < 256; ++index) sample[index] = static_cast<unsigned char>(index * 37 + 11);
      std::uint64_t reference = 1469598103934665603ULL;
      for (unsigned char byte : sample) {
         reference ^= byte;
         reference *= 1099511628211ULL;
      }
      std::uint64_t computed = 0;
      const bool ran = fingerprint(sample, sizeof(sample), computed);
      ok = ok && ran && computed == reference;
      if (!ran || computed != reference) {
         std::printf("vm fingerprint256 failed: ran=%d got=%llu want=%llu fault pc=%d reason=%d\n",
            ran ? 1 : 0, static_cast<unsigned long long>(computed),
            static_cast<unsigned long long>(reference), last_fault().pc, last_fault().reason);
      }
   }

   std::printf("%s\n", ok ? "vm OK (sealed program, branch, refusal, seed dependence)" : "vm FAILED");
   return ok ? 0 : 1;
}
