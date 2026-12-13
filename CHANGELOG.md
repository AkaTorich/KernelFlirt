# Changelog

## v2.4.2 — 2026-12-13

Licensing and packaging release. No changes to the debugger, the driver or the decompiler output.

### RetDec decompiler (`retdec\`)

- **License texts now ship with the decompiler.** `retdec\LICENSE`, `retdec\LICENSE-PELIB` and
  `retdec\LICENSE-THIRD-PARTY` are copied next to `retdec-decompiler.exe`.
- `THIRD-PARTY-LICENSES` states that KernelFlirt ships a modified RetDec built from `retdec-src\`
  (avast/retdec commit 8be53bbd); the changes are described in `retdec-src\KERNELFLIRT.md`.
- Removed `libcrypto-3-x64.dll` (OpenSSL). It was left over from the old RetDec build; the current
  `retdec-decompiler.exe` does not use it.

### Symbol engine (`KD\`)

- KernelFlirt now ships only the Debugging Tools files Microsoft lists as redistributable:
  `dbghelp.dll`, `symsrv.dll`, `srcsrv.dll`.
- `dbgcore.dll` is no longer bundled: dbghelp loads it from System32, where it is part of every Windows.
- `DbgModel.dll` is no longer bundled: only `dbgeng.dll` uses it, and KernelFlirt does not ship `dbgeng.dll`.
- Checked: PDB download from msdl.microsoft.com and symbol lookup (`kernelbase!CreateFileW`) work with
  only these three files; the minidump export of dbghelp resolves through the system `dbgcore.dll`.

### Build

- The GitHub build no longer runs on every push to `main`: only on a version tag (`v*`, which also
  publishes the release) or when started by hand.

## v2.4.1 — 2026-11-07

Bug-fix release: a full review of every component. No new features, no protocol changes —
the UI, console, relay and driver from this release work together exactly as in v2.4.0.

### Driver (`KernelFlirt.sys`)

- **Hang on driver load/unload and on `DbgPrint` while the hook is installed.** The inline hook replaces
  `KdpStub`, which used to swallow kernel debug-service traps (`int 2D`: print, load/unload symbols,
  command string). They were reported as a kernel breakpoint and the thread waited forever for the UI —
  e.g. `sc stop <any driver>` never returned. They are now skipped exactly like `KdpStub` does.
- **BSOD fixes**
  - `MmUnlockPages` on an MDL that was never locked (exception inside `MmProbeAndLockPages`).
  - `KTRAP_FRAME` of a terminating thread (kernel stack already gone) read/written by HW breakpoints.
  - Forged `PEB->Ldr` lists with kernel pointers dereferenced by module enumeration; a forged
    WoW64 loader ring could also spin the relay thread forever (now bounded).
  - Breakpoint in code running above `DISPATCH_LEVEL`: spin-lock acquire/IRP completion/MDL calls at
    that IRQL. Such hits are now stepped over transparently.
  - `NtQuerySystemInformation` hook copied up to 28 prologue bytes into a 14-byte buffer; a too-short
    decoded prologue was patched anyway; SIB `disp32`, `66 81` and `Jcc rel32` were mis-decoded.
  - `WRITE_REGISTERS` / `WRITE_RIP` could switch a user frame to `CS=0x10` (user code in ring 0) or a
    null `SS`; RFLAGS now only accepts user-modifiable bits.
  - Breakpoints are removed on driver unload (a leftover kernel `INT3` was fatal).
- **Breakpoints**
  - A second software breakpoint on the same address recorded `0xCC` as the original byte; removing
    one breakpoint no longer clears another one at the same address.
  - Slot is reserved before patching — a full table no longer leaves an untracked `INT3`/`DR7`/guard page.
  - Execute HW breakpoints: length forced to 1 byte and `RF` set on resume (it re-triggered forever).
  - Memory breakpoints add `PAGE_GUARD` to the page's own protection instead of forcing RWX/RW.
  - RIP/RSP changed while stopped (`WRITE_RIP`, `NewRip`) were lost on software breakpoints, so
    AntiDebug "skip call" hooks did not work.
- **Other**: device is accessible to elevated callers only (it exposed kernel read/write to every
  user); kernel handle for memory-breakpoint process handles; page protection restored after a failed
  write; address-range checks for `PROTECT_MEMORY`; cancel race on the pending `WAIT_DEBUG_EVENT` IRP;
  debug flags re-asserted without `DbgPrint`.

### Relay and loader

- Debugging a service left its `ImagePath` pointing at the `EB FE`-patched copy; deferred restore race.
- Command-channel context lived on the stack of a finished thread; TCP keep-alive; debug socket shut
  down on session end; overflow in `WRITE_FILE` length check; quoted/unquoted `ImagePath` parsing and
  environment variables; Unicode (Cyrillic) paths in `LOAD_DRIVER` and in `KfLoader`.
- `KfLoader`: existing service is re-pointed to the new driver copy; waits for `STOPPED` before deleting.

### UI

- Responses got shifted after a timeout (late reply consumed by the next request) — both channels are
  now dropped and the UI shows "Connection lost". Local mode uses a separate handle for debug events.
- Step Over/Out, Run to Cursor and plugin Continue/Step on threads parked by `SuspendThread`;
  Step Out from the middle of a function; WoW64 run/step over own breakpoints, Pause and Detach.
- 32-bit targets: first argument, call stack, SEH chain, thunks, `[expr]` in the command console.
- Assembler: `db`, `ret imm16`, `mov r64, imm64`, `[index*scale+disp]`.
- Cancel in input dialogs acted as OK; plugins never received `OnDebugEvent`; one failing plugin
  stopped event delivery to the others; thread-safety of the symbol cache and plugin API collections.

### Console (`KfConsole`)

- Conditional breakpoints never worked (`rcx!=0` was lexed as a symbol); comparisons and `&&`/`||` added.
- `g`/`p`/`o` from a software breakpoint re-executed the same `INT3`.
- Module/process entries were read with a 4-byte shift (struct packing).
- WoW64 stepping over `call`/`jmp`/`ret`, `p` on `ret`, `bc <n>` parsed as hex, huge `d`/`u` counts.

### Plugins

- Filters called `Continue()` on top of the host's own continue (double resume) — removed everywhere.
- x86 targets supported in ApiMonitor, NetworkMonitor, Themida, VulnHunter, StringDecryptor, AntiDebug.
- MCP server rejects cross-origin browser requests (any web page could drive the debugger).
- PeRebuilder IAT/ILT alignment and section header overwrite; GraphView fall-through edges and
  direct-`jmp` blocks; FLIRT CRC16 and `.pat` length parsing; MemoryScanner hang on "Full memory".

### Tools and tests

- `GeneratePatFiles`: symbol offset inside the section, fix-up sizes, standard `.pat` line format.
- New `tests/KfTestDriver` — a minimal driver that sums 1..1000 once per second, a safe target for
  kernel breakpoints. `Scripts/install_test_driver.ps1` installs it on the VM.
- New GitHub Actions workflow `build.yml`: builds everything on push, publishes a release on `v*` tags.

## v2.4.0 — 2026-05-28

### New Plugin: Converter

- **`ConverterPlugin`** — a Number Base Converter plugin under `samples/ConverterPlugin/`. Implements
  `IKernelFlirtPlugin` (`Name = "Converter"`, single-file ~330 LOC plugin). Registers a tab via
  `api.UI.AddToolPanel("Converter", panel)` plus a menu item `Send RIP to Converter`. Output goes
  to `bin\UI\plugins\ConverterPlugin.dll`; added to `$pluginProjects` in `build.ps1`.
- **Fields** (synchronised via a single `ulong _value` and a `_syncing` flag to avoid feedback):
  - `DEC` — integer (signed/unsigned depending on the toggle), or `double`/`float` when **Mode = Float**.
    Auto-detect for fractional input in Int mode: literals containing `.` / `e` / `NaN` / `Infinity`
    are parsed as IEEE-754 and their bits stored as the value.
  - `HEX` — width-padded hex, accepts `0x…`/`…h` prefix.
  - `OCT` — manual base-8 formatting/parsing (avoids `Convert.ToString` overflow on `ulong`).
  - `BIN` — full-width binary with 4-bit groups; accepts `0b…`, spaces and underscores as separators.
  - `ASCII` — read-only; each byte rendered as printable char or `.`.
  - `Bytes (LE)` — read-only; raw bytes in little-endian order (as they sit in memory).
  - `IEEE-754` — read-only; `BitConverter.UInt32BitsToSingle` (G9) for 32-bit, `UInt64BitsToDouble` (G17)
    for 64-bit. `(n/a)` for 8/16-bit widths.
- **Width selector** — radio buttons `8 / 16 / 32 / 64`. Switching truncates `_value` to the new width.
- **Mode selector** — `Int` / `Float`. In Float mode DEC mirrors the IEEE-754 view; on switching to
  Float at 8/16-bit width the plugin auto-promotes to 32-bit (IEEE-754 isn't defined for shorter widths).
  The `Signed` checkbox is disabled in Float mode.
- **Buttons**: `From RIP` (reads target registers, auto-detects WoW64 and switches to 32-bit),
  `From Address…` (reads N bytes from the target's virtual memory), `Byte Swap`
  (`BinaryPrimitives.ReverseEndianness` per width — canonical math, no input memory), `NOT`
  (bitwise complement within width), `Clear`.
- **No hardcoded colors anywhere in the plugin.** All controls render through the active KernelFlirt
  theme via `ApplyPluginResources` (`BgBrush` / `FgBrush` / `BorderBrush` / `AccentBrush` / `BgLightBrush`).
  The only visual override is `FontFamily = "Consolas"` for numeric fields — a local fallback if the
  theme hasn't set a global monospace font.
- **Icon**: new `src/ui/Resources/Icons/Plugins/converter.svg` in the same gradient/gloss style as the
  other plugin icons (LCD-display look with `0xFF` / `255` and conversion arrows). Registered as a
  `<Resource>` in `KernelFlirt.UI.csproj` and bound to the plugin name `Converter` in `_pluginIconMap`
  (`MainWindow.xaml.cs`).
- **Per-theme tab colors.** All 10 theme files (`themes/*.txt` + the deployed copies in
  `bin/UI/themes/`) gained `Color.Tab.Converter.Fg` / `.Bg`, picked to harmonise with each palette
  without colliding with existing plugin tabs:
  - default-dark: `#26C6DA` on `#1A2A30` · dracula: `#4DD0E1` on `#1F2E33`
  - hacker: `#FFD700` on `#1A1A0A` (amber on green neon)
  - ida-pro: `#5BB8B0` on `#202B2B` · long_night: `#80CBC4` on `#1F2E2C`
  - monokai: `#56B6C2` on `#1F2C2E` · ollydbg: `#26A69A` on `#1A2A28`
  - ollydbg-light: `#00838F` on `#E0F7FA` (the only light theme)
  - sakura: `#4DB6AC` on `#1A2828` · x64dbg: `#FFC107` on `#2E2818`

### Threads Tab — Freeze Indication

- **New `State` semantics**: the column now reflects the **debugger's** view, showing `RUNNING` or
  `SUSPENDED`. Toggling via the context-menu `Suspend` / `Resume` updates the indicator immediately
  (via `INotifyPropertyChanged` on `ThreadInfo.IsFrozen`).
- **New `OS State` column** preserves the previous mapping of `KTHREAD::State` →
  `Initialized` / `Ready` / `Running` / `Standby` / `Terminated` / `Waiting` / `Transition` /
  `DeferredReady`. The pair `SUSPENDED` + `Waiting` makes the typical
  attach → freeze → step workflow obvious (the thread is parked by the debugger while sitting in a
  WaitForSingleObject call inside ntdll, etc.).
- **Persistent across refreshes.** `MainViewModel` maintains a private `_frozenThreadIds` `HashSet<uint>`;
  `ApplyFrozenFlags()` is wired to `Threads.CollectionChanged`, so any `ReplaceAll` from
  `EnumThreads` (after attach, refresh, step, etc.) re-applies the frozen flags without losing the
  indicator. Cleared together with `Threads.Clear()` on detach/disconnect.
- **`ThreadInfo` upgrades**: implements `INotifyPropertyChanged`; new `IsFrozen` property; `StateText`
  now derives from `IsFrozen`; previous OS-level mapping preserved as `OsStateText` (used by the new
  column).

### Theme Fix: RadioButton

- **Added an implicit `Style` for `RadioButton`** in `src/ui/Themes/Dark.xaml` — previously WPF rendered
  the system-default control with a black dot/border that ignored theme colors, which was very visible
  inside plugin tabs (e.g. the Converter's size/mode selectors). The new template uses two `Ellipse`s
  with `DynamicResource` brushes (`BgBrush` / `BorderBrush` / `AccentBrush` / `BgLightBrush`), so the
  control follows the active theme everywhere it appears — both in the main UI and inside any
  plugin's WPF tree (since `ApplyPluginResources` remaps those brushes to `PluginXxxBrush`).

### Threads Tab — `OS State` Column

- New column **`OS State`** in the Threads grid, populated from `KTHREAD::State` (`Initialized` /
  `Ready` / `Running` / `Standby` / `Terminated` / `Waiting` / `Transition` / `DeferredReady`).
  The existing `State` column was retained but now shows the debugger's view (`RUNNING` /
  `SUSPENDED`). The pair `SUSPENDED + Waiting` makes the typical attach → freeze → step workflow
  obvious — the thread is parked by the debugger while sitting inside an ntdll `WaitForSingleObject`.
- Context menu items renamed `Suspend` / `Resume` → **`Freeze (Suspend++)`** / **`Unfreeze (Resume--)`**
  with tooltips clarifying that this is a per-thread `SuspendCount` change, not a global Run/Pause.
  Stopped users confusing `Resume` on the Threads tab with `F9 (Run)`.

### Thread-Switch / Step Reliability

A series of fixes to make the **attach → freeze a worker thread → switch to it → step / set BP → debug**
workflow stable. Several races and missing pieces had been silently breaking the flow:

- **`DriverComm.ReadRegisters` and `SingleStep` now retry 5×50 ms** before returning failure. For
  a thread that has been `KeSuspendThread`'d for a while, `KTHREAD::TrapFrame` is regularly paged
  out and the driver's `MmIsAddressValid` check returns `FALSE` on the first IOCTL. Touching the PTE
  is enough for the next try (~50 ms later) to succeed. Mirrors the policy in `KfClient.cs` (CLI).
- **TrapFrame keeper** — a 2-second `System.Threading.Timer` in `MainViewModel` that issues a silent
  `ReadRegisters` on every TID in `_frozenThreadIds`. This keeps the kernel-stack of long-suspended
  threads resident, so `Switch to Thread → Step` keeps working after the user lingers on the same
  frozen thread for minutes. Auto-starts on the first `Freeze`, stops when no frozen TIDs remain
  or on detach. Pattern mirrored from the CLI.
- **`SwitchThread` / `SuspendThread` now load registers synchronously** before navigating the
  disassembly. Previously `RefreshRegisters` was `async void`, so `NavigateToRip()` ran while
  `Registers` was still empty → `DisasmAddress` didn't change → the disasm view didn't move when
  the user switched to a frozen thread. New helper `ReloadActiveThreadAsync` awaits
  `Task.Run(_driver.ReadRegisters)` and only then calls `NavigateToRip` / `RefreshDisassembly`
  / `RefreshStack` / `RefreshCallStack`.
- **`SwitchThread` activates suspend-path** when switching to a frozen thread: sets
  `_isPausedViaSuspend = true` and `IsBreakState = true`, so subsequent Step Into/Over/Out go
  through `IOCTL_KF_SINGLE_STEP + ResumeThread + WAIT_DEBUG_EVENT` instead of pointless
  `ContinueDebugEvent` (which doesn't wake a `KeSuspendThread`'d thread). Symmetric logic in
  `SuspendThread`: if the freeze targets the currently selected thread and the debugger isn't
  already in break-state, the same flags are set.
- **`NavigateToRip` falls back between `RIP` and `EIP`** when looking up the instruction pointer
  in the `Registers` collection — fixes the case where a WoW64 process has a 64-bit register
  snapshot (e.g. thread parked on a 64-bit syscall boundary) but `Is32Bit == true` made
  `IpRegName` resolve to `EIP`.
- **Diagnostic log in `RefreshDisassembly`** when `ReadMemory` returns `null`. Now writes
  `Disassembly: ReadMemory failed at <addr>` (with a hint when the address is kernel-mode and
  the driver rejects it by design) to the Log tab, so the user sees *why* the disasm pane didn't
  update instead of just seeing it frozen.
- **`StepInto.Normal-path`: drain `SuspendCount` before `ContinueDebugEvent`.** New helper
  `DrainSuspendCount(tid)` calls `ResumeThread` up to 10 times (extra Resume calls on a thread
  with `SuspendCount == 0` are no-op in `KeResumeThread`). Without this, a thread sitting in
  `KfReportAndBlock` after a BP hit could not actually be stepped if its `SuspendCount` was > 0
  from earlier user-side `Freeze` or `Pause` — the kernel released it from the event wait but
  the scheduler kept it parked, no `STATUS_SINGLE_STEP` ever fired, and the UI reported
  `Step timed out` after 5 s. Now Step always nets the thread to `SuspendCount = 0` before
  releasing it, and **re-applies `SuspendThread` after the step event** if the thread was in
  `_frozenThreadIds` — so the user's Freeze state is preserved.
- **Step timeout raised 5 s → 15 s** in the same code path. With drain in place real steps
  complete in milliseconds, but the longer timeout helps when stepping under symbol resolution
  / first PDB download / heavy plugin event handlers.

### SDK / Plugins — Thread Switching API

- **New `IProcessApi.SwitchToThread(uint tid)`** in the SDK. Equivalent of the
  `Threads → Switch to Thread` context menu item: updates debugger focus, register / disassembly /
  stack / call-stack views to the given TID. Doesn't change its `SuspendCount` — purely a UI
  focus shift. Implemented in `ProcessApiAdapter` via an optional `Action<uint>` callback wired
  from `MainViewModel.AdapterFactory` to `SwitchThreadCommand.Execute`.
- **New tool `switch_thread`** in both `McpServerPlugin` and `AiAssistantPlugin`, exposing the
  above to LLM clients (Claude Code, Cursor, the in-app AI Assistant). Takes a single integer
  `tid`, validates that it exists in the current target's thread list, then calls
  `_api.Process.SwitchToThread`. Completes the `attach → list_threads → suspend_thread →
  switch_thread → step` flow over MCP/AI.

## v2.3.0 — 2026-05-24

### KfConsole — New Commands

#### Hardware & Memory Breakpoints

- **`ba <e|r|w><len> <addr>`** — hardware breakpoints / watchpoints via DR0-3. The driver's
  `IOCTL_KF_SET_BREAKPOINT` already accepted a `Type` (`KF_BP_HARDWARE`/`HW_WRITE`/`HW_READWRITE`)
  and a `Length` field; the CLI previously always sent `0` (software INT3). Mode `e` = execute,
  `w` = write watchpoint, `r` = read/write watchpoint; `len ∈ {1,2,4,8}`. Example: `ba w4 401000`.
- **`bm <addr> [size]`** — memory breakpoint (`KF_BP_MEMORY`, PAGE_GUARD-backed).
- **`bl` now tags each entry with its kind** (`<hw-e>`, `<hw-w>`, `<hw-rw>`, `<mem>`); software
  BPs stay untagged. `BpRec` gained a `Kind` field.
- The C# mirror struct `KF_SET_BP_IN.Reserved` was renamed to `Length` to match `kf_shared.h`,
  and `KfClient.SetBreakpoint` gained an optional `length` parameter.

#### Typed Memory Dumps & Strings

- **`dd` / `dw`** — DWORD / WORD dumps (4 per row / 8 per row).
- **`dp`** — pointer-sized dump (4 bytes on WoW64, 8 on x64) with symbol resolution per value.
- **`da` / `du`** — ASCII / UTF-16 string dump, stopping at NUL or the requested count.

#### Memory Search

- **`s <addr> <len> <pattern>`** — byte-pattern search over a region read with
  `IOCTL_KF_READ_MEMORY`. Patterns: hex bytes with `??` wildcards (`s 401000 1000 48 8b ?? c3`),
  quoted ASCII (`"MZ"`), or `L"unicode"`. Caps at 4 MB per call and 256 reported hits.

#### Memory Allocation & Protection

- **`.alloc <size> [prot]`** → `IOCTL_KF_ALLOC_MEMORY` (returns the new base address).
- **`.free <addr>`** → `IOCTL_KF_FREE_MEMORY`.
- **`.protect <addr> <size> <prot>`** → `IOCTL_KF_PROTECT_MEMORY` (prints the old protection).
- Protection accepts mnemonics (`rwx`, `rw`, `rx`, `r`/`ro`, `na`, `x`) or a raw hex value.

#### Execution & Inspection

- **`g <addr>`** — run-to-cursor: installs a temporary software BP at the target and continues,
  auto-removed in `OnDebugEvent` like Step Over/Out temps. (WoW64 prints a hint to use `bp` + `g`,
  since the KdTrap hook doesn't catch 32-bit exceptions.)
- **`k [frames]`** — call stack via frame-pointer (RBP/EBP) unwinding with symbol resolution.
  Accurate for classic prologues; approximate under FPO/leaf functions (a limitation of the
  method, not the driver).
- **`kmods`** — kernel module list (`IOCTL_KF_ENUM_KERNEL_MODULES`); new `KF_KERNEL_MODULE_ENTRY`
  mirror struct (ANSI names) and `KfClient.EnumKernelModules`.
- **`!peb`** — parses the target PEB (`IOCTL_KF_GET_PEB_ADDRESS` + memory read): `BeingDebugged`
  (red when set), `ImageBaseAddress`, `Ldr`, `ProcessParameters`, `NtGlobalFlag`. Picks the
  32-bit PEB layout for WoW64 targets, 64-bit otherwise.
- **`stats`** — inline-hook diagnostics (`IOCTL_KF_GET_HOOK_STATS`): call/BP/step counters,
  `KiDebugRoutine` addr/orig/now, `KdpStub`/`KdTrap` addresses, trace counters. New
  `KF_HOOK_STATS_OUT` mirror struct.
- **`suspend [tid]` / `resume [tid]`** — explicit `IOCTL_KF_SUSPEND_THREAD` / `RESUME_THREAD`
  (default to the current TID).

#### Coloring & Help

- All new commands emit colored output through the shared `Ansi` layer (gray addresses, orange
  values/bytes, yellow symbols, blue BP-kind tags, green/red status markers). Field labels in
  `!peb` and `stats` are cyan, matching register names in `r`. Everything still honors `color off`.
- `help` text and Tab-completion vocabulary updated with all new commands.

#### Not Included (host-side, not driver-backed)

- Symbol listing (`x module!pattern`) and `ln` rely purely on dbghelp, not a driver IOCTL.
- Inline assembler would need an encoder, not the driver.
- XMM/YMM registers — the driver's `KF_REGISTERS` only carries GPRs, segment selectors and
  DR0-3/6/7, so SIMD state isn't available to expose.

## v2.2.0 — 2026-05-20

### New Front-End: KfConsole

- **`KfConsole.exe` — a WinDbg/x64dbg-style console debugger** for the KernelFlirt driver. New project under `src/cli/`, ~2500 lines across `Program.cs`, `KfClient.cs`, `KfStructs.cs`, `Disasm.cs`, `Expr.cs`, `Symbols.cs`, `Ansi.cs`. Output goes to `bin\Console\KfConsole.exe`; `dotnet publish` (and `build.ps1`) copy `dbghelp.dll` + `symsrv.dll` + friends from `KD/` next to the EXE via `<Content>` items in the `.csproj` so PDB downloads from `msdl.microsoft.com` work out of the box.
- **REPL** with WinDbg-style prompt that shows live target state — PID, TID, arch (`x64`/`x86`), and status (`brk`/`run`). Connects either locally (`KfConsole.exe local` → opens `\\.\KernelFlirt`) or to a relay (`KfConsole.exe <host>[:<port>]`, default port 31337).
- **All major debugger flows** ported from the UI: `open` (relay-side `CreateProcess` + `EB FE`-patch + entry stop), `attach <pid>` (auto-detects WoW64 via `Peb32Address`), `detach`, `reset`.
- **25+ commands** covering registers (`r`/`r <name>`/`r <name>=<expr>`), memory (`d`, `dq`, `u`, `e`), breakpoints (`bp`, `bp ... if <cond>`, `bl`, `bc`), execution (`g`, `t`, `p`, `o`, `ss`, `wait`, `interrupt`), process inspection (`procs`, `mods`, `threads`, `tid`), anti-debug primitives (`ad clr_debug_port`, `ad clr_thread_hide`, `ad ntqsi on|off`, `ad spoof on|off`), and misc (`color`, `help`, `q`). Full reference in [docs/cli.md](docs/cli.md).

### Expression Evaluator

- **WinDbg-style expression parser** (`src/cli/Expr.cs`) accepted by every command that takes an address: hex literals (`0x...`, `1234h`, bare hex), registers (`rip`, `rsp+8`, `eax`, `r10`, full 64-bit and 32-bit aliases), symbols (`ntdll!NtCreateFile`, `module!Name`), pointer dereference (`[rsp]`, `[rax+8]`, `[rip+0x1234]`), arithmetic (`+ - * /`, parentheses, `<<`, `>>`, `&`, `|`, `^`). Numbers default to hex.
- **Conditional breakpoints**: `bp ntdll!NtCreateFile if rcx!=0`. After each hit the CLI evaluates the expression with the freshly-arrived register snapshot; if the result is 0, the thread is silently released via `ContinueDebugEvent(Run)` and no event is shown to the user.

### Symbol Resolution

- **dbghelp-based symbol service** (`src/cli/Symbols.cs`) ported from the UI's `Symbols.cs`. On `open`/`attach`, every loaded module is processed: the driver reads the target's PE-header via `IOCTL_KF_READ_MEMORY`, the CLI parses the Debug Directory and extracts the RSDS GUID + Age + PDB name, then `SymFindFileInPathW` locates the PDB locally or downloads it via the symbol server. `SymLoadModuleExW` is called with the resolved PDB path, and `SymGetModuleInfoW64` verifies that `SymType == Pdb` — strictly. No `module+offset` fallbacks: if a PDB is missing, that module simply produces no annotations rather than fake placeholder labels.
- **Disassembly with symbol annotations** — each `call`/`jmp`/`jcc` whose target resolves to a known symbol gets a green `; module!func` tail in the line. The current RIP is highlighted with a red `►`. Live symbol lookup also annotates qword dumps (`dq`), thread start addresses (`threads`), and breakpoint listings (`bl`).
- **`Iced.Intel`** is the underlying decoder; the same library backs the UI's disassembly view, so opcode parsing is consistent between GUI and CLI. The CLI uses `NasmFormatter` by default; can be swapped to `IntelFormatter`/`MasmFormatter` in `Disasm.cs` with a one-line change.

### Anti-Debug Primitives

- New commands route to the existing driver IOCTLs that originally backed the UI's Anti-Debug menu:
  - `ad clr_debug_port` → `IOCTL_KF_CLEAR_DEBUG_PORT` (zero `EPROCESS.DebugPort`).
  - `ad clr_thread_hide` → `IOCTL_KF_CLEAR_THREAD_HIDE` (clear `HideFromDebugger` on every thread of the target).
  - `ad ntqsi on|off` → `IOCTL_KF_INSTALL_NTQSI_HOOK` / `IOCTL_KF_REMOVE_NTQSI_HOOK` (spoof `SystemKernelDebuggerInformation` class 0x23).
  - `ad spoof on|off` → `IOCTL_KF_SPOOF_SHARED_DATA` (toggle `KUSER_SHARED_DATA.KdDebuggerEnabled` spoofing while keeping the kernel variable `TRUE` for `KdTrap`).

### Stepping

- **Native x64 Step Into/Over/Out** through the standard `ContinueDebugEvent` path when the thread is parked in `KfReportAndBlock`.
- **Native x64 suspend-path** (right after `open` when the thread sits on entry through `SuspendThread`): Step Into uses `IOCTL_KF_SINGLE_STEP` + `ResumeThread` to set TF in `KTRAP_FRAME` and release the thread; the resulting `STATUS_SINGLE_STEP` is caught by the background event listener.
- **WoW64 (x86)** — full parity with the UI's `Wow64SpinStep` ported. `t`/`p`/`o` all use the `EB FE` spin-trap mechanism since the KdTrap hook doesn't catch 32-bit exceptions. The current instruction is decoded with Iced (32-bit decoder), `[ip + size]` plus optional `jcc` branch target is used as the spin-trap landing set, EIP is polled across all threads of the process, byes are restored once a target lands.
- **Step Over** computes targets from `FlowControl`: `Next`/`Call`/indirect → `[ip + size]`; `ConditionalBranch` → `[ip + size, branch_target]`; unconditional `jmp` → `[branch_target]`.
- **Step Out** reads the return address from `[rsp]` (8 bytes) on x64 or `[esp]` (4 bytes) on WoW64.
- **Unified temp-BP model** for x64: each Step Over/Out places `BpRec` entries with `IsTemp = true` (visible in `bl` with `[temp]` tag). `OnDebugEvent` calls `ClearTempBreakpoints()` before user-visible processing, which removes them from both the driver and the local list. The same cleanup happens on the suspend-state path through `ReportSuspendStop`. WoW64 doesn't create temp records in `Sess.Breakpoints` at all — `Wow64SpinStep` restores bytes in place once the spin-trap is hit.

### TrapFrame Reliability

- **TrapFrame keeper thread** — every 2 seconds while the target is in suspend-state, `KfClient.ReadRegisters` is called silently on the current TID. This forces kernel-MM to touch the thread's kernel stack via `MmIsAddressValid`, preventing it from being paged out during a long idle on the prompt. Without it, `IOCTL_KF_SINGLE_STEP` and `IOCTL_KF_READ_REGISTERS` would intermittently return `STATUS_UNSUCCESSFUL` after a minute or two — the driver's `MmIsAddressValid` check fails because Windows pages out kernel stacks of long-suspended threads. Keeper stops on `detach` / `disconnect` / `quit`.
- **Retry policy** in `KfClient.ReadRegisters` / `WriteRegisters` / `SingleStep`: up to 5 attempts with 50ms delay between them. Catches transient page-out cases that the keeper occasionally misses (e.g. very first call right after entry stop).
- **Auto-`ReadRegisters` after `open`** — fills `Sess.LastRegs` immediately so the expression parser knows `rip`/`rsp`/etc. for the first command, and primes the TrapFrame page so subsequent IOCTLs succeed on the first try.

### Memory Write & Inline Edit

- **`e <addr> <hex bytes>`** — writes arbitrary bytes through the driver's `IOCTL_KF_WRITE_MEMORY`. Accepts either space-separated (`e 401570 90 90 c3`) or solid (`e 401570 9090c3`) hex. Works on RX `.text` pages via the same MDL-based path used by software BPs.

### Readline & History

- **`ReadLine.Reboot` 3.4.1** integrated for interactive line editing: `↑` / `↓` browse history, `Ctrl+R` reverse search, `Tab` completes commands by prefix from the built-in vocabulary, full emacs bindings (`Ctrl+A`/`E`/`K`/`W`). History persists across sessions in `%APPDATA%\KernelFlirt\history.txt`.
- **Pipe / redirect detection**: when `Console.IsInputRedirected == true`, the REPL falls back to plain `Console.ReadLine` so batch input (`type cmds.txt | KfConsole.exe`) works correctly.

### ANSI Coloring

- **Custom Iced output colorizer** (`src/cli/Ansi.cs`) — opcodes split by category (regular mnemonics blue, control-flow magenta), registers cyan, immediates orange, address column gray, symbol annotations yellow. RIP row marked with a red `►`.
- **Color across the whole CLI**: prompt (PID/TID cyan, state red/green, arch yellow), `r` (cyan names + orange values), `d` (gray addr + orange hex + green ASCII), `dq` (with yellow symbol if address resolves), `mods` / `procs` / `threads` (yellow names, cyan IDs), `bl` (red `[handle]` + magenta `if` + green expression), event banners (magenta `BP`/`STEP`/red `AV` + yellow symbol + cyan PID/TID), success/error markers (`✓`/`✗`).
- **`color [on|off]`** toggle. On by default, even when stdout is redirected — VT processing is enabled explicitly via `SetConsoleMode(ENABLE_VIRTUAL_TERMINAL_PROCESSING)` so it works on legacy consoles.

### Structures & Layout Fix

- **`KF_PROCESS_ENTRY` / `KF_MODULE_ENTRY` name reading** rewritten. The original `fixed char Name[260]` field in `unsafe struct` with `Pack = 1` produced a broken layout on the MSVC C# compiler — `p[1]` would read the second byte of the first UTF-16 character (always `0x00` for ASCII), and `GetName()` truncated every name to one character. Both structs now use `Pack = 8, Size = N` with explicit `NameOffset`/`NameMaxChars` constants, and `KfClient` reads the wide string with `Encoding.Unicode.GetString(buf, offset, length)` directly from the IOCTL response buffer. `EnumProcesses` and `EnumModules` return new `ProcEntry`/`ModEntry` records with pre-parsed `Name`.

### Solution & Build Integration

- `KernelFlirt.sln` updated with a `KfConsole` project entry.
- `build.ps1` builds the CLI alongside the rest of the suite (gated by `!$UIOnly`, so `-UIOnly` skips it the same way it skips driver/relay).
- Final `bin\Console\` layout: `KfConsole.exe`, `KfConsole.dll`, `Iced.dll`, `ReadLine.Reboot.dll`, plus the bundled `dbghelp.dll` + `symsrv.dll` + `dbgcore.dll` + `srcsrv.dll` + `DbgModel.dll` from `KD/`.

### Documentation

- New page [docs/cli.md](docs/cli.md) — full command reference, prompt syntax, symbol resolution flow, color palette, readline keys, worked example, known limitations.
- [docs/index.md](docs/index.md) and `mkdocs.yml` cross-link to the new page under User Guide.

## v2.1.0 — 2026-04-27

### Disassembly View — Stepping Latency

- **Stepping through straight code no longer re-renders the disassembly view.** Previously `RefreshDisassembly`'s fast path called `Instructions.NotifyReset()`, which forced `DisasmView.SetInstructions` to recreate all ~128 `Border` / `TextBlock` / `MnemonicCell` elements on every step. The fast path now raises a new `DisasmCurrentLineChanged` event; `MainWindow` subscribes to it and calls `DisasmControl.UpdateCurrentLine(rip)`, which walks the already-built `Border`s in `InstructionList.Items` and touches only two rows: the old RIP location and the new one. The only mutations on each row are `Border.Background` (`CurrentLineColor` ↔ `BpLineColor` ↔ `Transparent`) and optionally a `Run("●")` in the BP column. No `ReadMemory`, no `Disassemble`, no `AnnotateInstructionsWithSymbols` — step latency drops from tens of milliseconds to a couple of milliseconds.
- **Auto-scroll on step is now conservative.** The view scrolls to the new RIP only if the row is actually outside the visible region (`ViewportHeight` check). Previously every step nudged the scrollbar; now the view stays put as long as the RIP remains visible.
- **Breakpoint changes in the visible window also avoid re-render.** `UpdateCurrentLine` additionally maintains the `●` BP marker in column 0 by adding/removing the `Run` in `TextBlock.Inlines`. This lets the fast path handle cases where the BP set changes during a step — most notably `RunToCursor`, which deletes the temp BP inside `OnDebugEvent` right before `RefreshDisassembly` runs. Previously any change to the `Breakpoints` collection that touched a visible row triggered `NotifyReset` → full re-render.
- **Full refresh still happens** in the natural cases: `call` out of the current window, `ret` out, `Step Out` to an address outside the window, `Run to Cursor` to an address outside the window, or any navigation past the 128-instruction window. `RefreshDisassembly` falls back to the slow path (`ReadMemory` + `Disassemble` + `Instructions.ReplaceAll` → `CollectionChanged` → `SetInstructions`). Registers, stack, and hex dump are unchanged in this release — they continue to refresh on every step via `OnDebugEvent`.

### Step Out / Run to Cursor — Suspend-Path Fix

- **`StepOut` and `RunToCursor` did not work from a suspend-path stop (entry-point break).** The native-64-bit branch of both methods called `StartDebugListener()` + `ContinueDebugEvent(...)`, which only wakes a thread that is already blocked inside `KfReportAndBlock`. After an entry-point stop via the `EB FE` spin loop the thread is physically suspended through `SuspendThread` (`_isPausedViaSuspend == true`); `Continue` does nothing — the thread never reaches the temp BP, and the `WAIT_DEBUG_EVENT` IRP hangs forever. Both methods now use the same branch already present in `Run` (lines ~3091–3106): when `_isPausedViaSuspend && !Is32Bit`, after the temp BP is installed they call `ResumeThread` instead of `ContinueDebugEvent` and clear `_isPausedViaSuspend`. The thread is then released by the scheduler, hits the BP, goes through the hook → `KfReportAndBlock` → listener → `OnDebugEvent` as usual. After the first hit subsequent commands (StepIn, StepOut, RunToCursor, Run) fall back to the normal `Continue` path.

### Notes

- **No driver changes in this release.** All edits are in `src/ui/Controls/DisasmView.xaml.cs`, `src/ui/ViewModels/MainViewModel.cs`, and `src/ui/MainWindow.xaml.cs`. `KernelFlirt.sys` is binary-identical to v2.0.0.
- Registers (`Registers.ReplaceAll`), stack (`RefreshStack`), hex dump (`HexData` when `HexAddress` is set), and plugin filters are unchanged: every step still pushes fresh values through `OnDebugEvent`.

## v2.0.0 — 2026-04-27

### Stepping Regression Fix (CRITICAL)

- **Single-step on x64 native targets stopped working** after the relay switched to `EB FE`-based entry-point synchronization (v1.9.1). When the entry was reached, the UI suspended the thread via `SuspendThread` and set `_isPausedViaSuspend = true` (line 860 of `MainWindow.xaml.cs`), but a leftover line 1017 (`if (!Is32Bit) _isPausedViaSuspend = false;`) — written for the older INT3-based entry-stop flow — unconditionally cleared the flag for native 64-bit. As a result `StepIn` for x64 always took the `Continue + WaitDebugEvent` branch, which only works when the thread is blocked inside `KfReportAndBlock`. The thread was suspended at the OS scheduler level, so `Continue` had nothing to wake, TF was never written into the thread's `KTRAP_FRAME`, no `STATUS_SINGLE_STEP` ever fired, and the UI's `WaitDebugEvent` timed out after 5 s on every step. The stale comment on line 1017 has been removed; `_isPausedViaSuspend` now correctly retains the value set by the calling code (`true` for the EB FE entry path and WoW64 attach, `false` for INT3 stops).
- **New `StepIn` branch for `_isPausedViaSuspend && !Is32Bit`** — when the thread is suspended via `SuspendThread`, `Continue + Wait` is replaced with `IOCTL_KF_SINGLE_STEP` (force-sets the TF bit at `KTRAP_FRAME + 0x178`) → `ResumeThread` → `WaitDebugEvent`. After the first `STATUS_SINGLE_STEP` the thread is sitting in `KfReportAndBlock`, so `_isPausedViaSuspend` is reset to `false` and subsequent steps go through the normal `Continue + Wait` path.

### Driver: IOCTL Validation

- **`IOCTL_KF_ALLOC_MEMORY` (CRITICAL)** — added an upper bound (100 MB) on the user-supplied `reqSize`. Previously a forged `reqSize = 0xFFFFFFFFFFFFFFFF` from usermode was passed straight into `ZwAllocateVirtualMemory`, producing a kernel-side commit-charge DoS or OOM.
- **`IOCTL_KF_FREE_MEMORY` (HIGH)** — handler now returns the real `NTSTATUS` from `ZwFreeVirtualMemory` instead of unconditionally `STATUS_SUCCESS`. SDK/UI clients can now distinguish a successful free from a failure on an invalid base.
- **`KfWriteMemory` canonical-range check (HIGH)** — `KfReadMemory` already rejected addresses outside the x64 user-mode canonical range, but `KfWriteMemory` did not. A non-PID-4 caller could pass `Address >= 0xFFFF800000000000` and reach `ZwProtectVirtualMemory` against a kernel page → `ATTEMPTED_WRITE_TO_READONLY_MEMORY` bugcheck. Same canonical bound + integer-overflow guard on `Address + Size` now applied symmetrically to both read and write paths.

### Driver: System-Information Buffers

- **`kmodules.c` (HIGH)** — `STATUS_INFO_LENGTH_MISMATCH` retry path now caps `returnLength` at 16 MB. A forged or pathological `returnLength` from `ZwQuerySystemInformation` previously could trigger an integer overflow on `returnLength + 0x1000` and request an enormous nonpaged allocation.
- **`process.c` and `threads.c` (MEDIUM)** — same upper bound (64 MB) applied to the `SystemProcessInformation` retry loop in both files.

### Driver: NtQuerySystemInformation Hook

- **`g_NtQsiOrigBytes` initializer (LOW)** — explicitly zero-initialised so the buffer cannot accidentally contain stale bytes from a previous installation if static layout assumptions ever change.
- **RIP-relative `disp32` bound fixed (LOW)** — the previous range check (`newDisp > 0x7FFFFFFF || newDisp < -0x7FFFFFFF`) excluded `INT32_MIN` (`-0x80000000`), which is a valid signed 32-bit displacement. Bound corrected to the full `[-0x80000000, 0x7FFFFFFF]` range.

### Driver: Register Editing Safety

- **`KfWriteRegisters` segment-selector and canonical-address validation (MEDIUM)** — usermode clients with `SeDebugPrivilege` could supply arbitrary CS/SS values and non-canonical RIP/RSP, which on `IRET` from the trap caused `#GP`/`#SS` and a kernel BSOD. CS is now restricted to `0x10` (kernel code), `0x33` (user x64) or `0x23` (user x86/WoW64); SS to `0x18` (kernel data), `0x2B` (user data) or `0x00`; RIP/RSP must be canonical (bits 47..63 either all-zero or all-one). Anything else is rejected with `STATUS_INVALID_PARAMETER` before touching the trap frame.
- **`KfWriteRip` canonical-address validation (MEDIUM)** — same canonical range check on `NewRip` and (when `KF_WRIP_SET_RSP` is set) `NewRsp`. Prevents a non-canonical RIP from reaching `IRET`.

### Driver: Breakpoint Subsystem

- **`KfSetMemoryBreakpoint` page-guard rollback (MEDIUM)** — when all 256 BP slots are exhausted and `KfFindFreeSlot` returns `-1`, the function previously returned `STATUS_INSUFFICIENT_RESOURCES` without restoring the page protection. The target process was left with a stuck `PAGE_GUARD` on the address — every subsequent access raised `STATUS_GUARD_PAGE_VIOLATION` for the lifetime of the process. Now the original `oldProtect` is reapplied via a fresh `ZwProtectVirtualMemory` call before returning.
- **`KfBpInit` atomic initialization (LOW)** — replaced the unsynchronized `if (!g_BpInitialized) { ... g_BpInitialized = TRUE; }` pattern with a 3-state `InterlockedCompareExchange` machine (`0` → `1` → `2`). Two parallel IOCTLs racing to install the very first breakpoint can no longer both call `KeInitializeSpinLock` on the same lock object. The legacy `g_BpInitialized` symbol is preserved as a macro alias for `KfFindSwBpOrigByte` / `KfFindAnySwBpOrigByte` / `KfRemoveAllBreakpoints`.

### UI: Build Warnings

- **`MainWindow.IsMouseOver(FrameworkElement)` renamed to `IsMouseOverElement` (CS0108)** — the local helper was hiding the inherited `UIElement.IsMouseOver` property. Renamed at all six call sites; UI now builds clean (zero warnings, zero errors).

### Notes

- **No changes to the hot exception-handler path** in `debughook.c` (`KfDebugHandler`, `KfReportAndBlock`, IRP cancel/complete cycle, BP/SS/AV branches, `g_DebugEvent` / `g_StepPast` / `g_Transparent`). Several latent races exist in the multi-threaded-target case (single shared `g_DebugEvent`, single `g_ContinueMode` / `g_ContinueFlags` / `g_ContinueNewRip`-`Rsp` reused across threads) but require a synchronization redesign rather than a point patch and were intentionally left for a follow-up. See `docs/known_issues.md` if/when added.

## v1.9.1 — 2026-04-22

### Process Launch (Relay-side entry-point patch)

- **Relay now patches the entry point** before returning from `CreateRemoteProcess`. Previously the UI had to read the exe's entry-point bytes through the driver right after `CREATE_SUSPENDED`, but `.text` pages are demand-loaded, so `ReadMemory` came back empty and we fell through to a poll-attach that stopped somewhere deep in `wow64cpu!` instead of the real entry.
- Patch is always a 2-byte `EB FE` spin loop (both 32-bit and 64-bit). INT3 doesn't survive Windows 10's optimized exception dispatch before our driver is attached — the process would just terminate with `STATUS_BREAKPOINT (0x80000003)`. The spin loop is ugly but reliable: the UI resumes the thread, polls IP until it sits on entry, suspends, then restores the original bytes.
- New `KF_CREATE_PROCESS_OUT` fields: `EntryPointAddress`, `EntryOriginalBytes[2]`, `EntryPatchBytes`, `EntryIs32Bit`.
- **File on disk is not touched** — everything goes through `WriteProcessMemory` under `VirtualProtectEx(PAGE_EXECUTE_READWRITE)`. The image-mapped page triggers a copy-on-write fault resolved synchronously by the kernel.

### Driver Safety Tightened

- `MmIsAddressValid` probe (introduced in v1.9.0) replaced with a canonical-address-range check. `MmIsAddressValid` rejects valid-but-paged-out user-mode pages, which broke reading `.text` right after entry — `MmCopyVirtualMemory` handles those pages correctly via demand-paging. The canonical check still blocks the obviously-bogus addresses (`0x0000ffed00b86000`-style) that used to bugcheck the VM.

### Disassembly

- **Fast-path `RefreshDisassembly` now syncs BP markers too.** When RIP fell inside the current window, the fast path only toggled `IsCurrentInstruction`; newly set breakpoints stayed invisible in the view until you navigated away. Now every visible row's `HasBreakpoint` is recomputed from the `Breakpoints` list on each refresh.

### Hex Dump

- **Non-printable byte replacement changed** from `.` (low dot, easily lost between rows at high zoom) to `·` (middle dot — centered on the glyph, visible at every zoom level).
- **Row height dropped in favour of padding.** Fixed `Border.Height = fontSize × 1.3/1.5` made adjacent glyphs touch at large zoom levels; replaced with natural WPF row-height + 2 px vertical padding on the row border.

### Appearance Window

- **Theme-aware tree text.** TreeView items (`General`, `Disassembly`, `Stack` …) and their expanded leaves read their `Foreground` from a new `AppearanceTextBrush` theme key. Previously the default `ContentPresenter` ignored the inherited `TreeViewItem.Foreground` and showed black text on the dark panel. Each of the 10 shipped themes got a colour picked to match its palette.
- **Preview foreground falls back to `FgBrush`** when no color is entered, so `Example Text` stays readable after the dialog opens without a selection.

### Font / Layout Persistence Fix

- **Panel fonts now applied *before* persisted layout.** `ApplyLineFontSize` scales column widths by `LineFontSize / 11`, so applying layout before fonts meant the saved widths got stomped by a subsequent font change. Order is now `ApplyPanelFonts → ApplyPersistedLayout`.
- **Row/Column splitter ratios restored as a pair.** Only setting one side of a paired `GridSplitter` (e.g. `TopRow` but not `BottomRow`) mixed star + auto units and ended up with one row collapsed to zero. Top+Bottom rows, top Disasm↔Registers columns, and bottom HexDump↔Stack columns are now applied only when both sides of the pair have a value.
- `IsBreakState = true` now set after the EB FE polling path so register editing and flag-toggle clicks work on the very first break (previously greyed out until the user stepped once).

### Command-Line Tools

- `KfLoader.exe` with no arguments defaults to `load` (already shipped in v1.9.0, reaffirmed as the documented behaviour).

## v1.9.0 — 2026-04-21

### Command Console

- **OllyDbg/x64dbg-style command bar** at the bottom of the main window (above the status bar).
- **Commands**: `g`/`go`/`run`, `t`/`sti`, `p`/`sto`, `bp <expr>`, `bc <expr>`, `bl`, `d <expr>`, `dis`/`u <expr>`, `r <reg>[=<expr>]`, `? <expr>`/`eval`, `findall <pattern>`, `clear`/`cls`.
- **Expression evaluator** — registers (`rax`, `rip`, `eflags` …), hex literals (`0x1234`, `1234h`, bare hex), decimals, `module!symbol`, `+ - * /`, parentheses, `[mem]` dereference (qword).
- **History** — `↑` / `↓` browse previous commands. `Esc` clears and drops focus.
- **`:` (Shift+;) anywhere** — focuses the console (vim-style), unless you're already typing in a TextBox.
- **Autocomplete popup** with ghost-text hint when empty; `Tab` / click picks a suggestion.
- **Documentation**: [`docs/cmd_commands.md`](docs/cmd_commands.md).

### Appearance

- **View → Appearance…** — x64dbg-inspired color editor: tree of categories on the left (General / Disassembly / Stack / Plugins / Tabs / Script / Jump Arrows / Scroll Bars), 30-swatch palette + hex input + live preview on the right.
- **Foreground + Background** — a second BG picker appears only for keys that actually have a paired background (breakpoint row, current-line highlight).
- **Font tab** — per-panel monospace font + size picker for Disassembly / Hex Dump / Stack / Registers. Shows a live preview line for each panel.
- **Embedded fonts** — Intel One Mono (SIL OFL 1.1) shipped with the app in 8 weights; always available in the font picker regardless of system install.
- **View → Themes** — all theme presets from the `themes/` folder surfaced as a submenu; one click applies the theme.

### Theme System

- **New theme keys**: `SplitterDashBrush`, `JumpArrowBrush`, `JumpArrowTakenBrush`, `JumpArrowNotTakenBrush`, `JumpArrowRipBrush`, `SelectionBrush` (newly respected by panels). Previously-hardcoded colors in Hex Dump, Disassembly selection and jump arrow overlays are now read from the active theme.
- **All ten shipped themes** (`default-dark`, `dracula`, `hacker`, `ida-pro`, `long_night`, `monokai`, `ollydbg`, `ollydbg-light`, `sakura`, `x64dbg`) updated with the new keys.

### Disassembly View

- **Five resizable columns** — BP marker / Jumps gutter / Address / Bytes / Mnemonic+Hints. Columns are separated by dashed vertical splitters which can be dragged; positions persist across sessions.
- **Jump-arrow gutter** (`JumpArrowsCanvas`) — custom `FrameworkElement` renders jmp/jcc/call arrows via `DrawingContext`. Lane-assignment avoids overlapping parallel jumps. Dedicated styles for RIP (yellow horizontal), taken branch (red), non-taken branch (grey dashed), normal (theme green).
- **Mnemonic cell** — custom renderer (`MnemonicCell : FrameworkElement`) draws mnemonic + operands + clickable symbol + trailing comment with proper ellipsis and per-token color. Colors are read from the active theme on every paint so live theme swaps take effect instantly.
- **x64dbg-style live hints** (opt-in via View → Live Hints) — register values next to the instruction (`rdx:rc4_strings+1570`) plus batched memory deref previews (`[rip+0x1b2d]="[*] RC4 String Decryptor"`). Background enrichment reads one 4 KB page per cluster of operands so hints cost at most a handful of reads per break.
- **MemHint split** — memory-deref previews stored in a separate field (`Instruction.MemHint`) so sync and async passes can't duplicate each other's output.
- **Column widths scale with zoom** — `ApplyLineFontSize` multiplies BP/Addr/Bytes/Mnem widths by `LineFontSize / 11` so columns stay aligned at any zoom level.

### Ctrl+Wheel Zoom

- **Per-panel zoom** (`Disasm` / `Registers+Flags` / `Hex Dump` / `Stack`) bound to `Ctrl+Wheel`, `Ctrl++`, `Ctrl+-`, `Ctrl+0`. Range 0.5× – 6.0× (font 11pt → up to ~66pt).
- **Column widths scale together with font** so columns stay aligned at any zoom level.
- **Dashed splitters and jump arrows** follow the horizontal scroll offset via `TranslateTransform`.
- **Persisted** — zoom level for each of the four panels saved in `kf_settings.txt` (`Ui.Zoom.*`).
- **Mouse-wheel handler** uses `AddHandler(PreviewMouseWheelEvent, …, handledEventsToo: true)` — works even if a ScrollViewer marked the event Handled first.

### Live Hints — Quiet by Default

- **Opt-in** — `View → Live Hints (x64dbg-style)`. Off by default because rebuilding clickable InlineUIContainer values for every visible row adds latency on each step. Setting persisted as `Ui.LiveHints=1`.
- **User-code only** — hints are emitted only for instructions inside the main `.exe` module. System-DLL frames stay clean.
- **Sub-register deduplication** — `al`/`ax`/`eax` don't emit a hint if `rax` already did (same underlying value).
- **Tiny-value filter** — values below `0x10000` are treated as constants, not pointers, and skip symbol resolution.
- **Row-over-row dedup** — identical `rax:X, rdx:Y` on adjacent rows is shown only on the first.

### Zoom & Step Latency

- **Fast-path `RefreshDisassembly`** — when the new RIP falls inside the currently displayed instruction window, the refresh only flips the `IsCurrentInstruction` marker instead of re-reading 2 KB of memory and re-disassembling. Cuts typical stepping latency from ~700 ms to ~one network round-trip.
- **`RefreshDisassembly`** read size lowered from 8 KB / 512 instructions to 2 KB / 128 instructions.
- **Register annotation moved to background** — raw register values are pushed to the UI immediately; symbol + string annotation runs on a worker thread and patches the existing Register entries when ready.
- **Stack annotation** — the sync pass now produces symbol-only annotations using cached dbghelp + module lists (no per-entry `TryReadStringAtAsync` / `IsReturnAddressAsync`, which had been doing ~64 per-break round-trips). `"return to"` prefixes and string previews are filled in from a background task afterwards.

### Jump Arrows

- **Custom `FrameworkElement`** (`JumpArrowsCanvas`) with `OnRender` replaces the original Shape-per-line Canvas. Lane assignment for overlapping arrows; Rip/Taken/NotTaken/Normal pens sourced from theme resources on every paint.

### Column Splitters / Resizing

- **Disassembly**: 5 dashed splitters (BP | Jumps | Address | Bytes | Mnemonic | Hint).
- **Hex Dump**: 2 splitters (Address | Hex | ASCII).
- **Stack**: 2 splitters (Offset | Address | Annotation).
- **Registers**: 2 splitters (Name | Value | Annotation).
- **Horizontal scroll sync** — dashed splitters in all panels track their inner `ScrollViewer.HorizontalOffset` through a `TranslateTransform`.

### Window / Dock Layout Persistence

- Window position, size, and maximized state saved to `kf_settings.txt` on close and restored on launch.
- GridSplitter ratios for top/bottom rows and for the two column pairs (Disasm↔Registers, HexDump↔Stack) persist.
- Per-panel column widths (`Ui.Col.Disasm.*`, `Ui.Col.Hex.*`, `Ui.Col.Stack.*`, `Ui.Col.Reg.*`) persist.

### Flags Panel

- CF/PF/AF/ZF/SF/TF/IF/DF/OF moved out of the vertical register list into a 3×3 grid at the bottom of the Registers panel. Clicking a flag toggles it.
- `1` values are highlighted red; `0` values use the normal foreground color.

### Toolbar & Icons

- **SVG icons for every toolbar button** (glossy Aqua-style, drawn in-project) — Run / Pause / Continue / Restart / Step Into / Step Over / Step Out / Run to Cursor / BP / HW BP / Watch Write / Watch R/W / Memory BP / Go to / Attach / Open / Connect / Disconnect (orange lightning bolt).
- **Tab icons** — all 16 built-in tabs and all 17 plugin tabs have custom SVG icons. Plugin tabs keep their per-tab FG/BG colors from the theme via `Tag`-based identification.
- **Menu icons** — every pulldown item in File / Debug / Search / View / Symbols / Help gets a matching 16×16 SVG icon.
- **Toolbar expanded** — every menu item now has a matching toolbar button grouped by category (File / Process / Execution / Breakpoints / Search / View / Symbols / Service / Help / Go-to).
- **SharpVectors.Reloaded** added as a NuGet reference for runtime SVG rendering.

### Driver Safety

- `MmCopyVirtualMemory` now pre-validated — before calling it the IOCTL attaches to the target process and probes each 4 KB page with `MmIsAddressValid`. If any page is unmapped it returns `STATUS_ACCESS_VIOLATION` instead of bugchecking. Previously bad user-mode addresses (page-faulting deep inside `MmProbeAndLockPages`) could crash the VM with `PAGE_FAULT_IN_NONPAGED_AREA (0x50)`.

### Driver Loader

- `KfLoader.exe` with no arguments now defaults to **`load`** — the common case. Explicit `unload`, `status`, `info` still work as before.

### Fonts

- **Project-wide default** changed to `Lucida Console` so monospaced data panels (Disassembly / Hex Dump / Stack / Registers) render with aligned columns. UI chrome (menu, toolbar, tabs, status bar) inherits the same family for a uniform look.
- **Per-panel override** in Appearance → Font — each data panel's font family and size are saved as `Ui.Font.*` / `Ui.FontSize.*` in `kf_settings.txt` and re-applied on launch.
- **Embedded Intel One Mono** family resolved through a `pack://` URI so the font works even if the user has never installed it system-wide.

### Disassembly Hints Off-by-Default Performance

- Even when Live Hints are disabled the previous `RebuildLiveHints` pass fired on every `Instructions.CollectionChanged`. That pass now short-circuits immediately if `LiveHintsEnabled == false`, so there's no cost for users who never enabled it.

### Disasm / Hex Layout Fixes

- Per-row `Grid.Height` fixed to `ceil(fontSize × 1.3)` so column sizing changes can't cause blank rows between items.
- Each text cell wrapped in a fixed-Width `Border` with `ClipToBounds` so long symbol names (`InlineUIContainer` children) can't push the Grid to remeasure a wider column and bleed into neighbours.
- `Lucida Console` forced on all four data panels so hex bytes, addresses, and ASCII previews share the same glyph grid.

### Address Column Simplification

- Disassembly Address column now always shows the hex address (`00007FF6\`12340000`). Previously the column was overwritten with the resolved symbol name for function-start addresses, which looked like a group header and hid the real address.

### "Not in main module" hint gating

- Live hints in the disassembly column are emitted only for instructions whose address falls inside the main `.exe` module. System-DLL frames (ntdll, kernelbase, msvcrt, …) stay clean of hint spam.

### Dump Analysis Tooling

- `python parse_minidump.py <dump.dmp>` — minimal, dependency-free minidump parser. Reads DUMP\_HEADER64 (bugcheck code + four args), extracts the saved CONTEXT (RIP/RAX/RCX/…), and lists every `.sys` path referenced in the dump. Does not download symbols, does not load `kd.exe`, does not hit the Microsoft symbol server, does not explode the RAM of your host while you're trying to debug the VM.

## v1.8.1 — 2026-04-19

### Debugger UX

- **Restart Sample button** — new green `🔄` toolbar button (and `Debug → Restart Sample` menu item) relaunches the last opened sample and breaks at its PE entry point without showing the file browser again. Works for both EXE and driver targets.
- **Run / Pause as emoji** — toolbar buttons replaced text labels: Run → `▶`, Restart → `🔄`, Pause → `⏸`.

### Stack Annotations

- **`return to` prefix** — stack entries that are return addresses (detected by checking for CALL opcode in the 6 bytes preceding the address) are labeled `return to module!FuncName+0xOffset`, matching x64dbg/OllyDbg style.
- **String content** — if a stack/register value points to a readable ASCII or UTF-16 string (≥3 chars), the annotation shows the string in quotes (`"s3cr3tK3y!"`). String takes priority over module+offset.
- **`module!symbol` format** — all module annotations now use WinDbg/x64dbg notation: `ntdll!LdrInitializeThunk+0x18` instead of `ntdll.dll+0x1234`.

### Register Annotations

- **Annotation column** added to the Registers DataGrid — same teal color as stack, same resolution logic: string → `return to module!sym` → `module!sym` → empty.
- **RIP / RSP / RBP excluded** — these three registers never show annotations (their context is already visible in the disassembly and stack views).

### Disassembler Scroll Behavior

- **Auto-scroll to RIP on break** — disassembly view scrolls to the current instruction whenever `SetInstructions` is called with a non-null RIP.
- **Scroll-up clamped at RIP** — scrolling up past the top of the loaded content now snaps back to RIP instead of loading code above it. Disassembly only extends downward.

## v1.8.0 — 2026-04-07

### New Plugin: Xrefs (Cross-References)

- **Xrefs TO** — find all references to a given address across modules: `CALL`, `JMP` (direct and IAT indirect via `[rip+xxx]`), `LEA reg, [rip+xxx]`, `MOV` with RIP-relative addressing, raw pointer references in data (vtables, function pointer tables).
- **Xrefs FROM** — find all outgoing references from a function (what it calls/references).
- **Scope selector** — scan current module only or all loaded modules.
- **Symbol resolution** — each xref shows source module, resolved symbol name, and full instruction text.
- **Navigation** — double-click any xref to jump to source in disassembly. Context menu: Go to Source, Go to Target, Copy Address, Copy All Results.
- **Cancellation** — Stop button to cancel long scans.
- **Menu integration** — "Find Xrefs at RIP" in Plugins menu.

### New Plugin: Session Manager

- **Save/Load full session state** to `.kfsession` files (JSON format).
- **Breakpoints** — saved and restored via UI toggle (updates breakpoint list, disasm markers, and driver).
- **Annotations/Comments** — all address annotations saved and restored.
- **User-defined functions** — function names registered via `RegisterFunction` saved with address and size.
- **Graph block colors** — custom block colors from Graph View plugin saved as `#RRGGBB`.
- **ASLR auto-rebase** — module table saved alongside data; on load, all addresses automatically rebased if modules shifted.
- **Auto-naming** — save dialog defaults to `TargetName.kfsession`.

### Scripting Plugin: Syntax Highlighting

- **AvalonEdit code editor** — replaced plain TextBox with AvalonEdit `TextEditor` with line numbers, undo/redo, and search.
- **Dark theme C# highlighting** — VS Code Dark+ color scheme: blue keywords (`#569CD6`), pink control flow (`#C586C0`), teal types (`#4EC9B0`), orange strings (`#CE9178`), green comments (`#6A9955`), light-green numbers (`#B5CEA8`), yellow method calls (`#DCDCAA`).
- **Built-in C# definition recoloring** — uses AvalonEdit's built-in C# grammar with colors remapped for dark background (no XML parsing, crash-safe).

### Graph View Plugin

- **Fixed zoom** — zoom now correctly keeps the point under the mouse cursor stable. Previous formula was wrong for the `translate → scale` transform order, causing the graph to "fly away" on zoom in/out.
- **Fixed pan speed** — mouse delta divided by current scale, so panning is 1:1 with cursor movement at any zoom level.
- **Block colors exposed** — `_blockColors` dictionary published via `SetPluginData("GraphBlockColors")` for cross-plugin access (used by Session Manager).

### SDK Extensions

- `IBreakpointApi.ToggleBreakpoint(address, type)` — toggle breakpoint via UI (updates list, disasm markers, and driver). Used by Session Manager for correct BP restoration.
- `ISymbolApi.GetRegisteredFunctions()` — returns all user-defined function names. New `PluginFunctionEntry` model (Address, Name, Size).
- `IUiApi.SetPluginData(key, value)` / `GetPluginData(key)` — cross-plugin data store for runtime communication (e.g. graph colors).

### Themes

- **6 missing plugin tab colors** added to all 9 themes: Network Monitor, FLIRT Signatures, Scripting, Graph View, Xrefs, Exports.

### Build

- `build.ps1` now builds XrefsPlugin and SessionPlugin.
- Removed unused field `SymbolService._functionTableDirty` (CS0414 warning fix).

## v1.7.1 — 2026-04-05

### New Plugin: Network Monitor

- **Real-time network traffic capture** — hooks 28 network API functions across Winsock (send/recv/sendto/recvfrom/WSASend/WSARecv/WSASendTo/WSARecvFrom), control (connect/accept/bind/listen/closesocket), WinINet (InternetOpen/Connect, HttpOpenRequest/SendRequest, InternetReadFile), and WinHTTP (WinHttpOpen/Connect/OpenRequest/SendRequest/ReadData).
- **Live traffic grid** — DataGrid with columns: index, timestamp, TID, direction (SEND/RECV/CTRL/HTTP), function name, data size, details, return value. Auto-scrolls to latest event.
- **Data preview** — for send operations, captures first 64 bytes of the buffer. Shows as ASCII if printable, hex dump otherwise.
- **Socket address parsing** — `connect`/`bind` calls show parsed `sockaddr_in` (IP:port).
- **Return value capture** — one-shot breakpoint at return address captures RAX (bytes sent/received, new socket handle, etc.).
- **Direction filter** — filter by SEND/RECV/CTRL/HTTP or show all.
- **Text filter** — filter by function name, details, or data preview.
- **Export CSV** — save full trace to CSV file.
- **Detail panel** — click any row to see full event details in the bottom panel.
- **x86/x64 support** — handles both fastcall (x64) and stdcall (x86) calling conventions.
- **Auto-stop on disconnect** — hooks automatically removed when debugger disconnects.

### Build

- `build.ps1` now builds and copies NetworkMonitorPlugin.

## v1.7.0 — 2026-04-04

### New Plugin: C# Scripting Console

- **Roslyn-based C# REPL** — write and execute C# scripts with full access to `IDebuggerApi` directly in the debugger. No compilation, no separate project — type code, press F5, see results.
- **REPL state** — variables persist between executions. Define a variable in one run, use it in the next.
- **Built-in shortcuts** — `ReadMem()`, `WriteMem()`, `ReadString()`, `ReadWString()`, `ReadPtr()`, `ReadU32()`, `ReadU64()`, `Reg("RAX")`, `RIP`, `RSP`, `Sym(addr)`, `Addr("name")`, `print()` — all available as top-level globals without boilerplate.
- **Run selection** — select a fragment of code and press F5 to execute only the selected portion.
- **Event handlers from scripts** — register `OnDebugEventFilter` callbacks to build custom breakpoint loggers, API tracers, and auto-unpackers without writing a full plugin.
- **Load/Save .csx files** — save scripts to disk and reload them later.
- **Console.WriteLine capture** — `Console.WriteLine` output is redirected to the output panel alongside `print()`.
- **Cancellation** — Stop button cancels long-running scripts.

### New Plugin: Graph View (CFG)

- **Control flow graph visualization** — IDA Pro-style graph view of functions. Basic blocks as nodes, edges for branches. MSAGL Sugiyama layered layout for automatic top-down arrangement.
- **Capstone disassembly** — own disassembler instance, independent of the main UI. Parses branch targets, classifies instructions (call/jmp/jcc/ret), detects function boundaries.
- **Symbol resolution** — call targets show as `MODULE!FunctionName` (e.g. `KERNEL32.dll!CreateFileA`). Follows IAT thunks (`FF 25`, `48 FF 25`, `E9 rel32`) to resolve real API names. Uses PDB function table as fallback when `SymFromAddr` fails.
- **Syntax highlighting** — mnemonics colored by type: blue for regular, purple for branches/ret, yellow for calls. Resolved call operands highlighted. Address column in gray.
- **Current RIP highlighting** — block containing current instruction pointer shown with green border.
- **Function navigation** — double-click on underlined call targets or right-click → "Graph: MODULE!func" to navigate into called functions. Full navigation stack with **Back (Shift+Esc)** to return.
- **Block context menu** — Set Color (7 colors + reset), Collapse/Expand block, Copy Address/Assembly, Add Comment (synced with Bookmarks plugin), Toggle Breakpoint, Graph called functions, Collapse All/Expand All, Reset All Colors, Go Back.
- **Zoom & pan** — mouse wheel zooms relative to cursor position, left-drag pans, Fit/1:1 buttons. `BitmapCache` for GPU-accelerated smooth pan/zoom.
- **Thunk/stub filtering** — IAT stubs and library code blocks automatically excluded from graph via reachability analysis from entry point.
- **User annotations** — comments from Bookmarks plugin shown as green `; comment` text in graph blocks.

### New Plugin: FLIRT Signatures

- **IDA-compatible FLIRT pattern matching** — recognizes statically linked library functions by matching byte patterns at function entry points. Loads `.pat` files from `plugins/FLIRTpat/` directory.
- **Function discovery** — enumerates functions via `.pdata` (RUNTIME_FUNCTION) on x64 or prologue scanning (`55 8B EC`) on x86.
- **Bulk memory reads** — reads entire executable sections at once, then indexes locally. Avoids thousands of per-function kernel round-trips.
- **Prefix-indexed matching** — O(1) signature lookup via 2-byte prefix hash instead of linear scan.
- **Built-in fallback database** — ~50 common MSVC x64 CRT patterns (security_init_cookie, initterm, malloc, free, strlen, printf, etc.) when no `.pat` files are present.
- **Apply/Clear annotations** — one-click `[FLIRT] function_name` annotations in the disassembly view, with undo via Clear.
- **.pat generator tool** (`tools/GeneratePatFiles.csproj`) — generates `.pat` files from MSVC `.lib` archives (libcmt, libvcruntime, libcpmt, libconcrt, libucrt) for both x64 and x86. Auto-discovers Visual Studio and Windows SDK paths.

### Build

- `build.ps1` now builds and copies ScriptingPlugin (+ Roslyn), FlirtPlugin, and GraphViewPlugin (+ MSAGL).
- `build.ps1` creates `bin\UI\plugins\FLIRTpat\` directory for `.pat` signature files.
- `.pat` files are now included in the plugin data file copy step.

### Symbol Resolution

- **Function table fallback** — when `SymFromAddr` fails (common with certain PDBs), `ResolveAddress` now falls back to a function lookup table built from `SymEnumSymbols`. Binary search by address returns `funcName` or `funcName+0xOffset`.
- **Cache fix** — `module+offset` fallback results are no longer cached, so they get re-resolved after PDB loads.
- **Cache invalidation on module load** — stale symbol cache entries within a module's address range are cleared when `SymLoadModuleExW` loads new symbols.

## v1.6.0 — 2026-03-30

### Service Debugging (Debug Service)

- **Fixed: services now start through SCM** — previously `HandleStartService` used `CreateProcess` directly, bypassing the Service Control Manager. `StartServiceCtrlDispatcher` would fail and ServiceMain was never called. Now the relay copies the binary with a `_kfdebug` suffix, patches the entry point to `EB FE` (infinite loop), temporarily swaps `ImagePath` via `ChangeServiceConfig`, and starts through `StartServiceA`. The SCM pipe connection is preserved so `StartServiceCtrlDispatcher` succeeds and ServiceMain is reached.
- **Two-phase start (prepare + start)** — `START_SERVICE` pseudo-IOCTL only prepares (copy, patch, swap ImagePath). The UI then installs the debug hook targeting the service PID, and uses `START_DRIVER` to call `StartServiceA` in a background thread — same proven pattern as driver loading.
- **PID discovery via toolhelp** — SCM doesn't populate `dwProcessId` until `StartServiceCtrlDispatcher` is called (which can't happen while spinning at EB FE). `HandleQueryServicePid` now falls back to `CreateToolhelp32Snapshot` + `Process32First/Next` to find the `_kfdebug` process by image name.
- **Entry point INT3 injection from UI** — after the process spins at EB FE and the debug hook is installed, the UI sets a software breakpoint (`SetBreakpoint`) at the entry point. The driver's `CR0.WP` trick handles read-only `.text` pages. `WaitDebugEvent` catches the INT3.
- **Original bytes restore via ProtectMemory** — after catching the entry point INT3, the UI changes page protection to RWX, writes the real original bytes (returned by relay in `KF_START_SERVICE_OUT.OriginalBytes[2]`), and restores protection. Previously `WriteMemory` silently failed on RX pages.
- **CONTINUE_STEP_PAST + event loop** — continuing from the entry point INT3 uses `CONTINUE_STEP_PAST` (mode 1) with a loop to skip spurious single-step events, matching the driver loading flow.
- **Leftover cleanup** — if a previous run left the `ImagePath` pointing to a `_kfdebug` copy, `HandleStartService` detects and restores the original path before proceeding. A deferred background thread restores `ImagePath` and deletes the copy after the process exits.
- **svchost rejection** — svchost-hosted services are detected and rejected with a clear error message.
- **RefreshImports/Sections/Exceptions** — now called when stopped at ServiceMain or StartServiceCtrlDispatcher (previously missing, so imports tab was empty).

### MCP Plugin

- **Removed decompilation timeout** — `ExecDecompile` no longer times out after 30 seconds. The polling loop now waits indefinitely until RetDec finishes, so AI assistants always receive the complete decompiled output.

## v1.5.1 — 2026-03-28

### Register Editing

- **Modify register value** — double-click any register (or right-click → Modify Value) to enter a new hex value. Works for all general-purpose registers (RAX–R15 / EAX–ESP), RIP/EIP, RFLAGS/EFLAGS, and debug registers (DR0–DR7).
- **Toggle CPU flags** — double-click or right-click → Toggle Flag on individual flags (CF, PF, AF, ZF, SF, TF, IF, DF, OF) to flip them in RFLAGS/EFLAGS.
- **Zero / Increment / Decrement** — context menu shortcuts to zero out a register or adjust it by ±1.
- **Read-modify-write via WRITE_REGISTERS IOCTL** — new `WriteRegisterByName` in DriverComm reads the full register set, patches the target field, and writes back atomically. Editing is only available in break state.

### Driver Stability

- **Fixed BSOD when VM left overnight with debugged process open** — system would blue-screen if the target VM was left running overnight with a process attached in the debugger.

## v1.5.0 — 2026-03-27

### Inline Assembler

- **Assemble dialog** (Space or context menu → Assemble) — type assembly text (`mov eax, 1`, `xor eax, eax`, `jmp 0x401000`) or hex bytes (`B8 01 00 00 00`), see live preview of encoded bytes with automatic NOP padding when the new instruction is shorter than the original.
- **NOP Instruction** (context menu) — replaces the selected instruction with NOPs (fills entire instruction size).
- **Fill with NOPs** (context menu) — fills N bytes at the selected address with `0x90`.
- **x86/x64 assembler** built on Iced.Intel — supports 80+ instruction types: `mov`, `add`, `sub`, `xor`, `and`, `or`, `cmp`, `test`, `lea`, `push`, `pop`, `inc`, `dec`, `jmp`, `call`, all conditional jumps (`je`/`jne`/`jg`/`jl`/...), `shl`/`shr`, `movzx`/`movsx`, `cmovxx`, `bsf`/`bsr`, memory operands (`[rax+8]`, `dword [ebp-4]`), and more.
- **Patch tracking** — all patches recorded in Patches list with original bytes for undo. Patches included in PE Rebuilder dumps.

### Driver Stability

- **Fixed BSOD on detach/disconnect** — IRP double-complete race condition caused `DRIVER_IRQL_NOT_LESS_OR_EQUAL` or system hang. `IoSetCancelRoutine` return value now checked under spinlock in `KfDebugHookDeactivate`, `KfDebugHookCleanup`, and `KfReportAndBlock`. If cancel routine already owns the IRP, we skip completion. Standard DDK safe-cancel pattern.
- **Fixed stepping not working after re-open** — `KfDebugHookDeactivate` and `KfSetTargetPid` now reset full session state (`g_EventPending`, `g_TraceActive`, `g_ContinueMode`, `g_ContinueReady`, `g_ContinueEvent`). Previously stale state from previous session caused step events to be lost.
- **KdDebuggerEnabled re-assertion** — `KfSetTargetPid` and `KfInstallDebugHook` (early return path) now call `KfReassertDebugFlags()` after all `DbgPrint` calls, not before. `DbgPrint` resets `KdDebuggerEnabled=FALSE` via KD transport when no kernel debugger is attached.
- **Process exit notification** — `PsSetCreateProcessNotifyRoutine` callback auto-deactivates debug hook when target process exits, cancelling pending WAIT IRP.

### Relay

- **Synchronous DBG channel** — replaced thread pool dispatch (`QueueUserWorkItem`) with direct synchronous `DeviceIoControl` loop for the DBG channel. Eliminates stale workers holding pending IOCTLs and corrupting the TCP response stream.
- **Process exit reporting** — `[dbg] Process XXXX exited with code: N (0xN)` printed when debugged process terminates.

### Step/Run Reliability

- **Direct WAIT+Continue for stepping** — `StepIn` and `PluginSingleStep` no longer use `StartDebugListener`. Instead, `WaitDebugEvent` (DBG channel) and `ContinueDebugEvent` (CMD channel) are sent in parallel, with 5-second timeout and diagnostic stats on failure.
- **DebugListener exits on first null** — prevents ghost WAIT IRPs that desynchronize the DBG TCP stream between sessions. Previously the listener looped and sent additional WAITs after process exit, creating stale pending IRPs in the driver.
- **DBG channel interrupt** — `StopDebugListener` sets a short `ReadTimeout` on the DBG stream to force-unblock any pending TCP read, then restores infinite timeout.

### Disassembler

- **Right-click selects instruction** — `MouseRightButtonDown` now sets `SelectedDisasmAddress` so context menu actions work without prior left-click.

## v1.4.0 — 2026-03-27

### New Plugin: PE Rebuilder

- **PE Rebuilder / Import Reconstructor plugin** — Scylla-style PE dumper with IAT reconstruction. Dumps process PE from memory, fixes headers, rebuilds import directory.
- **Auto Rebuild** — one-click workflow: detects OEP from RIP, finds ImageBase, auto-scans IAT, resolves all imports, dumps PE with fixed imports and save dialog. No manual input required.
- **IAT auto-detection** — disassembles from OEP, finds `call [mem]`/`jmp [mem]` patterns, walks backward/forward to determine IAT boundaries. Falls back to PE import directory (entry 12) if heuristic fails.
- **ExportResolver** — parses export tables of all loaded modules, follows JMP trampolines (up to 5 hops: `E9 rel32`, `FF 25`, `48 FF 25`, `mov rax,imm64; jmp rax`), builds forward resolution map (e.g. `ntdll.RtlAllocateHeap` → `kernel32.HeapAlloc`) from 12 key DLLs.
- **PE scan backwards** — if RIP is not in any known module (e.g. unpacked code), scans memory backwards page-by-page looking for MZ+PE signature.
- **Import tree view** — displays reconstructed imports grouped by DLL with function names and IAT addresses.
- **Header fixes** — corrects OEP RVA, disables ASLR, fixes section raw data pointers, adds `.import` section with full IMAGE_IMPORT_DESCRIPTOR array + Hint/Name table.
- **All UI colors via theme system** — `SetResourceReference` for every control, no hardcoded colors.

### New Plugin: Signature Detector

- **PEiD-compatible signature detector** — scans process memory against 4445 packer/compiler signatures from the SANS/PEiD community database (`userdb.txt`).
- **Scan Main Module / Scan All Modules** — entry-point-only and full-scan modes.
- **NOTICE.txt** — attribution for community-contributed signature database.

### Plugin System Fixes

- **Plugin enable/disable now works correctly** — fixed checkbox binding (`UpdateSourceTrigger=PropertyChanged` + `Click` event instead of `Checked`/`Unchecked`), direct `cb.IsChecked` read from sender.
- **Tabs and menu items hide/show on disable** — tracks plugin name → tabs/menus mapping via `OnPluginInitializing` callback. Resolves mismatch between `plugin.Name` and `AddToolPanel` title (e.g. "Anti-Anti-Debug" vs "Anti-Debug").
- **Plugin state persisted in `kf_settings.txt`** — `DisabledPlugins=name1,name2` line, restored on startup via `ApplyPersistedState`. No separate `plugins_state.json`.
- **Plugin Settings window** enlarged to 620×450.

### Disassembler

- **Dynamic scroll loading** — disassembly view loads instructions on demand when scrolling up/down instead of reading a fixed 4096-byte block. Keeps ~1000 instructions in view, trims opposite end to avoid memory bloat.

### UI

- **Toolbar icons** — Open (⊕), Debug (📂), Connect (🔌) buttons replaced text labels with emoji glyphs.
- **Unified Attach/Detach button** — single button toggles between "Attach" and "Detach" based on `IsDebugHookActive` state via `DataTrigger`.

### Relay

- **Crash fix on disconnect** — added `CancelIoEx` + `CancelSynchronousIo` on DBG channel handle before closing, preventing crash when thread pool workers are inside blocking `DeviceIoControl` (e.g. `WAIT_DEBUG_EVENT`). Increased wait timeout 3s→5s with `TerminateThread` fallback.

### Build

- **`build.ps1` PATH fix** — auto-adds `%ProgramFiles%\dotnet` and `%SystemRoot%\System32` to `$env:PATH` at script start.
- **PE Rebuilder** added to plugin build list.
- **Signature Detector** added to plugin build list.

## v1.3.0 — 2026-03-24

### New Plugin: MCP Server

- **MCP (Model Context Protocol) Server plugin** — exposes the full debugger API as an MCP SSE server. Any MCP-compatible AI client (Claude Code, Cursor, Windsurf, etc.) can connect and control the debugger remotely.
- **62 debugger tools** available over MCP — the most comprehensive debugger AI integration available:
  - **State**: `get_debugger_state`, `read_registers`
  - **Breakpoints** (5 types): `set_breakpoint`, `set_hardware_breakpoint`, `set_hw_write_watchpoint`, `set_hw_access_watchpoint`, `set_memory_breakpoint`, `remove_breakpoint`, `list_breakpoints`
  - **Memory**: `read_memory`, `read_pointer`, `read_string`, `read_unicode_string`, `read_unicode_struct`, `write_memory`, `search_memory`, `compare_memory`, `allocate_memory`, `free_memory`, `protect_memory`
  - **Registers**: `write_rip`, `write_rip_and_rsp`
  - **Disassembly**: `disassemble`, `decompile`, `navigate_disasm`, `disasm_go_back`
  - **Symbols**: `resolve_symbol`, `list_strings`, `xrefs_to`
  - **PE analysis**: `dump_pe_header`, `dump_imports`, `dump_exports`, `dump_peb`, `dump_teb`, `dump_stack`
  - **Modules**: `list_modules`, `list_kernel_modules`, `refresh_modules`, `add_unpacked_module`, `add_module_sections`
  - **Process/Threads**: `list_processes`, `list_threads`, `suspend_thread`, `resume_thread`, `get_peb_address`
  - **Execution**: `continue_execution`, `single_step`, `step_over`, `step_out`, `run_to_address`, `skip_instruction`, `pause_execution`, `wait_for_break`
  - **Patching**: `nop_instruction`, `patch_jump`
  - **Anti-debug bypass**: `clear_debug_port`, `clear_thread_hide`, `install_ntqsi_hook`, `remove_ntqsi_hook`, `probe_ntqsi_hook`, `spoof_shared_user_data`
- **Settings panel** in "MCP Server" tab — status indicator (green/gray), port configuration with persistence, start/stop buttons, copyable `.mcp.json` snippet, real-time activity log with timestamps.
- **Server instructions** embedded in MCP — tells AI clients to prefer `decompile` over `disassemble` and outlines the recommended analysis workflow.
- **WPF Dispatcher marshaling** — all UI-thread and execution-control API calls are dispatched via `Dispatcher.Invoke`, ensuring correct behavior when called from MCP's HttpListener threads.
- **RIP-tracking `wait_for_break`** — records RIP before resume and detects state changes by RIP delta, not phase transitions. Works correctly even when breakpoints hit instantly (<1ms).

### AI Assistant Plugin

- **14 new tools** added (now 62 total, matching MCP): `write_rip_and_rsp`, `add_module_sections`, `dump_stack`, `dump_peb`, `dump_teb`, `dump_pe_header`, `dump_imports`, `dump_exports`, `xrefs_to`, `nop_instruction`, `patch_jump`, `list_strings`, `compare_memory`, `read_unicode_struct`.
- **`wait_for_break` fix** — same RIP-tracking approach as MCP, fixing hangs when breakpoints trigger faster than the poll interval.
- **Updated default system prompt** — analysis workflow guidance: decompile-first, read_string for references, read_pointer for vtables, resolve_symbol before decompiling sub-functions.

### Themes

- **MCP Server tab colors** added to all 9 themes (green/teal tones — network/server style).
- **MCP Settings panel** fully themed via `SetResourceReference` — `PluginBgBrush`, `PluginFgBrush`, `PluginFgDimBrush`, `PluginAccentBrush`, `PluginControlBgBrush`, `PluginButtonBgBrush`, `PluginBorderBrush`. Automatically adapts to theme changes.

## v1.2.0 — 2026-03-21

### AI Assistant Plugin

- **New plugin: AI Assistant** — interactive chat-based reverse engineering assistant integrated into KernelFlirt. Works like AI plugins in IDA Pro — analyzes code, explains functions, sets breakpoints, reads memory, steps through code.
- **Universal AI provider support** — works with any OpenAI-compatible API: DeepSeek, Qwen, ChatGPT, Ollama, LM Studio, Anthropic (via proxy), and others. Configurable endpoint, model, API key, temperature, max tokens, and system prompt.
- **Decompiler integration** — `decompile` tool sends C pseudocode to AI for analysis (like Hex-Rays in IDA Pro), much more efficient than raw disassembly.
- **Debugger tool calling** — AI can execute real debugger actions: set/remove breakpoints, read/write memory, read registers, step in/over/out, continue execution, disassemble, resolve symbols, navigate disassembly, list modules/threads.
- **Settings dialog** — provider presets (DeepSeek, OpenAI, Anthropic, Ollama, LM Studio, Qwen, Custom), API key input, model selection, token/temperature sliders, editable system prompt with reset.
- **Chat history management** — automatic context trimming to stay within token limits.
- **AI Assistant tab colors** added to all 9 themes (purple/violet tones).

### Remote File Browser

- **Full-featured file browser** when connecting to relay VM via Open & Debug.
- **5 new relay IOCTLs** — `READ_FILE`, `WRITE_FILE`, `DELETE_PATH`, `CREATE_DIR`, `RENAME_PATH`.
- **File operations** — download, upload, delete, rename, create folder, copy path. Chunked transfer with progress.
- **Navigation** — back/forward history, up button, editable address bar, drive selector, refresh.
- **Multi-select**, drag-and-drop upload, keyboard shortcuts (F2, Del, F5, Backspace, Alt+arrows).
- **Double-click**: folders navigate, .exe/.sys open in debugger, others download.

### Disassembler

- **Go Back** in context menu — returns to previous location after following imports, symbols, or Go To commands.

## v1.1.0 — 2026-03-19

### Theme System: Plugin Customization

- **12 new plugin color keys** — `PluginBg`, `PluginFg`, `PluginFgDim`, `PluginBorder`, `PluginAccent`, `PluginControlBg`, `PluginButtonBg`, `PluginButtonHover`, `PluginSelection`, `PluginGridAltRow`, `PluginGroupHeader`, `PluginGroupBg`. All plugin controls inherit these colors automatically via implicit WPF styles — plugin authors no longer need to hardcode any colors.
- **Plugin wrapper** — SDK wraps each plugin's content in a `ContentControl` with scoped `ResourceDictionary`, remapping standard WPF brush keys to `PluginXxx` equivalents. Plugins automatically pick up theme colors without any code changes.
- **Implicit styles for all WPF controls** in `Dark.xaml` — `CheckBox`, `GroupBox`, `Label`, `ListView`, `ListViewItem`, `ListBoxItem`, `ScrollViewer`, `DataGridRow`, `DataGridCell`, `ToolTip`, `TextBox`, `ComboBox`. Plugins using standard WPF controls get themed for free.
- **Per-plugin tab header colors** — each plugin tab can have individual `Fg`/`Bg` overrides (`Tab.Anti-Debug.Fg`, `Tab.API Monitor.Bg`, etc.). Falls back to global tab style if not set.
- **"Plugins" tab in Settings** — color pickers for all 12 plugin control colors + per-plugin tab header Fg/Bg overrides with theme selector and reset button.
- **All 9 theme presets updated** with unique plugin color palettes: default-dark, dracula, ida-pro, long_night, monokai, ollydbg, ollydbg-light, sakura, x64dbg.
- **All 4 plugins cleaned** — removed hardcoded `Foreground`, `Background`, `BorderBrush` from ThemidaPlugin, StringDecryptorPlugin, AntiDebugPlugin, ApiMonitorPlugin. Simplified `MakeStyledComboBox` in StringDecryptorPlugin (120+ lines of custom ControlTemplate replaced with 10 lines).

### Bug Fixes

- **Plugin tab colors not applied on startup** — `ApplyTabColors` was called before `LoadPlugins()`, so plugin tabs didn't exist yet. Added re-apply after plugin loading.

### Build

- `build.ps1` now copies `kf_settings.txt` to `bin\UI\`.
