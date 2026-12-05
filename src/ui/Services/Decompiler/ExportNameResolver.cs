using System.Buffers.Binary;
using System.Text;

namespace KernelFlirt.UI.Services.Decompiler;

/// <summary>
/// Names a function pointer by the export table of the module it points into.
/// Export tables are read from target memory once per module and cached.
/// </summary>
public sealed class ExportNameResolver
{
    /// <summary>Reads target memory: (pid, address, size) → bytes or null.</summary>
    private readonly Func<uint, ulong, uint, byte[]?> _read;
    private readonly Dictionary<(uint Pid, ulong Base), Dictionary<ulong, string>> _cache = new();
    private readonly object _lock = new();

    public ExportNameResolver(Func<uint, ulong, uint, byte[]?> read) => _read = read;

    public void Clear()
    {
        lock (_lock) _cache.Clear();
    }

    /// <summary>Export name at exactly <paramref name="address"/>, or null.</summary>
    public string? Resolve(uint pid, ulong moduleBase, ulong address)
    {
        Dictionary<ulong, string>? map;
        lock (_lock)
        {
            if (!_cache.TryGetValue((pid, moduleBase), out map))
            {
                map = Load(pid, moduleBase);
                _cache[(pid, moduleBase)] = map;
            }
        }
        return map.TryGetValue(address, out var name) ? name : null;
    }

    private Dictionary<ulong, string> Load(uint pid, ulong moduleBase)
    {
        var map = new Dictionary<ulong, string>();
        try
        {
            var hdr = _read(pid, moduleBase, 0x1000);
            if (hdr == null || hdr.Length < 0x400 || hdr[0] != 'M' || hdr[1] != 'Z') return map;
            int lf = (int)U32(hdr, 0x3C);
            if (lf <= 0 || lf + 0x108 > hdr.Length || U32(hdr, lf) != 0x4550) return map;
            bool is64 = BinaryPrimitives.ReadUInt16LittleEndian(hdr.AsSpan(lf + 0x18)) == 0x20B;
            int dd = lf + 24 + (is64 ? 112 : 96);
            uint expRva = U32(hdr, dd), expSize = U32(hdr, dd + 4);
            if (expRva == 0 || expSize < 40 || expSize > 0x1000000) return map;

            var exp = _read(pid, moduleBase + expRva, expSize);
            if (exp == null || exp.Length < 40) return map;

            uint nFuncs = U32(exp, 0x14), nNames = U32(exp, 0x18);
            uint funcsRva = U32(exp, 0x1C), namesRva = U32(exp, 0x20), ordsRva = U32(exp, 0x24);
            uint ordBase = U32(exp, 0x10);
            if (nFuncs > 0x100000 || nNames > nFuncs) return map;

            byte[]? Arr(uint rva, uint size) =>
                rva >= expRva && rva + size <= expRva + exp.Length
                    ? exp.AsSpan((int)(rva - expRva), (int)size).ToArray()
                    : _read(pid, moduleBase + rva, size);

            var funcs = Arr(funcsRva, nFuncs * 4);
            var names = Arr(namesRva, nNames * 4);
            var ords = Arr(ordsRva, nNames * 2);
            if (funcs == null) return map;

            var named = new HashSet<uint>();
            if (names != null && ords != null)
            {
                for (uint i = 0; i < nNames; i++)
                {
                    ushort ord = BinaryPrimitives.ReadUInt16LittleEndian(ords.AsSpan((int)i * 2));
                    if (ord >= nFuncs) continue;
                    uint fRva = U32(funcs, ord * 4);
                    // Forwarder strings live inside the export directory, skip them.
                    if (fRva == 0 || (fRva >= expRva && fRva < expRva + expSize)) continue;
                    string? name = ReadName(pid, moduleBase, exp, expRva, U32(names, (int)i * 4));
                    if (string.IsNullOrEmpty(name)) continue;
                    map.TryAdd(moduleBase + fRva, name);
                    named.Add(ord);
                }
            }
            // Ordinal-only exports.
            for (uint o = 0; o < nFuncs; o++)
            {
                if (named.Contains(o)) continue;
                uint fRva = U32(funcs, (int)o * 4);
                if (fRva == 0 || (fRva >= expRva && fRva < expRva + expSize)) continue;
                map.TryAdd(moduleBase + fRva, $"Ordinal_{o + ordBase}");
            }
        }
        catch
        {
            // Partial or unreadable export table: return what we have.
        }
        return map;
    }

    private string? ReadName(uint pid, ulong moduleBase, byte[] exp, uint expRva, uint nameRva)
    {
        byte[]? src = null;
        int start;
        if (nameRva >= expRva && nameRva < expRva + exp.Length)
        {
            src = exp;
            start = (int)(nameRva - expRva);
        }
        else
        {
            src = _read(pid, moduleBase + nameRva, 256);
            start = 0;
        }
        if (src == null) return null;
        int end = Array.IndexOf<byte>(src, 0, start);
        if (end < 0) end = src.Length;
        return Encoding.ASCII.GetString(src, start, end - start);
    }

    private static uint U32(byte[] b, int o) => BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(o));
}
