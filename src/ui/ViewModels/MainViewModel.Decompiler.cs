using System.Diagnostics;
using System.IO;
using System.Text.RegularExpressions;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using KernelFlirt.UI.Services;
using KernelFlirt.UI.Services.Decompiler;

namespace KernelFlirt.UI.ViewModels;

/// <summary>
/// RetDec decompiler integration: dumps the module from target memory, repairs it
/// (imports, headers), runs retdec-decompiler.exe and post-processes the C output.
/// </summary>
public partial class MainViewModel
{
    private static readonly string RetDecExe = Path.Combine(
        AppDomain.CurrentDomain.BaseDirectory, "retdec", "retdec-decompiler.exe");

    private static readonly string DecompileTempDir =
        Path.Combine(Path.GetTempPath(), "KernelFlirt");

    /// <summary>
    /// Decode only the selected function and what it calls (RetDec
    /// --select-decode-only): 5-10x faster than decoding the whole module, with
    /// the same call arguments (callees are decoded too, see retdec-src decoder).
    /// </summary>
    [ObservableProperty] private bool _decompilerFastMode = true;

    /// <summary>RetDec time limit in seconds, 0 = no limit.</summary>
    [ObservableProperty] private int _decompilerTimeoutSeconds = 300;

    /// <summary>Address of each line of <see cref="DecompiledCode"/> (index = 1-based line, 0 = none).</summary>
    public ulong[] DecompiledLineAddresses { get; private set; } = [];

    private CancellationTokenSource? _decompileCts;
    private int _decompileGeneration;
    private ulong _lastDecompileAddress;
    private uint _lastDecompileSize;
    private readonly Dictionary<string, string> _decompileCache = new();
    private readonly Dictionary<(uint Pid, ulong Base, uint Size), ModuleDump> _moduleDumpCache = new();

    private sealed record ModuleDump(string Path, DumpFixReport Report);
    private ExportNameResolver? _exportResolver;
    private ExportNameResolver ExportNames =>
        _exportResolver ??= new ExportNameResolver((pid, addr, size) => _driver.ReadMemory(pid, addr, size));

    private sealed record ModSnap(ulong Base, uint Size, string Name, uint ReadPid);

    partial void OnTargetPidChanged(uint value) => ClearDecompileCache();
    partial void OnDecompilerFastModeChanged(bool value) => SaveSettings();
    partial void OnDecompilerTimeoutSecondsChanged(int value) => SaveSettings();

    /// <summary>Forget decompiled text and module dumps (memory may have changed).</summary>
    public void ClearDecompileCache()
    {
        _decompileCache.Clear();
        foreach (var d in _moduleDumpCache.Values)
            try { File.Delete(d.Path); } catch { }
        _moduleDumpCache.Clear();
        _exportResolver?.Clear();
    }

    /// <summary>Fire-and-forget entry point used by menus and the plugin API.</summary>
    public async void DecompileFunction(ulong address, uint size)
    {
        try { await DecompileFunctionAsync(address, size, force: false, CancellationToken.None); }
        catch (Exception ex) { Log($"Decompile exception: {ex.Message}"); }
    }

    [RelayCommand]
    private void DecompileAtCursor()
    {
        var addr = SelectedDisasmAddress != 0 ? SelectedDisasmAddress : DisasmAddress;
        if (addr == 0) return;
        DecompileFunction(addr, 0);
    }

    /// <summary>Decompile the last function again, ignoring the cache.</summary>
    [RelayCommand]
    private async Task RefreshDecompile()
    {
        if (_lastDecompileAddress == 0) return;
        try { await DecompileFunctionAsync(_lastDecompileAddress, _lastDecompileSize, force: true, CancellationToken.None); }
        catch (Exception ex) { Log($"Decompile exception: {ex.Message}"); }
    }

    /// <summary>Stop the running decompilation.</summary>
    [RelayCommand]
    private void CancelDecompile() => _decompileCts?.Cancel();

