#pragma once

#include "ast.hh"
#include "../backend/types.hh"
#include <vector>
#include <cstdint>
#include <string>
#include <memory>

namespace LM {
namespace Frontend {

/**
 * @brief Binary serializer for the Lymar AST (AST::Program and all nodes).
 *
 * Used as the base for a persistent parsed + type-checked module cache.
 * Format: tagged binary ("AST1" magic) with recursive node encoding.
 */
class ASTSerializer {
public:
    static std::vector<uint8_t> serialize(const std::shared_ptr<AST::Program>& program);
    static std::shared_ptr<AST::Program> deserialize(const std::vector<uint8_t>& buffer);
};

/**
 * @brief Binary serializer for TypeSystem state (user-defined types, aliases,
 *        frame/trait registries, scopes, error types).
 */
class TypeStateSerializer {
public:
    static std::vector<uint8_t> serialize(const TypeSystem& ts);
    static void deserialize(const std::vector<uint8_t>& buffer, TypeSystem& ts);
};

} // namespace Frontend
} // namespace LM
