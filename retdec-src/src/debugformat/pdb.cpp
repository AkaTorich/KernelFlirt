/**
 * @file src/debugformat/pdb.cpp
 * @brief Common (DWARF and PDB) debug information representation library.
 * @copyright (c) 2017 Avast Software, licensed under the MIT license
 */

#define LOG_ENABLED false

#include <algorithm>
#include <functional>

#include "retdec/debugformat/debugformat.h"

namespace retdec {
namespace debugformat {

void DebugFormat::loadPdb()
{
	if (!_pdbFile)
		return;

	loadPdbTypes();
	loadPdbGlobalVariables();
	loadPdbFunctions();
}

void DebugFormat::loadPdbTypes()
{
	auto* ts = _pdbFile->get_types_container();
	for (auto& item : ts->types)
	{
		if (item.second)
		{
			types.insert(loadPdbType(item.second));
		}
	}
	for (auto& item : ts->types_fully_defined)
	{
		if (item.second)
		{
			types.insert(loadPdbType(item.second));
		}
	}
}

void DebugFormat::loadPdbGlobalVariables()
{
	auto* pdbGlobalVars = _pdbFile->get_global_variables();
	if (pdbGlobalVars == nullptr)
		return;

	for (auto& gvItem : *pdbGlobalVars)
	{
		auto& pgv = gvItem.second;

		std::string n = pgv.name;
		auto addr = retdec::common::Address(pgv.address);
		std::string name = n.empty() ? "glob_var_" + addr.toHexString() : n;
		if (!addr.isDefined())
			continue;
		retdec::common::Object gv(name, retdec::common::Storage::inMemory(addr));
		gv.type = loadPdbType(pgv.type_def);
		if (gv.type.getLlvmIr() == "void")
			gv.type.setLlvmIr("i32");
		globals.insert(gv);
	}
}

void DebugFormat::loadPdbFunctions()
{
	auto* pdbFunctions = _pdbFile->get_functions();
	if (pdbFunctions == nullptr)
		return;

	buildPdbTypedefNames();

	for (auto& f : *pdbFunctions)
	{
		if (f.second == nullptr)
			continue;

		retdec::pdbparser::PDBFunction *pfnc = f.second;

		retdec::common::Function fnc(pfnc->getNameWithOverloadIndex());

		fnc.setStartEnd(pfnc->address, pfnc->address + pfnc->length);
		fnc.setSourceFileName(_pdbFile->get_module_name(pfnc->module_index));

		auto* sym = _inFile->getFileFormat()->getSymbol(pfnc->address + 1);
		fnc.setIsThumb(sym && sym->isThumbSymbol());

		fnc.setIsVariadic(pfnc->type_def->func_is_variadic);

		// Calling convention recorded in the PDB. Only 32-bit x86 has several
		// (cdecl stays the default); x64 has one, whatever the record says.
		if (_inFile->getFileFormat()->isX86())
		{
			switch (pfnc->type_def->func_calltype)
			{
				case retdec::pdbparser::CV_CALL_NEAR_FAST:
					fnc.callingConvention.setIsFastcall();
					break;
				case retdec::pdbparser::CV_CALL_THISCALL:
					fnc.callingConvention.setIsThiscall();
					break;
				case retdec::pdbparser::CV_CALL_NEAR_STD:
					fnc.callingConvention.setIsStdcall();
					break;
				case retdec::pdbparser::CV_CALL_NEAR_PASCAL:
					fnc.callingConvention.setIsPascal();
					break;
				default:
					break;
			}
		}

		if (!pfnc->lines.empty())
		{
			fnc.setStartLine(pfnc->lines.front().line);
			fnc.setEndLine(pfnc->lines.back().line);
		}

		if (pfnc->type_def != nullptr)
		{
			fnc.returnType = loadPdbType(pfnc->type_def->func_rettype_def);
		}

		// Stack storage is matched by its offset alone (relative to the stack
		// pointer at function entry). Offsets from a base the PDB does not tie
		// to the entry stack pointer (RBP/R13/EBX/VFRAME-relative) would match
		// unrelated variables, so such variables keep name and type only.
		auto toStorage = [](const retdec::pdbparser::PDBLocalVariable& v)
		{
			switch (v.location)
			{
				case retdec::pdbparser::PDBLVLOC_REGISTER:
					return retdec::common::Storage::inRegister(v.register_num);
				case retdec::pdbparser::PDBLVLOC_ENTRY_STACK:
					return retdec::common::Storage::onStack(v.offset, v.register_num);
				default:
					return retdec::common::Storage::undefined();
			}
		};

		unsigned argCntr = 0;
		for (auto& a : pfnc->arguments)
		{
			retdec::common::Storage storage = toStorage(a);

			std::string n = a.name;
			std::string name = n.empty() ? std::string("arg") + std::to_string(argCntr) : n;
			retdec::common::Object newArg(name, storage);
			newArg.type = loadPdbType(a.type_def);
			fnc.parameters.push_back(newArg);
			auto vt = describePdbVarType(a.type_def);
			if (!vt.typeName.empty())
				varTypes[pfnc->address][name] = vt;
			++argCntr;
		}

		for (auto& lv : pfnc->loc_variables)
		{
			std::string name = lv.name;
			if (name.empty())
			{
				continue;
			}

			retdec::common::Storage storage = toStorage(lv);

			retdec::common::Object newLocalVar(name, storage);
			newLocalVar.type = loadPdbType(lv.type_def);
			fnc.locals.insert(newLocalVar);
			auto vt = describePdbVarType(lv.type_def);
			if (!vt.typeName.empty())
				varTypes[pfnc->address].emplace(name, vt);
		}

		fnc.setIsFromDebug(true);
		functions.insert( {fnc.getStart(), fnc} );
	}
}

namespace {

using namespace retdec::pdbparser;

/// Name of a structure, class, union or enumeration, else empty.
std::string pdbTypeName(PDBTypeDef* t)
{
	if (t == nullptr)
		return std::string();
	switch (t->type_class)
	{
		case PDBTYPE_STRUCT:
			return static_cast<PDBTypeStruct*>(t)->struct_name;
		case PDBTYPE_CLASS:
		{
			auto* n = static_cast<PDBTypeClass*>(t)->class_name;
			return n ? n : "";
		}
		case PDBTYPE_UNION:
		{
			auto* n = static_cast<PDBTypeUnion*>(t)->union_name;
			return n ? n : "";
		}
		case PDBTYPE_ENUM:
		{
			auto* n = static_cast<PDBTypeEnum*>(t)->enum_name;
			return n ? n : "";
		}
		default:
			return std::string();
	}
}

bool isPdbRecord(PDBTypeDef* t)
{
	return t && (t->type_class == PDBTYPE_STRUCT
			|| t->type_class == PDBTYPE_CLASS
			|| t->type_class == PDBTYPE_UNION);
}

/// Names the compiler gives to unnamed types; they mean nothing to a reader.
bool isAnonymousName(const std::string& n)
{
	return n.empty()
			|| n.find("<unnamed-") != std::string::npos
			|| n.find("<anonymous-") != std::string::npos
			|| n.find("__unnamed") != std::string::npos
			|| n.compare(0, 12, "anon_struct_") == 0;
}

PDBTypeDef* stripConst(PDBTypeDef* t)
{
	for (unsigned i = 0; t && t->type_class == PDBTYPE_CONST && i < 8; ++i)
		t = static_cast<PDBTypeConst*>(t)->const_utype_def;
	return t;
}

} // anonymous namespace

/**
 * Full definition of a forward-declared structure/class/union/enum (looked up
 * by its name); the type itself if it is already defined or has no name.
 */
retdec::pdbparser::PDBTypeDef* DebugFormat::resolvePdbForward(
		retdec::pdbparser::PDBTypeDef* type)
{
	type = stripConst(type);
	if (type == nullptr || type->is_fully_defined())
		return type;
	if (!isPdbRecord(type) && type->type_class != PDBTYPE_ENUM)
		return type;

	std::string name = pdbTypeName(type);
	if (name.empty())
		return type;
	auto* ts = _pdbFile->get_types_container();
	auto it = ts->types_byname.find(name);
	return it != ts->types_byname.end() && it->second ? it->second : type;
}

/**
 * Appends fields of @a type (members of its base classes included) to @a out.
 * Members that are structures themselves are expanded too, so a field nested
 * a few levels deep is found by its offset from the outer type.
 */
void DebugFormat::flattenPdbFields(
		retdec::pdbparser::PDBTypeDef* type,
		std::uint64_t base,
		const std::string& prefix,
		unsigned depth,
		std::vector<retdec::common::DebugField>& out)
{
	type = resolvePdbForward(type);
	if (!isPdbRecord(type) || depth > 8)
		return;

	auto* ts = _pdbFile->get_types_container();
	unsigned ptrSize = _inFile->getFileFormat()->getBytesPerWord();
	if (ptrSize == 0)
		ptrSize = 4;

	auto memberType = [ts](const PDBTypeFieldMember* m)
	{
		return m->type_def ? m->type_def : ts->get_type_by_index(m->type_index);
	};

	std::function<std::uint64_t(PDBTypeDef*)> sizeOf;
	sizeOf = [&](PDBTypeDef* t) -> std::uint64_t
	{
		t = stripConst(t);
		if (t == nullptr)
			return 0;
		switch (t->type_class)
		{
			case PDBTYPE_POINTER:
				return ptrSize;
			case PDBTYPE_BASE:
			{
				auto* b = static_cast<PDBTypeBase*>(t);
				return b->is_pointer ? ptrSize : b->size_bits / 8;
			}
			case PDBTYPE_ENUM:
			{
				auto* e = resolvePdbForward(t);
				return e && e->size_bytes > 0 ? e->size_bytes : 4;
			}
			case PDBTYPE_STRUCT:
			case PDBTYPE_CLASS:
			case PDBTYPE_UNION:
			{
				auto* d = resolvePdbForward(t);
				return d && d->size_bytes > 0 ? d->size_bytes : 0;
			}
			default:
				return t->size_bytes > 0 ? t->size_bytes : 0;
		}
	};

	std::vector<PDBTypeFieldMember*>* members = nullptr;
	std::vector<PDBTypeFieldMember*>* bases = nullptr;
	switch (type->type_class)
	{
		case PDBTYPE_STRUCT:
			members = &static_cast<PDBTypeStruct*>(type)->struct_members;
			bases = &static_cast<PDBTypeStruct*>(type)->struct_bases;
			break;
		case PDBTYPE_CLASS:
			members = &static_cast<PDBTypeClass*>(type)->class_members;
			bases = &static_cast<PDBTypeClass*>(type)->class_bases;
			break;
		case PDBTYPE_UNION:
			members = &static_cast<PDBTypeUnion*>(type)->union_members;
			break;
		default:
			return;
	}

	// Members of (non-virtual) base classes are accessed as if they were
	// declared in the derived class.
	if (bases)
	{
		for (auto* b : *bases)
		{
			if (b == nullptr || b->offset < 0)
				continue;
			flattenPdbFields(memberType(b), base + b->offset, prefix, depth + 1, out);
		}
	}

	for (auto* m : *members)
	{
		if (m == nullptr || m->name == nullptr || m->offset < 0)
			continue;

		PDBTypeDef* mt = stripConst(memberType(m));
		std::string name = m->name;
		bool anonymous = isAnonymousName(name);

		retdec::common::DebugField f;
		f.offset = base + m->offset;
		f.size = sizeOf(mt);
		f.path = prefix + name;

		auto pointeeName = [this, &sizeOf, ptrSize](PDBTypeDef* t) -> std::string
		{
			t = stripConst(t);
			if (t && isPdbRecord(resolvePdbForward(t)) && sizeOf(t) == ptrSize)
			{
				// A wrapper of one pointer (unique_ptr, ComPtr, ...). Records
				// cannot contain themselves, so this recursion ends.
				std::vector<retdec::common::DebugField> inner;
				flattenPdbFields(t, 0, std::string(), 0, inner);
				for (auto& f : inner)
				{
					if (f.offset == 0 && f.size == ptrSize && !f.pointee.empty())
						return f.pointee;
				}
				return std::string();
			}
			if (!t || t->type_class != PDBTYPE_POINTER)
				return std::string();
			auto* pt = resolvePdbForward(
					static_cast<PDBTypePointer*>(t)->ptr_utype_def);
			std::string n = pdbTypeName(pt);
			return isPdbRecord(pt) && !isAnonymousName(n) ? n : std::string();
		};
		f.pointee = pointeeName(mt);
		if (mt && mt->type_class == PDBTYPE_ARRAY)
		{
			auto* et = static_cast<PDBTypeArray*>(mt)->array_elemtype_def;
			if (et == nullptr)
				et = ts->get_type_by_index(static_cast<PDBTypeArray*>(mt)->array_elemtype_index);
			f.elemSize = sizeOf(et);
			f.elemPointee = pointeeName(et);
			if (f.elemSize && f.size == 0)
				f.size = f.elemSize * static_cast<PDBTypeArray*>(mt)->array_count;
		}

		// Members of unnamed structures/unions are reached directly.
		if (!anonymous)
			out.push_back(f);

		if (isPdbRecord(resolvePdbForward(mt)) && depth < 3)
		{
			flattenPdbFields(
					mt,
					base + m->offset,
					anonymous ? prefix : prefix + name + ".",
					depth + 1,
					out);
		}
	}
}

/**
 * Builds the flattened layout of @a type (and of the types its pointer fields
 * point to, two levels deep) unless it is already known.
 */
void DebugFormat::addPdbLayout(retdec::pdbparser::PDBTypeDef* type)
{
	std::vector<std::pair<PDBTypeDef*, unsigned>> work{{type, 0}};
	while (!work.empty())
	{
		auto item = work.back();
		work.pop_back();

		PDBTypeDef* t = resolvePdbForward(item.first);
		if (!isPdbRecord(t))
			continue;
		std::string name = pdbTypeName(t);
		if (isAnonymousName(name) || layouts.count(name))
			continue;

		std::vector<retdec::common::DebugField> fields;
		flattenPdbFields(t, 0, std::string(), 0, fields);
		std::stable_sort(fields.begin(), fields.end(),
				[](const retdec::common::DebugField& a,
						const retdec::common::DebugField& b)
				{ return a.offset < b.offset; });

		if (item.second < 2)
		{
			auto* ts = _pdbFile->get_types_container();
			for (auto& f : fields)
			{
				for (auto* p : {&f.pointee, &f.elemPointee})
				{
					if (p->empty() || layouts.count(*p))
						continue;
					auto it = ts->types_byname.find(*p);
					if (it != ts->types_byname.end() && it->second)
						work.push_back({it->second, item.second + 1});
				}
			}
		}

		layouts.emplace(name, std::move(fields));
	}
}

/**
 * The source-level type name of a variable when it is a named type or
 * a pointer to one; for pointers to structures/classes also builds their
 * layout.
 */
retdec::common::DebugVarType DebugFormat::describePdbVarType(
		retdec::pdbparser::PDBTypeDef* type)
{
	retdec::common::DebugVarType ret;
	PDBTypeDef* target = nullptr;
	unsigned level = 0;
	std::string spelling = spellPdbType(type, &target, &level);
	if (spelling.empty())
		return ret;

	auto td = _typedefFor.find(spelling);
	ret.typeName = td != _typedefFor.end() ? td->second : spelling;
	ret.pointerLevel = level;
	if (level == 1 && isPdbRecord(target))
	{
		ret.pointee = pdbTypeName(target);
		addPdbLayout(target);
	}
	return ret;
}

/**
 * Spelling of a named structure/class/union/enum type or a pointer to one
 * ("_FOO", "HWND__ *", "cosmos::Engine **"); empty for other types.
 */
std::string DebugFormat::spellPdbType(
		retdec::pdbparser::PDBTypeDef* type,
		retdec::pdbparser::PDBTypeDef** target,
		unsigned* pointerLevel)
{
	PDBTypeDef* t = stripConst(type);
	std::string stars;
	for (unsigned i = 0; t && t->type_class == PDBTYPE_POINTER && i < 4; ++i)
	{
		stars += "*";
		t = stripConst(static_cast<PDBTypePointer*>(t)->ptr_utype_def);
	}
	t = resolvePdbForward(t);

	std::string name = pdbTypeName(t);
	if (isAnonymousName(name))
		return std::string();

	if (target)
		*target = t;
	if (pointerLevel)
		*pointerLevel = static_cast<unsigned>(stars.size());
	return stars.empty() ? name : name + " " + stars;
}

/**
 * Finds the typedef names (S_UDT records) the source most likely used for
 * structures/enums and pointers to them: HWND for "HWND__ *", LIST_ENTRY for
 * "_LIST_ENTRY", PLIST_ENTRY for "_LIST_ENTRY *". A spelling with several
 * typedefs and no clear choice keeps its own name.
 */
void DebugFormat::buildPdbTypedefNames()
{
	_typedefFor.clear();
	auto* ts = _pdbFile->get_types_container();

	std::map<std::string, std::vector<std::string>> candidates;
	for (auto& td : ts->typedefs_byname)
	{
		if (td.second == nullptr || isAnonymousName(td.first))
			continue;
		std::string spelling = spellPdbType(td.second);
		if (spelling.empty() || spelling == td.first)
			continue;
		candidates[spelling].push_back(td.first);
	}

	auto stripTag = [](std::string n)
	{
		while (!n.empty() && n[0] == '_')
			n.erase(0, 1);
		if (n.compare(0, 3, "tag") == 0 && n.size() > 3)
			n.erase(0, 3);
		return n;
	};

	// Plain types first: pointer typedefs are chosen by them.
	for (auto& c : candidates)
	{
		if (c.first.back() == '*')
			continue;
		if (c.second.size() == 1)
		{
			_typedefFor[c.first] = c.second.front();
			continue;
		}
		std::string bare = stripTag(c.first);
		for (auto& n : c.second)
		{
			if (n == bare)
				_typedefFor[c.first] = n;
		}
	}
	for (auto& c : candidates)
	{
		if (c.first.back() != '*')
			continue;
		if (c.second.size() == 1)
		{
			_typedefFor[c.first] = c.second.front();
			continue;
		}
		std::string base = c.first.substr(0, c.first.find(' '));
		auto plain = _typedefFor.find(base);
		std::string plainName = plain != _typedefFor.end()
				? plain->second : stripTag(base);
		bool single = c.first.size() - base.size() == 2;  // " *"
		for (const char* prefix : {"P", "LP"})
		{
			if (!single)
				break;
			std::string want = prefix + plainName;
			if (std::find(c.second.begin(), c.second.end(), want) != c.second.end())
			{
				_typedefFor[c.first] = want;
				break;
			}
		}
	}
}

/**
 * Convert PDB type representation into common type representation.
 * @param type PDB type.
 * @return Common type representation.
 */
retdec::common::Type DebugFormat::loadPdbType(retdec::pdbparser::PDBTypeDef* type)
{
	if (type == nullptr)
	{
		return retdec::common::Type("i32");
	}
	auto t = retdec::common::Type(type->to_llvm());
	return t.isDefined() ? t : retdec::common::Type("i32");
}

} // namespace debugformat
} // namespace retdec