    /// <summary>
    /// Decompile the function containing <paramref name="address"/> and return the text.
    /// A newer request cancels an older one; only the newest result reaches the view.
    /// Must be called on the UI thread.
    /// </summary>
    public async Task<string> DecompileFunctionAsync(ulong address, uint size, bool force, CancellationToken externalCt)
    {
        if (!IsConnected || TargetPid == 0)
            return Show("// Not connected to a target process.", null, 0);

        _decompileCts?.Cancel();
        var cts = CancellationTokenSource.CreateLinkedTokenSource(externalCt);
        _decompileCts = cts;
        int gen = ++_decompileGeneration;
        var ct = cts.Token;

        // Function boundaries: PDB functions → RUNTIME_FUNCTION → dbghelp.
        if (size == 0)
            (address, size) = FindFunctionBounds(address);

        // Follow thunk stubs (JMP/CALL wrappers in kernel32 → kernelbase etc.).
        ulong originalAddress = address;
        uint originalSize = size;
        ulong resolved = await ResolveThunkTarget(address, 5);
        if (resolved != address)
        {
            address = resolved;
            var (symAddr, symSize) = _symbols.GetFunctionBounds(address);
            if (symAddr != 0 && symSize > 0) { address = symAddr; size = symSize; }
            else size = 1;
        }

        _lastDecompileAddress = originalAddress;
        _lastDecompileSize = originalSize;

        if (!File.Exists(RetDecExe))
        {
            Log($"RetDec not found: {RetDecExe}");
            return Show($"// RetDec not found at:\n// {RetDecExe}\n// Place retdec-decompiler.exe in the 'retdec' subfolder next to KernelFlirt.exe", gen, 0);
        }

        var modules = SnapshotModules();
        var mod = FindModule(modules, address);
        if (mod == null && address != originalAddress)
        {
            Log($"Decompile: thunk target {FormatAddr(address)} not in any module, falling back to stub");
            address = originalAddress;
            size = originalSize;
            mod = FindModule(modules, address);
        }
        if (mod == null)
        {
            Log($"Decompile: no module contains {FormatAddr(address)}");
            return Show("// Cannot decompile: function address is not inside any loaded module.\n// Load modules first.", gen, 0);
        }

        bool fast = DecompilerFastMode;
        string cacheKey = $"{mod.ReadPid}:{address:X}:{size}:{fast}";
        if (!force && _decompileCache.TryGetValue(cacheKey, out var cached))
        {
            Log($"Decompile: {FormatAddr(address)} from cache");
            return Show(cached, gen, address);
        }

        IsDecompiling = true;
        DecompiledCode = "// Decompiling...";
        DecompiledLineAddresses = [];
        Log($"Decompiling {FormatAddr(address)}+0x{size:X} in {mod.Name}{(fast ? " (fast)" : "")}...");
        var sw = Stopwatch.StartNew();

        try
        {
            // 1. Module image (dumped, repaired, written once per break state).
            var dump = await GetModuleDump(mod, modules, ct);
            if (dump == null)
                return Show($"// Failed to read module image from {mod.Name}", gen, 0);
            ct.ThrowIfCancellationRequested();

            // 2. Run RetDec. With the size unknown the range is one byte:
            //    RetDec then finds the whole function itself.
            Directory.CreateDirectory(DecompileTempDir);
            string outputFile = Path.Combine(DecompileTempDir, $"func_{address:X}_{gen}.c");
            ulong endAddr = address + Math.Max(size, 1u);
            string rangeArg = $"0x{address:X}-0x{endAddr:X}";
            var pdbPath = _symbols.GetPdbPath(mod.Base);
            bool havePdb = pdbPath != null && File.Exists(pdbPath);
            var symName = havePdb ? _symbols.ResolveExact(address) : null;
            bool bySymbol = symName != null && Regex.IsMatch(symName, @"^[A-Za-z_][\w:]*$");

            string method = bySymbol ? $"select-functions {symName}" : $"select-ranges {rangeArg}";
            var result = await RunRetDec(dump.Path, outputFile,
                bySymbol ? $"--select-functions \"{symName}\"" : $"--select-ranges {rangeArg}",
                havePdb ? pdbPath : null, fast, ct);

            string? code = File.Exists(outputFile) ? await File.ReadAllTextAsync(outputFile, ct) : null;
            if (bySymbol && (code == null || !code.Contains('{')))
            {
                // RetDec did not find the function by its PDB name: select by address.
                Log($"Decompile: '{symName}' not found by name, retrying by range");
                method = $"select-ranges {rangeArg}";
                try { File.Delete(outputFile); } catch { }
                result = await RunRetDec(dump.Path, outputFile, $"--select-ranges {rangeArg}",
                    havePdb ? pdbPath : null, fast, ct);
                code = File.Exists(outputFile) ? await File.ReadAllTextAsync(outputFile, ct) : null;
            }
            try { File.Delete(outputFile); } catch { }
            ct.ThrowIfCancellationRequested();

            if (code == null)
            {
                string why = result.TimedOut ? $"timeout ({DecompilerTimeoutSeconds} s)" : $"exit code {result.ExitCode}";
                string err = LastLines(result.StdErr + "\n" + result.StdOut, 8);
                Log($"Decompile failed: {why}");
                return Show($"// Decompilation failed ({why})\n{Commented(err)}", gen, 0);
            }

            // 3. Post-process.
            code = DecompiledText.Clean(code);
            code = ResolveDecompiledSymbols(code, modules);
            code = ResolveDecompiledTypes(code, address);
            if (havePdb) method += " + PDB";
            if (fast) method += ", fast";
            code = DecompileHeader(mod, address, method, dump.Report) + code;

            Log($"Decompilation complete: {FormatAddr(address)} [{method}] {sw.Elapsed.TotalSeconds:F1} s");
            _decompileCache[cacheKey] = code;
            return Show(code, gen, address);
        }
        catch (OperationCanceledException)
        {
            if (gen == _decompileGeneration)
            {
                Log("Decompilation cancelled");
                Show("// Decompilation cancelled", gen, 0);
            }
            return "// Decompilation cancelled";
        }
        catch (Exception ex)
        {
            Log($"Decompile exception: {ex.Message}");
            return Show($"// Exception: {ex.Message}", gen, 0);
        }
        finally
        {
            if (gen == _decompileGeneration) IsDecompiling = false;
            if (_decompileCts == cts) _decompileCts = null;
            cts.Dispose();
        }
    }

