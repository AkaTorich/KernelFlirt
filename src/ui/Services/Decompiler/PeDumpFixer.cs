using System.Buffers.Binary;
using System.Text;

namespace KernelFlirt.UI.Services.Decompiler;

/// <summary>
/// What <see cref="PeDumpFixer"/> did to a memory dump.
/// </summary>
public sealed class DumpFixReport
{
    public int TotalPages { get; set; }
    public int UnreadablePages { get; set; }
    /// <summary>Import slots restored from the module's own import name table.</summary>
    public int ImportsFromNameTable { get; set; }
    /// <summary>Import slots rebuilt from resolved pointers (name table was gone).</summary>
    public int ImportsRebuilt { get; set; }
    /// <summary>Slots whose pointer could not be named.</summary>
    public int ImportsUnresolved { get; set; }
    public List<string> Notes { get; } = new();
}

/// <summary>
/// Turns a module image read from memory into a PE file that RetDec can load:
/// headers point raw data at virtual addresses, ImageBase is the runtime base,
/// and the import address table holds names again instead of resolved pointers,
/// so calls to Windows functions get their real names.
/// </summary>
public static class PeDumpFixer
{
    private const int DirImport = 1;
    private const int DirIat = 12;

    private sealed class Pe
    {
        public int Lfanew, SectionStart, NumSections, DataDirOffset, NumDataDirs;
        public bool Is64;
        public uint SizeOfImage, SectionAlignment, SizeOfHeaders;
        public int PtrSize => Is64 ? 8 : 4;
    }

    /// <summary>
    /// Fix the dump. Returns the image to write (it may be longer than the input
    /// when a new import section is appended).
    /// </summary>
    /// <param name="resolve">Names a pointer found in the IAT: (dll name, function name), or null.</param>
    public static byte[] Fix(byte[] image, ulong runtimeBase, bool[]? unreadablePages,
        Func<ulong, (string Dll, string Name)?> resolve, DumpFixReport report)
    {
        if (unreadablePages != null)
        {
            report.TotalPages = unreadablePages.Length;
            report.UnreadablePages = unreadablePages.Count(u => u);
        }

        var pe = Parse(image);
        if (pe == null) { report.Notes.Add("not a valid PE image"); return image; }

        // 1. ImageBase = runtime base, so addresses in the output are live addresses.
        if (pe.Is64) BinaryPrimitives.WriteUInt64LittleEndian(image.AsSpan(pe.Lfanew + 0x30), runtimeBase);
        else BinaryPrimitives.WriteUInt32LittleEndian(image.AsSpan(pe.Lfanew + 0x34), (uint)runtimeBase);

        // 2. Section data sits at its virtual address in a memory dump.
        for (int i = 0; i < pe.NumSections; i++)
        {
            int off = pe.SectionStart + i * 40;
            if (off + 40 > image.Length) break;
            uint vsize = U32(image, off + 8);
            uint va = U32(image, off + 12);
            W32(image, off + 16, vsize);  // SizeOfRawData
            W32(image, off + 20, va);     // PointerToRawData
        }

        // 3. Imports.
        try
        {
            return FixImports(image, pe, runtimeBase, resolve, report);
        }
        catch (Exception ex)
        {
            report.Notes.Add("import fix failed: " + ex.Message);
            return image;
        }
    }

