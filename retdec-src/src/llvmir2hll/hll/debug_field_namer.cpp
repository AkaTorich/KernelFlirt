/**
* @file src/llvmir2hll/hll/debug_field_namer.cpp
* @brief Implementation of DebugFieldNamer.
*/

#include <algorithm>

#include "retdec/llvmir2hll/hll/debug_field_namer.h"
#include "retdec/llvmir2hll/ir/add_op_expr.h"
#include "retdec/llvmir2hll/ir/array_type.h"
#include "retdec/llvmir2hll/ir/assign_stmt.h"
#include "retdec/llvmir2hll/ir/bit_shl_op_expr.h"
#include "retdec/llvmir2hll/ir/mul_op_expr.h"
#include "retdec/llvmir2hll/ir/cast_expr.h"
#include "retdec/llvmir2hll/ir/const_int.h"
#include "retdec/llvmir2hll/ir/deref_op_expr.h"
#include "retdec/llvmir2hll/ir/float_type.h"
#include "retdec/llvmir2hll/ir/function.h"
#include "retdec/llvmir2hll/ir/int_type.h"
#include "retdec/llvmir2hll/ir/pointer_type.h"
#include "retdec/llvmir2hll/ir/statement.h"
#include "retdec/llvmir2hll/ir/sub_op_expr.h"
#include "retdec/llvmir2hll/ir/var_def_stmt.h"
#include "retdec/llvmir2hll/ir/variable.h"
#include "retdec/llvmir2hll/support/visitors/ordered_all_visitor.h"

namespace retdec {
namespace llvmir2hll {

namespace {

/// Collects all assignments to variables in a function body.
class AssignmentCollector: private OrderedAllVisitor
{
public:
	std::map<ShPtr<Variable>, unsigned> counts;
	std::map<ShPtr<Variable>, ShPtr<Expression>> sources;

	void run(ShPtr<Function> func)
	{
		if (func->getBody())
			visitStmt(func->getBody());
	}

private:
	using OrderedAllVisitor::visit;

	void note(ShPtr<Variable> var, ShPtr<Expression> src)
	{
		if (!var)
			return;
		++counts[var];
		if (src)
			sources[var] = src;
	}

	virtual void visit(ShPtr<AssignStmt> stmt) override
	{
		if (auto var = cast<Variable>(stmt->getLhs()))
			note(var, stmt->getRhs());
		OrderedAllVisitor::visit(stmt);
	}