    /// <summary>Put text into the view if this request is still the newest one.</summary>
    private string Show(string code, int? gen, ulong address)
    {
        if (gen == null || gen == _decompileGeneration)
        {
            DecompiledLineAddresses = address != 0 ? DecompiledText.LineAddresses(code) : [];
            DecompiledCode = code;
        }
        return code;
    }

    private (ulong Address, uint Size) FindFunctionBounds(ulong address)
    {
        var fn = _allFunctions.FirstOrDefault(f => f.Address <= address && address < f.Address + f.Size && f.Size > 0);
        if (fn != null) return (fn.Address, fn.Size);
        var ex = _allExceptions.FirstOrDefault(e => e.FunctionStart <= address && address < e.FunctionEnd);
        if (ex != null) return (ex.FunctionStart, ex.FunctionSize);
        var (symAddr, symSize) = _symbols.GetFunctionBounds(address);
        if (symAddr != 0 && symSize > 0) return (symAddr, symSize);
        return (address, 1);  // RetDec finds the function boundary from its start
    }

    private List<ModSnap> SnapshotModules()
    {
        var list = new List<ModSnap>();
        foreach (var m in Modules) list.Add(new ModSnap(m.BaseAddress, m.Size, m.Name, TargetPid));
        foreach (var m in KernelModules) list.Add(new ModSnap(m.BaseAddress, m.Size, m.Name, 4));
        return list;
    }

    private static ModSnap? FindModule(List<ModSnap> modules, ulong addr) =>
        modules.FirstOrDefault(m => addr >= m.Base && addr < m.Base + m.Size);

    /// <summary>Dump, repair and write the module image, or reuse the cached file.</summary>
    private async Task<ModuleDump?> GetModuleDump(ModSnap mod, List<ModSnap> modules, CancellationToken ct)
    {
        var key = (mod.ReadPid, mod.Base, mod.Size);
        if (_moduleDumpCache.TryGetValue(key, out var c) && File.Exists(c.Path))
            return c;

        uint readSize = mod.Size > 0 ? mod.Size : 0x400000;
        if (readSize > 0x2000000) readSize = 0x2000000;  // cap 32 MB
        Log($"Decompile: reading 0x{readSize:X} bytes of {mod.Name} at {FormatAddr(mod.Base)} (pid={mod.ReadPid})");
        var (image, unreadable) = await Task.Run(() => ReadModulePageByPage(mod.ReadPid, mod.Base, readSize), ct);
        if (image == null) return null;

        var report = new DumpFixReport();
        var fixedImage = await Task.Run(() => PeDumpFixer.Fix(image, mod.Base, unreadable,
            v => ResolveImportPointer(v, modules), report), ct);
        Log($"Decompile: imports {report.ImportsFromNameTable} from name table, {report.ImportsRebuilt} rebuilt, "
            + $"{report.ImportsUnresolved} unknown; unreadable pages {report.UnreadablePages}/{report.TotalPages}"
            + (report.Notes.Count > 0 ? "; " + string.Join("; ", report.Notes) : ""));

        Directory.CreateDirectory(DecompileTempDir);
        string path = Path.Combine(DecompileTempDir, $"mod_{mod.ReadPid}_{mod.Base:X}.exe");
        await File.WriteAllBytesAsync(path, fixedImage, ct);
        var dump = new ModuleDump(path, report);
        _moduleDumpCache[key] = dump;
        return dump;
    }