    private static Pe? Parse(byte[] b)
    {
        if (b.Length < 0x200 || b[0] != 'M' || b[1] != 'Z') return null;
        int lf = (int)U32(b, 0x3C);
        if (lf <= 0 || lf + 0x108 > b.Length || U32(b, lf) != 0x4550) return null;
        ushort magic = U16(b, lf + 0x18);
        var pe = new Pe { Lfanew = lf, Is64 = magic == 0x20B };
        if (magic != 0x20B && magic != 0x10B) return null;
        pe.NumSections = U16(b, lf + 6);
        int optSize = U16(b, lf + 0x14);
        pe.SectionStart = lf + 24 + optSize;
        pe.SectionAlignment = U32(b, lf + 0x38);
        pe.SizeOfImage = U32(b, lf + 0x50);
        pe.SizeOfHeaders = U32(b, lf + 0x54);
        pe.DataDirOffset = lf + 24 + (pe.Is64 ? 112 : 96);
        pe.NumDataDirs = (int)U32(b, pe.DataDirOffset - 4);
        if (pe.SectionAlignment == 0) pe.SectionAlignment = 0x1000;
        return pe;
    }

    private static (uint Rva, uint Size) Dir(byte[] b, Pe pe, int index) =>
        index < pe.NumDataDirs ? (U32(b, pe.DataDirOffset + index * 8), U32(b, pe.DataDirOffset + index * 8 + 4)) : (0, 0);

