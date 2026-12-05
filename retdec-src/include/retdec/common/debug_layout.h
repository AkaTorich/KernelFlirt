/**
 * @file include/retdec/common/debug_layout.h
 * @brief Type layouts and variable type names from debug information, for
 *        naming structure fields and types in the decompiled output.
 */

#ifndef RETDEC_COMMON_DEBUG_LAYOUT_H
#define RETDEC_COMMON_DEBUG_LAYOUT_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "retdec/common/address.h"

namespace retdec {
namespace common {

/// One field of a structure/class layout, flattened: members of base classes
/// and nested structures are listed too, with their full access path
/// ("box.state") and offset from the start of the outer type.
struct DebugField
{
	std::uint64_t offset = 0;
	std::uint64_t size = 0;
	std::string path;
	/// Structure/class the field points to (layout key), else empty.
	std::string pointee;
	/// For an array field: size of one element (else 0) and the structure
	/// its elements point to, if they are pointers to one.
	std::uint64_t elemSize = 0;
	std::string elemPointee;
};

/// Type name -> its fields sorted by offset.
using DebugLayouts = std::map<std::string, std::vector<DebugField>>;

/// What debug information says about one parameter or local variable.
struct DebugVarType
{
	/// Type as written in the source, if it is a named type or a pointer to
	/// one (e.g. "cosmos::CosmosProcessor *", "HWND", "Kind"), else empty.
	std::string typeName;
	/// Structure/class/union the variable points to (layout key), else empty.
	std::string pointee;
	/// Number of pointer levels in the type (0 for a structure or enum).
	unsigned pointerLevel = 0;
};

/// Function start -> variable (debug) name -> type information.
using DebugVarTypes = std::map<Address, std::map<std::string, DebugVarType>>;

} // namespace common
} // namespace retdec

#endif
