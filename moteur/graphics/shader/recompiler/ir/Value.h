#pragma once

#include "common/assert.h"
#include "graphics/shader/recompiler/ir/Reg.h"
#include "graphics/shader/recompiler/ir/opcodes/ValueOpcodes.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {

class Block;
class Inst;

// Whether translations run the IR consistency checks (ValidateProgram, duplicate uses): debug builds, or
// KYTY_IR_VALIDATE in release. They only ever stop the emulator, and they were a fifth of a release
// translation's time (the first-encounter hitches).
bool ValidationEnabled();

// KYTY_PLAN_HEAP (LocalPlatform::PlanHeap: Windows, on with the weave; read at the first IR block, then kept):
// the IR's values on a heap of their own, every Inst's vectors (PlanAllocator) and the value blocks (PlanValues), and a
// plan's own vectors (PlanVector), the translations' as well as the plans', so each block goes back to the heap that
// made it. A shader plan sweep hands
// ~10,000 plans' IR to one table worker to free at once (a value block and a few hundred small vectors a plan); while it
// ran, a free of the GPU thread's own waited 20 ms for the process heap's lock. Off: today's calls.
// PlanStorageAllocate: a block from the plan heap, null when it is off (one it cannot make ends the process, as
// operator new does); PlanStorageFree: true when the plan heap took the block back, false when it is off.
void* PlanStorageAllocate(size_t bytes);
bool  PlanStorageFree(void* block);
// PlanValues' blocks of Inst: the plan heap's, else the aligned ::operator new / delete as before.
void* PlanBlockAllocate(size_t bytes);
void  PlanBlockFree(void* block);

// The IR's vectors' allocator: the plan heap when it is on, else std::allocator's own calls.
template <class T>
struct PlanAllocator {
	using value_type      = T;
	using is_always_equal = std::true_type;
	PlanAllocator() noexcept = default;
	template <class U>
	PlanAllocator(const PlanAllocator<U>& /*other*/) noexcept {}
	[[nodiscard]] T* allocate(size_t n) {
		static_assert(alignof(T) <= 16); // (the heap's blocks: 16-byte aligned)
		// (A count whose bytes overflow goes to std::allocator, which refuses it as it would.)
		if (n <= SIZE_MAX / sizeof(T))
			if (void* block = PlanStorageAllocate(n * sizeof(T))) return static_cast<T*>(block);
		return std::allocator<T>().allocate(n);
	}
	void deallocate(T* block, size_t n) noexcept {
		if (!PlanStorageFree(block)) std::allocator<T>().deallocate(block, n);
	}
	template <class U>
	bool operator==(const PlanAllocator<U>& /*other*/) const noexcept {
		return true;
	}
};

// A plan's own vectors (ResourcePlan's and its control flow's, ShaderIR.h) on the same allocator: a sweep's frees of
// a plan take no process-heap lock for them either. (ShaderInfo's stay std::vector: the renderer's module infos are
// of its type.)
template <class T>
using PlanVector = std::vector<T, PlanAllocator<T>>;

class Value {
public:
	Value() = default;
	explicit Value(Inst* value);
	explicit Value(ScalarReg value);
	explicit Value(VectorReg value);
	explicit Value(bool value);
	explicit Value(uint8_t value);
	explicit Value(uint16_t value);
	explicit Value(uint32_t value);
	explicit Value(uint64_t value);

	static Value F16(uint16_t bits);
	static Value F32(float value);

	[[nodiscard]] bool IsEmpty() const;
	[[nodiscard]] bool IsImmediate() const;
	[[nodiscard]] bool IsIdentity() const;
	[[nodiscard]] bool IsPhi() const;
	[[nodiscard]] Type GetType() const;

	[[nodiscard]] Inst*     Instruction() const;
	[[nodiscard]] Inst*     TryInstruction() const;
	[[nodiscard]] Inst*     ResolveInstruction() const;
	[[nodiscard]] Value     Resolve() const;
	[[nodiscard]] ScalarReg ScalarRegister() const;
	[[nodiscard]] VectorReg VectorRegister() const;
	[[nodiscard]] bool      U1() const;
	[[nodiscard]] uint8_t   U8() const;
	[[nodiscard]] uint16_t  U16() const;
	[[nodiscard]] uint32_t  U32() const;
	[[nodiscard]] uint64_t  U64() const;
	[[nodiscard]] uint16_t  F16Bits() const;
	[[nodiscard]] float     F32Value() const;

