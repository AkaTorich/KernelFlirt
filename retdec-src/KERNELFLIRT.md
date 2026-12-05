# RetDec for KernelFlirt

Source: https://github.com/avast/retdec, commit `8be53bbd3d2cd0f550c0e98d3b31d9ee1366f304`
(v5.0-78, "Merge pull request #1220 from avast/LZ_MicrosoftCabinet").

All changes made here relative to that commit are in `kernelflirt-changes.patch`
(`git apply kernelflirt-changes.patch` on a clean checkout of the commit reproduces this tree).

What the changes do:

- Build: Visual Studio 2026, static CRT, Windows BCrypt instead of OpenSSL, UTF-8 manifest.
- Fast mode (`--select-decode-only`): decodes only the selected function and its callees.
- Calling conventions: pass-through arguments, x86 register conventions (fastcall/thiscall),
  callee-saved register saves are not taken for arguments; conventions from the PDB on x86.
- PDB: parameter and local names/locations (`S_LOCAL`, `S_DEFRANGE_*`, `S_FRAMEPROC`),
  typedef names (`S_UDT`), base classes and all field-list records of structures and classes.
- Output: readable C++ names (`juce::Thread::startThreadInternal`); memory accesses named
  after structure fields from the PDB (`this->engineLock`, `&this->sound`,
  `this->slots._Elems[i]`, `((Helper *)v20)->threadHandle`); parameter types as in the source
  (`cosmos::CosmosProcessor * this`, `HWND`).
- Fewer gotos: two branches forming one condition are joined into `&&` / `||`; small blocks
  reached from several places are duplicated (up to 10 statements, 16 copies per function)
  instead of being jumped to.

Build: `build-windows.cmd` (Visual Studio 2026, x64, static CRT, no OpenSSL); it copies
`retdec-decompiler.exe` to `..\retdec-bin\bin`. The source path must not contain non-ASCII
characters - map the folder to a drive letter first (`subst Z: <KernelFlirt folder>`).