    /// <summary>Name the function a resolved IAT pointer leads to: (dll, export).</summary>
    private (string Dll, string Name)? ResolveImportPointer(ulong v, List<ModSnap> modules)
    {
        var m = FindModule(modules, v);
        if (m == null) return null;
        string? name = ExportNames.Resolve(m.ReadPid, m.Base, v);
        if (name == null)
        {
            name = _symbols.ResolveExact(v);
            if (name != null)
            {
                int bang = name.IndexOf('!');
                if (bang >= 0) name = name[(bang + 1)..];
            }
        }
        if (name == null) return null;
        string dll = Path.GetFileName(m.Name);
        if (!dll.Contains('.')) dll += ".dll";
        return (dll, name);
    }

    private async Task<ProcessResult> RunRetDec(string input, string output, string selectArg,
        string? pdbPath, bool fast, CancellationToken ct)
    {
        var args = new List<string> { selectArg };
        if (fast) args.Add("--select-decode-only");
        args.Add("--disable-static-code-detection");
        // Only the C text is used: no .dsm listing, no .ll/.bc/.config.json left behind.
        args.Add("--no-dsm");
        args.Add("--cleanup");
        if (pdbPath != null) args.Add($"-p \"{pdbPath}\"");
        args.Add($"-o \"{output}\"");
        args.Add("-s");
        args.Add($"\"{input}\"");
        var psi = new ProcessStartInfo
        {
            FileName = RetDecExe,
            Arguments = string.Join(" ", args),
            WorkingDirectory = Path.GetDirectoryName(RetDecExe)!
        };
        var timeout = DecompilerTimeoutSeconds > 0 ? TimeSpan.FromSeconds(DecompilerTimeoutSeconds) : TimeSpan.Zero;
        var r = await ProcessRunner.RunAsync(psi, timeout, ct);
        if (r.Cancelled) throw new OperationCanceledException(ct);
        return r;
    }

    private string DecompileHeader(ModSnap mod, ulong address, string method, DumpFixReport rep)
    {
        var sb = new System.Text.StringBuilder();
        sb.AppendLine($"// Decompiled: {mod.Name} @ {FormatAddr(address)} [{method}]");
        if (rep.UnreadablePages > 0)
            sb.AppendLine($"// Warning: {rep.UnreadablePages} of {rep.TotalPages} pages of the module could not be read "
                + "and are zero-filled (paged out or discarded, e.g. INIT); code there is missing.");
        if (rep.ImportsRebuilt > 0)
            sb.AppendLine($"// Imports: {rep.ImportsRebuilt} rebuilt from memory"
                + (rep.ImportsUnresolved > 0 ? $", {rep.ImportsUnresolved} unknown" : ""));
        sb.AppendLine();
        return sb.ToString();
    }

    private static string LastLines(string text, int n)
    {
        var lines = text.Split('\n').Select(l => l.TrimEnd('\r')).Where(l => l.Length > 0).ToList();
        return string.Join("\n", lines.Skip(Math.Max(0, lines.Count - n)));
    }

    private static string Commented(string text) =>
        string.Join("\n", text.Split('\n').Select(l => "// " + l));

    /// <summary>
    /// Read a module from target memory. Pages that fail to read are zero-filled
    /// and marked in the returned array. Returns null image only if nothing was readable.
    /// </summary>
    private (byte[]? Image, bool[]? Unreadable) ReadModulePageByPage(uint pid, ulong baseAddress, uint totalSize)
    {
        const uint PAGE_SIZE = 0x1000;
        uint pages = (totalSize + PAGE_SIZE - 1) / PAGE_SIZE;

        var full = _driver.ReadMemory(pid, baseAddress, totalSize);
        if (full != null && full.Length > 0) return (full, new bool[pages]);

        var result = new byte[totalSize];
        var unreadable = new bool[pages];
        int readOk = 0;
        for (uint i = 0; i < pages; i++)
        {
            uint offset = i * PAGE_SIZE;
            uint chunk = Math.Min(PAGE_SIZE, totalSize - offset);
            var page = _driver.ReadMemory(pid, baseAddress + offset, chunk);
            if (page != null && page.Length > 0)
            {
                Array.Copy(page, 0, result, offset, page.Length);
                readOk++;
            }
            else unreadable[i] = true;
        }
        return readOk == 0 || unreadable[0] ? (null, null) : (result, unreadable);
    }