    private static byte[] FixImports(byte[] b, Pe pe, ulong runtimeBase,
        Func<ulong, (string Dll, string Name)?> resolve, DumpFixReport report)
    {
        var (impRva, _) = Dir(b, pe, DirImport);
        var (iatRva, iatSize) = Dir(b, pe, DirIat);
        int ptr = pe.PtrSize;
        ulong modEnd = runtimeBase + pe.SizeOfImage;

        // Slots that still hold a live pointer outside this module
        // (not an RVA, not an ordinal entry, not a pointer into the module itself).
        ulong ordFlag = pe.Is64 ? 0x8000000000000000UL : 0x80000000UL;
        ulong ordMask = pe.Is64 ? 0x7FFFFFFFFFFF0000UL : 0x7FFF0000UL;
        bool IsLivePointer(ulong v) =>
            v > pe.SizeOfImage && (v < runtimeBase || v >= modEnd)
            && !((v & ordFlag) != 0 && (v & ordMask) == 0);

        var iatRanges = new List<(uint Start, uint End)>();
        var goodDescriptors = new List<uint>();
        int restoredDescriptors = 0, brokenDescriptors = 0;

        // A. Restore every descriptor that still has its import name table (INT).
        if (impRva != 0 && impRva + 20 <= b.Length)
        {
            for (uint d = impRva; d + 20 <= b.Length; d += 20)
            {
                uint oft = U32(b, (int)d), nameRva = U32(b, (int)d + 12), ft = U32(b, (int)d + 16);
                if (oft == 0 && nameRva == 0 && ft == 0) break;
                if (ft == 0 || ft >= b.Length) { brokenDescriptors++; continue; }

                // Count the slots of this descriptor.
                int count = 0;
                while (ft + (count + 1) * ptr <= b.Length && Ptr(b, (int)(ft + count * ptr), ptr) != 0) count++;
                iatRanges.Add((ft, (uint)(ft + count * ptr)));

                if (oft == 0 || oft == ft || oft + count * ptr > b.Length || !ValidName(b, nameRva))
                { brokenDescriptors++; continue; }

                bool ok = true;
                for (int i = 0; i < count && ok; i++)
                {
                    ulong e = Ptr(b, (int)(oft + i * ptr), ptr);
                    bool ordinal = pe.Is64 ? (e & 0x8000000000000000UL) != 0 : (e & 0x80000000UL) != 0;
                    if (!ordinal && (e == 0 || e + 3 > (ulong)b.Length || !ValidName(b, (uint)e + 2))) ok = false;
                }
                if (!ok) { brokenDescriptors++; continue; }

                for (int i = 0; i < count; i++)
                {
                    int slot = (int)(ft + i * ptr);
                    if (IsLivePointer(Ptr(b, slot, ptr)))
                    {
                        WritePtr(b, slot, ptr, Ptr(b, (int)(oft + i * ptr), ptr));
                        report.ImportsFromNameTable++;
                    }
                }
                restoredDescriptors++;
                goodDescriptors.Add(d);
            }
        }

        if (brokenDescriptors == 0 && restoredDescriptors > 0)
            return b;

        // B. The import directory is gone (drivers discard INIT) or partly broken:
        //    rebuild a fresh import table from the pointers left in the IAT.
        if (iatRva != 0 && iatSize != 0)
            iatRanges.Add((iatRva, Math.Min(iatRva + iatSize, (uint)b.Length)));
        if (iatRanges.Count == 0)
        {
            report.Notes.Add("no import address table");
            return b;
        }

        // Group consecutive live slots by DLL; a zero slot ends a group.
        var groups = new List<(string Dll, uint FirstSlot, List<string> Names)>();
        var seenSlots = new HashSet<uint>();
        foreach (var (start, end) in iatRanges.OrderBy(r => r.Start))
        {
            (string Dll, uint FirstSlot, List<string> Names)? cur = null;
            for (uint s = start; s + ptr <= end; s += (uint)ptr)
            {
                ulong v = Ptr(b, (int)s, ptr);
                if (!IsLivePointer(v) || !seenSlots.Add(s))
                {
                    if (cur != null) { groups.Add(cur.Value); cur = null; }
                    continue;
                }
                var r = resolve(v);
                string dll = r?.Dll ?? "unknown.dll";
                string name = r?.Name ?? $"unknown_{v:X}";
                if (r == null) report.ImportsUnresolved++;
                if (cur == null || !string.Equals(cur.Value.Dll, dll, StringComparison.OrdinalIgnoreCase)
                    || cur.Value.FirstSlot + cur.Value.Names.Count * ptr != s)
                {
                    if (cur != null) groups.Add(cur.Value);
                    cur = (dll, s, new List<string>());
                }
                cur.Value.Names.Add(name);
            }
            if (cur != null) groups.Add(cur.Value);
        }
        if (groups.Count == 0)
        {
            if (restoredDescriptors == 0) report.Notes.Add("IAT holds no resolved pointers");
            return b;
        }

        // Room for one more section header?
        int newHdr = pe.SectionStart + pe.NumSections * 40;
        uint firstSectionVa = uint.MaxValue;
        for (int i = 0; i < pe.NumSections; i++)
            firstSectionVa = Math.Min(firstSectionVa, U32(b, pe.SectionStart + i * 40 + 12));
        if (newHdr + 40 > Math.Min(pe.SizeOfHeaders, firstSectionVa))
        {
            report.Notes.Add("no room in headers for a rebuilt import table");
            return b;
        }

        // Layout of the new section: descriptors | INTs | hint/name entries | DLL names.
        uint secRva = Align((uint)Math.Max(pe.SizeOfImage, (uint)b.Length), pe.SectionAlignment);
        var data = new List<byte>();
        // Descriptors already restored from their own name tables stay first.
        int keep = goodDescriptors.Count;
        int descSize = (keep + groups.Count + 1) * 20;
        data.AddRange(new byte[descSize]);
        for (int k = 0; k < keep; k++)
            for (int i = 0; i < 20; i++) data[k * 20 + i] = b[goodDescriptors[k] + i];
        var intOffsets = new int[groups.Count];
        for (int g = 0; g < groups.Count; g++)
        {
            intOffsets[g] = data.Count;
            data.AddRange(new byte[(groups[g].Names.Count + 1) * ptr]);
        }
        var nameRvas = new List<uint>[groups.Count];
        for (int g = 0; g < groups.Count; g++)
        {
            nameRvas[g] = new List<uint>();
            foreach (var n in groups[g].Names)
            {
                if ((data.Count & 1) != 0) data.Add(0);
                nameRvas[g].Add(secRva + (uint)data.Count);
                data.Add(0); data.Add(0);  // hint
                data.AddRange(Encoding.ASCII.GetBytes(n)); data.Add(0);
            }
        }
        var dllRvas = new uint[groups.Count];
        for (int g = 0; g < groups.Count; g++)
        {
            dllRvas[g] = secRva + (uint)data.Count;
            data.AddRange(Encoding.ASCII.GetBytes(groups[g].Dll)); data.Add(0);
        }
        var sec = data.ToArray();
        for (int g = 0; g < groups.Count; g++)
        {
            int d = (keep + g) * 20;
            uint intRva = secRva + (uint)intOffsets[g];
            BinaryPrimitives.WriteUInt32LittleEndian(sec.AsSpan(d), intRva);
            BinaryPrimitives.WriteUInt32LittleEndian(sec.AsSpan(d + 12), dllRvas[g]);
            BinaryPrimitives.WriteUInt32LittleEndian(sec.AsSpan(d + 16), groups[g].FirstSlot);
            for (int i = 0; i < nameRvas[g].Count; i++)
            {
                WritePtr(sec, intOffsets[g] + i * ptr, ptr, nameRvas[g][i]);
                WritePtr(b, (int)(groups[g].FirstSlot + i * ptr), ptr, nameRvas[g][i]);
                report.ImportsRebuilt++;
            }
        }

        uint secSize = Align((uint)sec.Length, pe.SectionAlignment);
        var outImage = new byte[secRva + secSize];
        Array.Copy(b, outImage, b.Length);
        Array.Copy(sec, 0, outImage, secRva, sec.Length);

        // Section header ".kfimp": readable initialized data.
        Encoding.ASCII.GetBytes(".kfimp").CopyTo(outImage, newHdr);
        W32(outImage, newHdr + 8, (uint)sec.Length);
        W32(outImage, newHdr + 12, secRva);
        W32(outImage, newHdr + 16, (uint)sec.Length);
        W32(outImage, newHdr + 20, secRva);
        W32(outImage, newHdr + 36, 0x40000040);
        BinaryPrimitives.WriteUInt16LittleEndian(outImage.AsSpan(pe.Lfanew + 6), (ushort)(pe.NumSections + 1));
        W32(outImage, pe.Lfanew + 0x50, secRva + secSize);
        W32(outImage, pe.DataDirOffset + DirImport * 8, secRva);
        W32(outImage, pe.DataDirOffset + DirImport * 8 + 4, (uint)descSize);
        // Bound imports would point at the old table.
        if (pe.NumDataDirs > 11) { W32(outImage, pe.DataDirOffset + 11 * 8, 0); W32(outImage, pe.DataDirOffset + 11 * 8 + 4, 0); }
        report.Notes.Add($"import table rebuilt: {groups.Count} DLL groups");
        return outImage;
    }

