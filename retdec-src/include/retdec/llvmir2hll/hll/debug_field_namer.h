/**
* @file include/retdec/llvmir2hll/hll/debug_field_namer.h
* @brief Names memory accesses after structure fields known from debug
*        information (e.g. @c this->engineLock instead of
*        <tt>*(int32_t *)(v1 + 2008)</tt>).
*/

#ifndef RETDEC_LLVMIR2HLL_HLL_DEBUG_FIELD_NAMER_H
#define RETDEC_LLVMIR2HLL_HLL_DEBUG_FIELD_NAMER_H

#include <cstdint>
#include <map>
#include <string>

#include "retdec/common/debug_layout.h"
#include "retdec/llvmir2hll/support/smart_ptr.h"

namespace retdec {
namespace llvmir2hll {

class DerefOpExpr;
class Expression;
class Function;
class Type;
class Variable;

class DebugFieldNamer
{
public:
	/// A memory access recognized as a field access.
	struct Access
	{
		/// What to emit in front of "->": a variable, or another (field)
		/// dereference.
		ShPtr<Expression> base;
		/// When non-empty, the base is emitted as "((baseCast)base)".
		std::string baseCast;
		/// Field path, e.g. "state.count" or "buf[2]".
		std::string path;
		/// When set, the access reads/writes a part of the field with
		/// another type: emitted as "*(accessType *)&base->path".
		ShPtr<Type> accessType;
		/// Variable index into the array field ending the path, if any.
		ShPtr<Expression> index;
		/// The address of the field is taken ("&base->path").
		bool addressOf = false;
	};

public:
	DebugFieldNamer(
			const common::DebugLayouts& layouts,
			const common::DebugVarTypes& varTypes,
			unsigned pointerSize);

	void startFunction(ShPtr<Function> func);
	void endFunction();

	bool match(ShPtr<DerefOpExpr> expr, Access& access) const;
	bool matchAddress(ShPtr<Expression> expr, Access& access) const;
	std::string declarationType(ShPtr<Variable> var) const;

private:
	struct FieldHit
	{
		std::string path;
		std::uint64_t size = 0;
		std::string pointee;
	};

	bool findField(
			const std::string& type,
			std::uint64_t offset,
			std::uint64_t accessSize,
			bool preferOuter,
			FieldHit& hit) const;
	bool findArrayField(
			const std::string& type,
			std::uint64_t offset,
			std::uint64_t elemSize,
			FieldHit& hit) const;
	bool resolveAccess(
			ShPtr<Expression> address,
			std::uint64_t accessSize,
			bool addressOf,
			Access& access,
			FieldHit& hit,
			unsigned depth) const;
	std::string pointeeOf(ShPtr<Expression> expr, unsigned depth) const;
	ShPtr<Variable> rootVariable(ShPtr<Variable> var) const;
	bool matchImpl(
			ShPtr<DerefOpExpr> expr,
			Access& access,
			FieldHit& hit,
			unsigned depth) const;
	std::uint64_t sizeOfType(ShPtr<Type> type) const;

private:
	const common::DebugLayouts& layouts;
	const common::DebugVarTypes& varTypes;
	unsigned pointerSize;

	/// Debug information about variables of the current function.
	const std::map<std::string, common::DebugVarType>* funcVars = nullptr;
	/// The only value assigned to a variable (variables assigned once).
	std::map<ShPtr<Variable>, ShPtr<Expression>> singleSource;
	/// Number of assignments of each variable of the current function.
	std::map<ShPtr<Variable>, unsigned> assignCount;
	/// Parameters of the current function.
	std::map<ShPtr<Variable>, bool> params;
};

} // namespace llvmir2hll
} // namespace retdec

#endif