	bool operator==(const Value& other) const;

private:
	Type type = Type::Void;
	union {
		Inst*     inst;
		ScalarReg scalar_reg;
		VectorReg vector_reg;
		bool      imm_u1;
		uint8_t   imm_u8;
		uint16_t  imm_u16;
		uint32_t  imm_u32;
		uint64_t  imm_u64;
	};

	explicit Value(Type type, uint64_t bits);
};
static_assert(std::is_trivially_copyable_v<Value>);

template <Type type_>
class TypedValue: public Value {
public:
	TypedValue() = default;

	template <Type other_type>
	requires(TypesOverlap(type_, other_type))
	TypedValue(const TypedValue<other_type>& value): Value(value) {}

	explicit TypedValue(Value value): Value(value) {
		EXIT_IF(!AreTypesCompatible(value.GetType(), type_));
	}
};

using U1     = TypedValue<Type::U1>;
using U8     = TypedValue<Type::U8>;
using U16    = TypedValue<Type::U16>;
using U32    = TypedValue<Type::U32>;
using U64    = TypedValue<Type::U64>;
using F16    = TypedValue<Type::F16>;
using F32    = TypedValue<Type::F32>;
using U32F32 = TypedValue<Type::U32 | Type::F32>;

struct Use {
	Inst*  user    = nullptr;
	size_t operand = 0;

	bool operator==(const Use&) const = default;
};
// A value's uses (KYTY_PLAN_HEAP: PlanAllocator).
using UseList = std::vector<Use, PlanAllocator<Use>>;

class Inst {
public:
	explicit Inst(ValueOpcode opcode, uint64_t flags = 0);
	~Inst();

	Inst(const Inst&)            = delete;
	Inst& operator=(const Inst&) = delete;
	Inst(Inst&&)                 = delete;
	Inst& operator=(Inst&&)      = delete;

	[[nodiscard]] ValueOpcode             GetOpcode() const;
	[[nodiscard]] Type                    GetType() const;
	[[nodiscard]] bool                    MayHaveSideEffects() const;
	[[nodiscard]] bool                    HasUses() const;
	[[nodiscard]] size_t                  UseCount() const;
	[[nodiscard]] size_t                  NumArgs() const;
	[[nodiscard]] size_t                  NumPhiBlocks() const;
	[[nodiscard]] Value                   Arg(size_t index) const;
	[[nodiscard]] Block*                  PhiBlock(size_t index) const;
	[[nodiscard]] Block*                  Parent() const;
	[[nodiscard]] const UseList&          Uses() const;

	void SetParent(Block* block);
	void SetArg(size_t index, Value value);
	void AddPhiOperand(Block* predecessor, Value value);
	void ReplaceUsesWith(Value replacement, bool preserve = true);
	void ReplaceOpcode(ValueOpcode opcode);
	void Invalidate();
	// Invalidate without unlinking the uses: only when every value of the IR is destroyed together.
	void DropLinks();

	template <typename T>
	requires(sizeof(T) <= sizeof(uint64_t) && std::is_trivially_copyable_v<T>)
	[[nodiscard]] T Flags() const {
		T result {};
		std::memcpy(&result, &flags, sizeof(result));
		return result;
	}

	template <typename T>
	requires(sizeof(T) <= sizeof(uint64_t) && std::is_trivially_copyable_v<T>)
	void SetFlags(T value) {
		flags = 0;
		std::memcpy(&flags, &value, sizeof(value));
	}

private:
	void AddUse(Inst* used, size_t operand);
	void RemoveUse(Inst* used, size_t operand);
	void ClearArgs();

	ValueOpcode         opcode;
	uint64_t            flags;
	Block*              parent = nullptr;
	std::vector<Value, PlanAllocator<Value>>   args;
	std::vector<Block*, PlanAllocator<Block*>> phi_blocks;
	UseList                                    uses;
};

} // namespace Libs::Graphics::ShaderRecompiler::IR
