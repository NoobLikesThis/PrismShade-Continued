#pragma once

#include <cstddef>
#include <cstdint>

// A small register machine used for code that should not exist as x64 in the
// image. Bytecode is data: a dump of .text shows the interpreter and a blob, and
// the blob means nothing without walking the handlers.
//
// This is the runtime half. The build-time half - lifting selected functions to
// bytecode - is separate; until it exists, programs are written by hand and live
// with the code they protect.
//
// Every operand is bounds-checked: a corrupted blob must return false, never run
// off the end of the register file or the program.
namespace prismshade::windows::vm {

enum class Op : std::uint8_t {
   Halt = 0,
   MoveImmediate = 1,   // dst = imm
   Move = 2,            // dst = src
   Add = 3,
   Subtract = 4,
   Multiply = 5,
   Xor = 6,
   And = 7,
   Or = 8,
   ShiftLeft = 9,       // dst <<= imm & 63
   ShiftRight = 10,
   Compare = 11,        // flags from dst - src
   JumpIfZero = 12,     // pc += imm (signed) when equal
   JumpIfNotZero = 13,
   Jump = 14,
   Load8 = 16,          // dst = byte at [src + immediate]
   Return = 15,         // out = r0, stop
};

// One instruction: opcode, two register indices, and a 64-bit immediate.
struct Instruction {
   std::uint8_t op = 0;
   std::uint8_t dst = 0;
   std::uint8_t src = 0;
   std::uint8_t reserved = 0;
   std::uint64_t immediate = 0;
};

static_assert(sizeof(Instruction) == 16, "one instruction, one 16-byte record");

constexpr std::size_t kRegisters = 8;
constexpr std::size_t kMaxInstructions = 4096;

// Runs `program` with the register file zeroed and r0 seeded with `seed`.
// `result` receives r0 on Return. False on a bad opcode, a register out of range,
// a jump outside the program, or a program that runs past the end.
// A Load8 is refused unless its address falls inside `memory .. memory+memorySize`.
// Bytecode never reads arbitrary process memory; the caller declares the window it
// is allowed to read.
bool run(const Instruction *program, std::size_t count, std::uint64_t seed,
   std::uint64_t &result, const void *memory = nullptr, std::size_t memorySize = 0);

// FNV-1a 64 of a buffer, computed by bytecode rather than by a C loop. The
// interpreter, the program and the reads are all data; the result is compared with
// a C reference by the caller, so a patched interpreter or program is caught.
bool fingerprint(const void *data, std::size_t size, std::uint64_t &out);

// Why the last run() returned false: instruction index and a small reason code.
struct Fault { int pc = -1; int reason = 0; };
const Fault &last_fault();

// The program sealed into this build, used where a fake value would let a patch
// through. Its result is compared with kExpectedResult in the hardening layer.
const Instruction *sealed_program(std::size_t &count);
extern const std::uint64_t kExpectedResult;

} // namespace prismshade::windows::vm
