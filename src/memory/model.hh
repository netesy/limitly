#pragma once
#include <cstdint>
#include <vector>

namespace LM::Memory {
// Shared by the compiler, persisted LIR and both runtime adapters.
enum class Ownership : uint8_t { Unspecified, Value, Owned, ReadBorrow, WriteBorrow };
// Parameter side-effect bits. Shared by ownership analysis and proof predicates.
enum ParameterEffect : uint8_t { Read = 1, Mutate = 2, Consume = 4, Retain = 8, Opaque = 16 };
struct FunctionEffects {
    // Unspecified means no proof, never permission to erase checks.
    std::vector<Ownership> parameters;
    Ownership result = Ownership::Unspecified;
    uint32_t borrowed_parameter = UINT32_MAX;
};

// Two region generations are the same invocation only when their ids match.
constexpr bool same_generation(uint64_t captured, uint64_t current) {
    return captured == current;
}

} // namespace LM::Memory