    /// <summary>
    /// Follow thunk/stub chains (JMP [rip+X], JMP rel32) to reach the real function.
    /// </summary>
    private async Task<ulong> ResolveThunkTarget(ulong address, int maxDepth)
    {
        ulong original = address;
        for (int i = 0; i < maxDepth; i++)
        {
            var code = await Task.Run(() => _driver.ReadMemory(TargetPid, address, 16));
            if (code == null || code.Length < 6) break;

            // FF 25 — x64: JMP [rip + disp32]; x86: JMP [abs32] (IAT jump).
            if (code[0] == 0xFF && code[1] == 0x25)
            {
                bool is32 = Is32Bit;
                ulong ptrAddr = is32
                    ? BitConverter.ToUInt32(code, 2)
                    : address + 6 + (ulong)(long)BitConverter.ToInt32(code, 2);
                uint ptrLen = is32 ? 4u : 8u;
                var ptr = await Task.Run(() => _driver.ReadMemory(TargetPid, ptrAddr, ptrLen));
                if (ptr == null || ptr.Length < ptrLen) break;
                ulong target = is32 ? BitConverter.ToUInt32(ptr, 0) : BitConverter.ToUInt64(ptr, 0);
                Log($"Decompile: thunk JMP [rip] at {FormatAddr(address)} → {FormatAddr(target)}");
                address = target;
                continue;
            }

            // E9 — JMP rel32.
            if (code[0] == 0xE9)
            {
                ulong target = address + 5 + (ulong)(long)BitConverter.ToInt32(code, 1);
                Log($"Decompile: thunk JMP rel32 at {FormatAddr(address)} → {FormatAddr(target)}");
                address = target;
                continue;
            }

            // 48 FF 25 — REX.W JMP [rip + disp32] (x64 only; on x86 0x48 is "dec eax").
            if (!Is32Bit && code[0] == 0x48 && code[1] == 0xFF && code[2] == 0x25)
            {
                ulong ptrAddr = address + 7 + (ulong)(long)BitConverter.ToInt32(code, 3);
                var ptr = await Task.Run(() => _driver.ReadMemory(TargetPid, ptrAddr, 8));
                if (ptr == null || ptr.Length < 8) break;
                ulong target = BitConverter.ToUInt64(ptr, 0);
                Log($"Decompile: thunk REX JMP [rip] at {FormatAddr(address)} → {FormatAddr(target)}");
                address = target;
                continue;
            }
            break;
        }

        if (address != original)
        {
            var name = _symbols.ResolveExact(address);
            Log($"Decompile: resolved thunk chain → {FormatAddr(address)}{(name != null ? $" ({name})" : "")}");
        }
        return address;
    }

    /// <summary>
    /// Replace RetDec's function_XXXX / unknown_XXXX / entry_point and global gN
    /// names with symbol names (exact symbol starts only).
    /// </summary>
    private string ResolveDecompiledSymbols(string code, List<ModSnap> modules)
    {
        var cache = new Dictionary<ulong, string?>();
        string? Name(ulong addr)
        {
            if (!cache.TryGetValue(addr, out var n))
            {
                n = _symbols.ResolveExact(addr);
                if (n == null)
                {
                    var m = FindModule(modules, addr);
                    if (m != null) n = ExportNames.Resolve(m.ReadPid, m.Base, addr);
                }
                cache[addr] = n;
            }
            return n;
        }

        var renames = new Dictionary<string, string>(StringComparer.Ordinal);
        foreach (Match m in Regex.Matches(code, @"\b(?:function_|entry_point_?|unknown_)([0-9a-fA-F]{6,16})\b"))
        {
            if (renames.ContainsKey(m.Value)) continue;
            if (ulong.TryParse(m.Groups[1].Value, System.Globalization.NumberStyles.HexNumber, null, out var a)
                && Name(a) is { } n)
                renames[m.Value] = n;
        }

        // A standalone "entry_point" is the first decompiled function.
        if (Regex.IsMatch(code, @"\bentry_point\b"))
        {
            var range = Regex.Match(code, @"// Address range: 0x([0-9a-fA-F]+)");
            if (range.Success && ulong.TryParse(range.Groups[1].Value, System.Globalization.NumberStyles.HexNumber, null, out var ep)
                && Name(ep) is { } epName)
                renames["entry_point"] = epName;
        }

        // Global variables: "int64_t g3 = 0; // 0x140030610".
        foreach (var (g, addr) in DecompiledText.Globals(code))
            if (Name(addr) is { } gn)
                renames[g] = gn;

        return DecompiledText.Rename(code, renames);
    }

