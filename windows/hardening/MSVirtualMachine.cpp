#include "MSVirtualMachine.h"

namespace prismshade::windows::vm {
namespace {

// The sealed program computes a 64-bit value from the seed with a sequence of
// arithmetic a patcher has to reverse from the handler table, not from constants
// in .text. Kept short on purpose: it has to be auditable.
//
//   r1 = seed
//   r2 = 0x9E3779B97F4A7C15
//   r3 = 0xBF58476D1CE4E5B9
//   r1 ^= r3; r1 *= r2; r1 ^= r3; r1 >>= 17
//   r0 = r1 + 0x94D049BB133111EB
//
// Written as instructions rather than a loop so a dump has no control flow to
// follow, only a blob and its handlers.
const Instruction kSealed[] = {
   {static_cast<std::uint8_t>(Op::Move), 1, 0, 0, 0},                       // r1 = r0 (seed)
   {static_cast<std::uint8_t>(Op::MoveImmediate), 2, 0, 0, 0x9E3779B97F4A7C15ULL},
   {static_cast<std::uint8_t>(Op::MoveImmediate), 3, 0, 0, 0xBF58476D1CE4E5B9ULL},
   {static_cast<std::uint8_t>(Op::Xor), 1, 3, 0, 0},
   {static_cast<std::uint8_t>(Op::Multiply), 1, 2, 0, 0},
   {static_cast<std::uint8_t>(Op::Xor), 1, 3, 0, 0},
   {static_cast<std::uint8_t>(Op::ShiftRight), 1, 0, 0, 17},
   {static_cast<std::uint8_t>(Op::Move), 0, 1, 0, 0},
   {static_cast<std::uint8_t>(Op::Add), 0, 3, 0, 0},
   {static_cast<std::uint8_t>(Op::Return), 0, 0, 0, 0},
};

// Evaluated once by a build-time check; if the interpreter or this table changes,
// the constant in MSVirtualMachine.cpp must follow.
constexpr std::uint64_t mix(std::uint64_t seed)
{
   std::uint64_t value = seed ^ 0xBF58476D1CE4E5B9ULL;
   value *= 0x9E3779B97F4A7C15ULL;
   value ^= 0xBF58476D1CE4E5B9ULL;
   value >>= 17;
   return value + 0xBF58476D1CE4E5B9ULL;
}

} // namespace

namespace {
Fault gFault;
void fault(std::size_t pc, int reason) { gFault.pc = static_cast<int>(pc); gFault.reason = reason; }
}

const Fault &last_fault() { return gFault; }

const std::uint64_t kExpectedResult = mix(0x5EED5EED5EED5EEDULL);

const Instruction *sealed_program(std::size_t &count)
{
   count = sizeof(kSealed) / sizeof(kSealed[0]);
   return kSealed;
}

bool fingerprint(const void *data, std::size_t size, std::uint64_t &out)
{
   if (data == nullptr || size == 0 || size > (1u << 20)) return false;

   Instruction code[16]{};
   std::size_t at = 0;
   const auto emit = [&](Op op, int dst, int src, std::uint64_t imm = 0) {
      code[at++] = Instruction{static_cast<std::uint8_t>(op),
         static_cast<std::uint8_t>(dst), static_cast<std::uint8_t>(src), 0, imm};
      return static_cast<int>(at - 1);
   };
   const auto patch = [&](int index, int target) {
      code[index].immediate = static_cast<std::uint64_t>(
         static_cast<std::int64_t>(target - index - 1));
   };

   emit(Op::Move, 1, 0);                                       // pointer = seed
   emit(Op::MoveImmediate, 0, 0, 1469598103934665603ULL);
   emit(Op::MoveImmediate, 2, 0, size);
   emit(Op::MoveImmediate, 3, 0, 0);
   emit(Op::MoveImmediate, 4, 0, 1099511628211ULL);
   const int loop = static_cast<int>(at);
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
   patch(again, loop);
   const int tail = static_cast<int>(at);
   emit(Op::Return, 0, 0);
   patch(done, tail);

   return run(code, at, reinterpret_cast<std::uint64_t>(data), out, data, size);
}

bool run(const Instruction *program, std::size_t count, std::uint64_t seed,
   std::uint64_t &result, const void *memory, std::size_t memorySize)
{
   gFault = Fault{};
   if (program == nullptr || count == 0 || count > kMaxInstructions) { fault(static_cast<std::size_t>(-1), 1); return false; }

   std::uint64_t registers[kRegisters]{};
   registers[0] = seed;

   bool zero = false;
   std::size_t pc = 0;
   std::uint64_t steps = 0;
   // A branch loop is a corrupt program, not a hung one. The budget is per run, not
   // per instruction: one byte of the fingerprint costs ten instructions, so a
   // count-based allowance refused every buffer over ~108 bytes and the hardening
   // check killed the process at start-up.
   constexpr std::uint64_t kMaxSteps = 8ull * 1024 * 1024;
   const std::uint64_t budget = kMaxSteps;

   while (pc < count && steps++ < budget) {
      const Instruction &instruction = program[pc];
      if (instruction.dst >= kRegisters || instruction.src >= kRegisters) { fault(pc, 2); return false; }

      switch (static_cast<Op>(instruction.op)) {
         case Op::Halt:
            result = registers[0];
            return true;
         case Op::MoveImmediate:
            registers[instruction.dst] = instruction.immediate;
            break;
         case Op::Move:
            registers[instruction.dst] = registers[instruction.src];
            break;
         case Op::Add:
            registers[instruction.dst] += registers[instruction.src];
            break;
         case Op::Subtract:
            registers[instruction.dst] -= registers[instruction.src];
            break;
         case Op::Multiply:
            registers[instruction.dst] *= registers[instruction.src];
            break;
         case Op::Xor:
            registers[instruction.dst] ^= registers[instruction.src];
            break;
         case Op::And:
            registers[instruction.dst] &= registers[instruction.src];
            break;
         case Op::Or:
            registers[instruction.dst] |= registers[instruction.src];
            break;
         case Op::ShiftLeft:
            registers[instruction.dst] <<= (instruction.immediate & 63);
            break;
         case Op::ShiftRight:
            registers[instruction.dst] >>= (instruction.immediate & 63);
            break;
         case Op::Compare:
            zero = registers[instruction.dst] == registers[instruction.src];
            break;
         case Op::JumpIfZero:
         case Op::JumpIfNotZero: {
            const bool taken = static_cast<Op>(instruction.op) == Op::JumpIfZero ? zero : !zero;
            if (!taken) break;
            const auto displacement = static_cast<std::int64_t>(instruction.immediate);
            const auto next = static_cast<std::int64_t>(pc) + 1 + displacement;
            if (next < 0 || static_cast<std::uint64_t>(next) >= count) { fault(pc, 3); return false; }
            pc = static_cast<std::size_t>(next);
            continue;
         }
         case Op::Jump: {
            // Relative, like the conditional jumps: the lifter patches one target
            // form for every branch.
            const auto next = static_cast<std::int64_t>(pc) + 1
               + static_cast<std::int64_t>(instruction.immediate);
            if (next < 0 || static_cast<std::uint64_t>(next) >= count) { fault(pc, 4); return false; }
            pc = static_cast<std::size_t>(next);
            continue;
         }
         case Op::Load8: {
            const auto address = static_cast<std::uintptr_t>(
               registers[instruction.src] + instruction.immediate);
            const auto low = reinterpret_cast<std::uintptr_t>(memory);
            if (memory == nullptr || address < low || address - low >= memorySize) { fault(pc, 5); return false; }
            registers[instruction.dst] = *reinterpret_cast<const unsigned char *>(address);
            break;
         }
         case Op::Return:
            result = registers[0];
            return true;
         default:
            fault(pc, 6);
            return false;
      }
      ++pc;
   }

   fault(static_cast<std::size_t>(pc), 7);   // ran out of budget or off the end
   return false;
}

} // namespace prismshade::windows::vm
