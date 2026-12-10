#pragma once

#include "../Includes.h"

extern uintptr_t HyperionBase;

namespace Offsets
{
	static uintptr_t Name = 0x68;               // confirmed: pointer to std::string at inst+0x68
	static uintptr_t Children = 0x70;           // _Myfirst — children vector begin pointer
	static uintptr_t ChildrenEnd = 0x78;        // _Mylast  — children vector end pointer (past-the-end)
	static uintptr_t ClassDescriptor = 0x18;
	// ClassDescriptor points at the class descriptor struct; the class name
	// string pointer sits at ClassDescriptor+0x8. Kept as its own named
	// constant (instead of reusing a generic "Size" offset for an unrelated
	// field) so a future change to one doesn't silently affect the other.
	static uintptr_t ClassNameOffset = 0x8;
	static uintptr_t Size = 0x8;                // generic struct-size field, used elsewhere; distinct from ClassNameOffset above

	static uintptr_t ParentPointer = 0x60;      // parent Instance pointer (inst+0x60)
	static uintptr_t DataModelChildren = 0x98;  // DataModel flat instance list begin (dm+0x98)

	static uintptr_t RequireBypass = 0xBE0;

	static uintptr_t IsCoreScript = 0x1a0;
	static uintptr_t ModuleDetection = 0x1a0 - 0x4;

	static uintptr_t FakeDataModelPointer = 0x9B1EF88;
	static uintptr_t FakeDataModelToDataModel = 0x1F8;

	static uintptr_t ModuleScriptByteCode = 0x120;

	static uintptr_t ValueBase = 0xA0;
}