	virtual void visit(ShPtr<VarDefStmt> stmt) override
	{
		if (stmt->getInitializer())
			note(stmt->getVar(), stmt->getInitializer());
		OrderedAllVisitor::visit(stmt);
	}
};

ShPtr<Expression> skipCasts(ShPtr<Expression> e)
{
	for (unsigned i = 0; i < 16; ++i)
	{
		auto c = cast<CastExpr>(e);
		if (!c)
			break;
		e = c->getOperand();
	}
	return e;
}

std::uint64_t typeSize(ShPtr<Type> t, unsigned ptrSize);

bool constValue(ShPtr<Expression> e, std::int64_t& v)
{
	auto ci = cast<ConstInt>(skipCasts(e));
	if (!ci || ci->getValue().getMinSignedBits() > 63)
		return false;
	v = ci->getValue().getSExtValue();
	return true;
}

/// An address split into its parts: base + offset + index * scale.
struct AddressParts
{
	ShPtr<Expression> base;
	std::int64_t offset = 0;
	ShPtr<Expression> index;
	std::int64_t scale = 0;
};

/// Collects the terms of an address computation (additions, subtractions of
/// constants, multiplications/shifts by a constant). A pointer-typed addition
/// is scaled by the size of the pointed-to element.
bool collectTerms(
		ShPtr<Expression> e,
		std::int64_t scale,
		unsigned ptrSize,
		AddressParts& parts,
		unsigned depth)
{
	if (depth > 12)
		return false;
	e = skipCasts(e);

	std::int64_t c = 0;
	if (constValue(e, c))
	{
		parts.offset += scale * c;
		return true;
	}
	if (auto add = cast<AddOpExpr>(e))
	{
		auto lhs = add->getFirstOperand();
		auto rhs = add->getSecondOperand();
		if (auto pt = cast<PointerType>(add->getType()))
		{
			// The pointer operand is not scaled, the other one is.
			if (!isa<PointerType>(lhs->getType()))
				std::swap(lhs, rhs);
			auto elem = static_cast<std::int64_t>(typeSize(pt->getContainedType(), ptrSize));
			if (elem == 0)
				return false;
			return collectTerms(lhs, scale, ptrSize, parts, depth + 1)
					&& collectTerms(rhs, scale * elem, ptrSize, parts, depth + 1);
		}
		return collectTerms(lhs, scale, ptrSize, parts, depth + 1)
				&& collectTerms(rhs, scale, ptrSize, parts, depth + 1);
	}
	if (auto sub = cast<SubOpExpr>(e))
	{
		if (!constValue(sub->getSecondOperand(), c))
			return false;
		parts.offset -= scale * c;
		return collectTerms(sub->getFirstOperand(), scale, ptrSize, parts, depth + 1);
	}

	ShPtr<Expression> index;
	std::int64_t factor = 0;
	if (auto mul = cast<MulOpExpr>(e))
	{
		if (constValue(mul->getSecondOperand(), factor))
			index = mul->getFirstOperand();
		else if (constValue(mul->getFirstOperand(), factor))
			index = mul->getSecondOperand();
	}
	else if (auto shl = cast<BitShlOpExpr>(e))
	{
		if (constValue(shl->getSecondOperand(), factor) && factor >= 0 && factor < 16)
		{
			index = shl->getFirstOperand();
			factor = std::int64_t(1) << factor;
		}
	}
	if (index)
	{
		if (parts.index || factor <= 0)
			return false;
		parts.index = skipCasts(index);
		parts.scale = scale * factor;
		return true;
	}

	if (parts.base)
		return false;
	parts.base = e;
	return true;
}

bool splitAddress(ShPtr<Expression> e, unsigned ptrSize, AddressParts& parts)
{
	parts = AddressParts();
	return collectTerms(e, 1, ptrSize, parts, 0)
			&& parts.base && parts.offset >= 0;
}

std::uint64_t typeSize(ShPtr<Type> t, unsigned ptrSize)
{
	if (auto it = cast<IntType>(t))
		return it->getSize() == 1 ? 1 : it->getSize() / 8;
	if (auto ft = cast<FloatType>(t))
		return ft->getSize() / 8;
	if (isa<PointerType>(t))
		return ptrSize;
	return 0;
}

std::size_t pathDepth(const std::string& p)
{
	return std::count(p.begin(), p.end(), '.');
}

} // anonymous namespace

DebugFieldNamer::DebugFieldNamer(
		const common::DebugLayouts& l,
		const common::DebugVarTypes& v,
		unsigned ptrSize)
		: layouts(l), varTypes(v), pointerSize(ptrSize ? ptrSize : 4)
{
}

void DebugFieldNamer::startFunction(ShPtr<Function> func)
{
	endFunction();

	auto it = varTypes.find(func->getStartAddress());
	if (it == varTypes.end())
		return;
	funcVars = &it->second;

	for (const auto& p : func->getParams())
		params[p] = true;

	AssignmentCollector c;
	c.run(func);
	assignCount = std::move(c.counts);
	for (auto& s : c.sources)
	{
		if (assignCount[s.first] == 1)
			singleSource[s.first] = s.second;
	}
}

void DebugFieldNamer::endFunction()
{
	funcVars = nullptr;
	singleSource.clear();
	assignCount.clear();
	params.clear();
}

std::uint64_t DebugFieldNamer::sizeOfType(ShPtr<Type> type) const
{
	return typeSize(type, pointerSize);
}

/**
* Finds the field of @a type at @a offset best matching an access of
* @a accessSize bytes: one of the same size (the most nested one), else the
* smallest one that covers the access, else an element of an array field.
*/
bool DebugFieldNamer::findField(
		const std::string& type,
		std::uint64_t offset,
		std::uint64_t accessSize,
		bool preferOuter,
		FieldHit& hit) const
{
	auto lit = layouts.find(type);
	if (lit == layouts.end())
		return false;
	const auto& fields = lit->second;

	auto first = std::lower_bound(fields.begin(), fields.end(), offset,
			[](const common::DebugField& f, std::uint64_t o)
			{ return f.offset < o; });

	if (preferOuter)
	{
		// The address of a field: the outermost field starting there.
		const common::DebugField* outer = nullptr;
		for (auto i = first; i != fields.end() && i->offset == offset; ++i)
		{
			if (!outer || pathDepth(i->path) < pathDepth(outer->path))
				outer = &*i;
		}
		if (outer)
		{
			hit.path = outer->path;
			hit.size = outer->size;
			hit.pointee = outer->pointee;
			return true;
		}
	}

	const common::DebugField* best = nullptr;
	for (auto i = first; i != fields.end() && i->offset == offset; ++i)
	{
		const auto& f = *i;
		if (accessSize && f.size == accessSize)
		{
			// The outermost one: "prepared", not "prepared._Storage._Value".
			if (!best || best->size != accessSize
					|| pathDepth(f.path) < pathDepth(best->path))
				best = &f;
		}
		else if (!best || best->size != accessSize)
		{
			bool covers = f.size == 0 || accessSize == 0 || f.size >= accessSize;
			if (covers && (!best || (f.size && f.size < best->size)))
				best = &f;
		}
	}
	if (best && (best->size == 0 || accessSize == 0 || best->size >= accessSize))
	{
		hit.path = best->path;
		hit.size = best->size;
		hit.pointee = best->pointee;
		// A wrapper of a pointer (unique_ptr, ...) points where the pointer
		// inside it does.
		for (auto i = first; hit.pointee.empty() && i != fields.end()
				&& i->offset == offset; ++i)
		{
			if (i->size == best->size && !i->pointee.empty()
					&& i->path.compare(0, best->path.size(), best->path) == 0)
				hit.pointee = i->pointee;
		}
		if (best->elemSize && best->size != accessSize
				&& (accessSize == 0 || accessSize <= best->elemSize))
		{
			// The first element of an array member.
			hit.path += "[0]";
			hit.size = best->elemSize;
			hit.pointee = best->elemPointee;
		}
		return true;
	}

	// An element of an array member.
	for (auto i = fields.begin(); i != first; ++i)
	{
		const auto& f = *i;
		if (f.elemSize == 0 || offset >= f.offset + f.size)
			continue;
		std::uint64_t rel = offset - f.offset;
		if (rel % f.elemSize != 0
				|| (accessSize && accessSize > f.elemSize))
			continue;
		hit.path = f.path + "[" + std::to_string(rel / f.elemSize) + "]";
		hit.size = f.elemSize;
		hit.pointee = f.elemPointee;
		return true;
	}
	return false;
}

/**
* Finds an array field of @a type starting at @a offset whose elements are
* @a elemSize bytes long (for an access with a variable index).
*/
bool DebugFieldNamer::findArrayField(
		const std::string& type,
		std::uint64_t offset,
		std::uint64_t elemSize,
		FieldHit& hit) const
{
	auto lit = layouts.find(type);
	if (lit == layouts.end() || elemSize == 0)
		return false;
	for (const auto& f : lit->second)
	{
		if (f.offset == offset && f.elemSize == elemSize)
		{
			hit.path = f.path;
			hit.size = f.elemSize;
			hit.pointee = f.elemPointee;
			return true;
		}
	}
	return false;
}

/**
* Follows copies (variables assigned exactly once from a cast/copy of another
* variable) to the variable with debug information; null if there is none.
* The root must not be assigned (a parameter) or be assigned once.
*/
ShPtr<Variable> DebugFieldNamer::rootVariable(ShPtr<Variable> var) const
{
	for (unsigned i = 0; var && i < 8; ++i)
	{
		auto cnt = assignCount.find(var);
		unsigned n = cnt == assignCount.end() ? 0 : cnt->second;
		bool known = funcVars && funcVars->count(var->getName())
				&& !funcVars->at(var->getName()).pointee.empty();
		if (known && (n == 0 || (n == 1 && !params.count(var))))
			return var;

		auto src = singleSource.find(var);
		if (src == singleSource.end())
			return nullptr;
		var = cast<Variable>(skipCasts(src->second));
	}
	return nullptr;
}

/**
* The structure/class @a expr points to, as far as debug information and
* simple copies tell.
*/
std::string DebugFieldNamer::pointeeOf(ShPtr<Expression> expr, unsigned depth) const
{
	if (depth > 8 || !expr)
		return std::string();
	expr = skipCasts(expr);

	if (auto var = cast<Variable>(expr))
	{
		if (auto root = rootVariable(var))
			return funcVars->at(root->getName()).pointee;
		auto src = singleSource.find(var);
		if (src != singleSource.end())
			return pointeeOf(src->second, depth + 1);
		return std::string();
	}
	if (auto deref = cast<DerefOpExpr>(expr))
	{
		Access a;
		FieldHit hit;
		if (matchImpl(deref, a, hit, depth + 1)
				&& hit.size == pointerSize && !a.accessType)
			return hit.pointee;
	}
	return std::string();
}

bool DebugFieldNamer::match(ShPtr<DerefOpExpr> expr, Access& access) const
{
	FieldHit hit;
	return matchImpl(expr, access, hit, 0);
}

/**
* Recognizes an address computation like <tt>(T *)(v1 + 2008)</tt> as the
* address of a field (<tt>&this->engineLock</tt>).
*/
bool DebugFieldNamer::matchAddress(ShPtr<Expression> expr, Access& access) const
{
	if (!funcVars || !expr || !isa<PointerType>(expr->getType()))
		return false;
	auto inner = skipCasts(expr);
	if (!isa<AddOpExpr>(inner) && !isa<SubOpExpr>(inner))
		return false;
	FieldHit hit;
	return resolveAccess(inner, 0, true, access, hit, 0);
}

bool DebugFieldNamer::matchImpl(
		ShPtr<DerefOpExpr> expr,
		Access& access,
		FieldHit& hit,
		unsigned depth) const
{
	if (!funcVars || depth > 8)
		return false;

	auto ptrType = cast<PointerType>(expr->getOperand()->getType());
	if (!ptrType)
		return false;
	std::uint64_t accessSize = sizeOfType(ptrType->getContainedType());
	if (!resolveAccess(expr->getOperand(), accessSize, false, access, hit, depth))
		return false;
	if (accessSize && hit.size && hit.size != accessSize)
		access.accessType = ptrType->getContainedType();
	return true;
}

/**
* Resolves the address @a address (base + offset [+ index * scale]) to a field
* of the structure the base points to. A base may also be a variable assigned
* once from such an address (e.g. <tt>v5 = (char *)(v1 + 2056)</tt>).
*/
bool DebugFieldNamer::resolveAccess(
		ShPtr<Expression> address,
		std::uint64_t accessSize,
		bool addressOf,
		Access& access,
		FieldHit& hit,
		unsigned depth) const
{
	if (depth > 8)
		return false;

	AddressParts parts;
	if (!splitAddress(address, pointerSize, parts))
		return false;

	ShPtr<Expression> base = parts.base;
	std::int64_t offset = parts.offset;
	std::string pointee = pointeeOf(base, depth + 1);

	// A variable holding the address of a field: add up the offsets.
	for (unsigned i = 0; pointee.empty() && i < 4; ++i)
	{
		auto var = cast<Variable>(skipCasts(base));
		if (!var)
			return false;
		auto src = singleSource.find(var);
		if (src == singleSource.end())
			return false;
		AddressParts inner;
		if (!splitAddress(src->second, pointerSize, inner) || inner.index
				|| inner.base == base)
			return false;
		base = inner.base;
		offset += inner.offset;
		pointee = pointeeOf(base, depth + 1);
	}
	if (pointee.empty() || offset < 0)
		return false;

	access = Access();
	if (parts.index)
	{
		// An element of an array member with a variable index.
		if (!findArrayField(pointee, static_cast<std::uint64_t>(offset),
				static_cast<std::uint64_t>(parts.scale), hit))
			return false;
		access.index = parts.index;
	}
	else
	{
		if (addressOf && offset == 0)
			return false;
		if (!findField(pointee, static_cast<std::uint64_t>(offset),
				accessSize, addressOf, hit))
			return false;
	}
	access.path = hit.path;
	access.addressOf = addressOf;

	if (auto var = cast<Variable>(skipCasts(base)))
	{
		if (auto root = rootVariable(var))
		{
			access.base = root;
		}
		else
		{
			// A copy of another field (e.g. "v2 = this->engine").
			access.base = var;
			access.baseCast = pointee + " *";
		}
	}
	else if (auto inner = cast<DerefOpExpr>(skipCasts(base)))
	{
		access.base = inner;
	}
	else
	{
		return false;
	}
	return true;
}

/**
* The type to print in the declaration of @a var (a parameter or local of the
* current function), when debug information names it; else empty.
*/
std::string DebugFieldNamer::declarationType(ShPtr<Variable> var) const
{
	if (!funcVars || !var)
		return std::string();
	auto it = funcVars->find(var->getName());
	if (it == funcVars->end() || it->second.typeName.empty())
		return std::string();

	ShPtr<Type> t = var->getType();
	bool isPtrName = it->second.pointerLevel > 0;
	if (isa<PointerType>(t))
		return isPtrName ? it->second.typeName : std::string();
	if (auto it2 = cast<IntType>(t))
	{
		if (isPtrName)
			return it2->getSize() == pointerSize * 8 ? it->second.typeName : std::string();
		return it->second.typeName;
	}
	return std::string();
}

} // namespace llvmir2hll
} // namespace retdec