    private const string CTypePattern =
        @"\b(u?int(?:8|16|32|64|128)_t|char|void|float|double|float64_t|int|long|short|bool|unsigned\s+int|unsigned\s+long)\s*(\*{0,3})\s+";

    /// <summary>
    /// Give parameters and locals of the decompiled function their PDB types and
    /// names. Works inside that function's body only, and maps parameters by
    /// position only when RetDec found the same number of them as the PDB has.
    /// </summary>
    private string ResolveDecompiledTypes(string code, ulong funcAddress)
    {
        SymbolService.FunctionTypeInfo typeInfo;
        try { typeInfo = _symbols.GetFunctionTypeInfo(funcAddress); }
        catch (Exception ex) { Log($"ResolveDecompiledTypes: {ex.Message}"); return code; }
        if (typeInfo.Params.Count == 0 && typeInfo.Locals.Count == 0) return code;

        // The function block: from its "// Address range: 0x<addr>" comment to the
        // closing brace at column 0; otherwise the last definition in the file.
        var lines = code.Split('\n').ToList();
        int start = lines.FindIndex(l => l.StartsWith($"// Address range: 0x{funcAddress:x}", StringComparison.OrdinalIgnoreCase));
        if (start < 0)
            start = lines.FindLastIndex(l => Regex.IsMatch(l, @"^(?=\S)(?!//).*\b\w+\s*\([^)]*\)\s*\{"));
        if (start < 0) { Log("ResolveDecompiledTypes: function definition not found"); return code; }
        int sig = lines.FindIndex(start, l => Regex.IsMatch(l, @"^(?=\S)(?!//).*\b\w+\s*\([^)]*\)\s*\{"));
        if (sig < 0) return code;
        int end = lines.FindIndex(sig, l => l.TrimEnd('\r') == "}");
        if (end < 0) end = lines.Count - 1;

        string block = string.Join("\n", lines.Skip(sig).Take(end - sig + 1));
        var sigMatch = Regex.Match(lines[sig], @"\b\w+\s*\(([^)]*)\)\s*\{");
        var retdecNames = sigMatch.Groups[1].Value.Split(',')
            .Select(p => Regex.Match(p.Trim(), @"\b(\w+)\s*$").Groups[1].Value)
            .Where(n => n.Length > 0 && n != "void")
            .ToList();

        int replacements = 0;
        var renames = new Dictionary<string, string>(StringComparer.Ordinal);
        if (typeInfo.Params.Count > 0)
        {
            if (retdecNames.Count == typeInfo.Params.Count)
            {
                for (int i = 0; i < retdecNames.Count; i++)
                {
                    var (pdbName, pdbType) = typeInfo.Params[i];
                    block = Regex.Replace(block, CTypePattern + $@"({Regex.Escape(retdecNames[i])})\b",
                        m => { replacements++; return $"{pdbType} {m.Groups[3].Value}"; });
                    if (!string.IsNullOrEmpty(pdbName) && pdbName != retdecNames[i])
                        renames[retdecNames[i]] = pdbName;
                }
            }
            else
            {
                Log($"ResolveDecompiledTypes: RetDec found {retdecNames.Count} parameters, PDB has {typeInfo.Params.Count} — names left as is");
            }
        }

        // Locals that kept their PDB names.
        foreach (var (varName, pdbType) in typeInfo.Locals)
        {
            block = Regex.Replace(block, CTypePattern + $@"({Regex.Escape(varName)})\b", m =>
            {
                string oldType = m.Groups[1].Value + m.Groups[2].Value.Trim();
                if (string.Equals(oldType, pdbType, StringComparison.OrdinalIgnoreCase)) return m.Value;
                replacements++;
                return $"{pdbType} {m.Groups[3].Value}";
            });
        }

        block = DecompiledText.Rename(block, renames);
        Log($"ResolveDecompiledTypes: {replacements} types, {renames.Count} names");

        lines.RemoveRange(sig, end - sig + 1);
        lines.InsertRange(sig, block.Split('\n'));
        return string.Join("\n", lines);
    }
}