    private static bool ValidName(byte[] b, uint rva)
    {
        if (rva == 0 || rva >= b.Length) return false;
        int n = 0;
        for (long i = rva; i < b.Length && n < 512; i++, n++)
        {
            byte c = b[i];
            if (c == 0) return n > 0;
            if (c < 0x20 || c > 0x7E) return false;
        }
        return false;
    }

    private static uint Align(uint v, uint a) => (v + a - 1) / a * a;
    private static ushort U16(byte[] b, int o) => BinaryPrimitives.ReadUInt16LittleEndian(b.AsSpan(o));
    private static uint U32(byte[] b, int o) => BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(o));
    private static void W32(byte[] b, int o, uint v) => BinaryPrimitives.WriteUInt32LittleEndian(b.AsSpan(o), v);
    private static ulong Ptr(byte[] b, int o, int size) =>
        size == 8 ? BinaryPrimitives.ReadUInt64LittleEndian(b.AsSpan(o)) : BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(o));
    private static void WritePtr(byte[] b, int o, int size, ulong v)
    {
        if (size == 8) BinaryPrimitives.WriteUInt64LittleEndian(b.AsSpan(o), v);
        else BinaryPrimitives.WriteUInt32LittleEndian(b.AsSpan(o), (uint)v);
    }
}
