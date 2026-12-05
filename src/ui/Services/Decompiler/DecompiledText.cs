using System.Globalization;
using System.Text;
using System.Text.RegularExpressions;

namespace KernelFlirt.UI.Services.Decompiler;

/// <summary>
/// Text-level work on RetDec C output: cleanup, identifier renaming and the
/// line → address map used to jump from pseudocode to the disassembly.
/// </summary>
public static class DecompiledText
{
    // "int64_t g12 = 0; // 0x140030610"
    private static readonly Regex GlobalDecl = new(
        @"^\S[^=;(]*?\b(g\d+)\b[^;]*;\s*//\s*0x([0-9a-fA-F]+)\s*$",
        RegexOptions.Multiline | RegexOptions.Compiled);

    // Trailing "// 0x140001053" on a statement, or a bare "// 0x140001000" line.
    private static readonly Regex LineAddr = new(
        @"//\s*(?:[^/]*?,\s*)?0x([0-9a-fA-F]{4,16})\s*$", RegexOptions.Compiled);

    // "// Address range: 0x140001000 - 0x140001008"
    private static readonly Regex RangeComment = new(
        @"^//\s*Address range:\s*0x([0-9a-fA-F]+)\s*-\s*0x([0-9a-fA-F]+)", RegexOptions.Compiled);

    /// <summary>
    /// Remove the generated-by header, section separators and meta-information.
    /// </summary>
    public static string Clean(string code)
    {
        var sb = new StringBuilder();
        bool inHeader = true, inMeta = false;
        foreach (var raw in code.Split('\n'))
        {
            var line = raw.TrimEnd('\r');
            if (inHeader)
            {
                if (string.IsNullOrWhiteSpace(line) || line.StartsWith("//")) continue;
                inHeader = false;
            }
            if (line.StartsWith("// ---") && line.Contains("Meta-Information")) { inMeta = true; continue; }
            if (inMeta) continue;
            if (line.StartsWith("// ---") && line.EndsWith("---")) continue;
            sb.AppendLine(line);
        }
        return sb.ToString().Trim('\r', '\n') + "\n";
    }

    /// <summary>Global variables RetDec declared, with their addresses.</summary>
    public static Dictionary<string, ulong> Globals(string code)
    {
        var res = new Dictionary<string, ulong>(StringComparer.Ordinal);
        foreach (Match m in GlobalDecl.Matches(code))
            if (ulong.TryParse(m.Groups[2].Value, NumberStyles.HexNumber, null, out var a))
                res.TryAdd(m.Groups[1].Value, a);
        return res;
    }

    /// <summary>
    /// Rename whole identifiers outside string and char literals.
    /// Targets are made unique against identifiers already in the code.
    /// </summary>
    public static string Rename(string code, IReadOnlyDictionary<string, string> renames)
    {
        if (renames.Count == 0) return code;
        var existing = new HashSet<string>(
            Regex.Matches(code, @"\b[A-Za-z_]\w*\b").Select(m => m.Value), StringComparer.Ordinal);
        var final = new Dictionary<string, string>(StringComparer.Ordinal);
        var used = new HashSet<string>(StringComparer.Ordinal);
        foreach (var (from, toRaw) in renames)
        {
            string to = Sanitize(toRaw);
            if (to.Length == 0 || to == from) continue;
            string unique = to;
            for (int i = 2; (existing.Contains(unique) && !renames.ContainsKey(unique)) || used.Contains(unique); i++)
                unique = $"{to}_{i}";
            used.Add(unique);
            final[from] = unique;
        }
        if (final.Count == 0) return code;

        var pattern = new Regex(@"""(?:\\.|[^""\\])*""|'(?:\\.|[^'\\])*'|\b[A-Za-z_]\w*\b");
        return pattern.Replace(code, m =>
            m.Value[0] is '"' or '\'' ? m.Value
            : final.TryGetValue(m.Value, out var t) ? t : m.Value);
    }

    /// <summary>Make a symbol name a valid C identifier ("Foo::Bar" → "Foo::Bar" kept readable).</summary>
    public static string Sanitize(string name)
    {
        var sb = new StringBuilder(name.Length);
        foreach (char c in name)
            sb.Append(char.IsLetterOrDigit(c) || c == '_' ? c : (c == ':' ? ':' : '_'));
        var s = sb.ToString().Trim('_');
        if (s.Length > 0 && char.IsDigit(s[0])) s = "_" + s;
        return s;
    }

    /// <summary>
    /// Address for every line (1-based index), or 0 when a line has none.
    /// A statement takes its own trailing address; lines without one inherit
    /// nothing, so the caller can pick the nearest line itself.
    /// </summary>
    public static ulong[] LineAddresses(string code)
    {
        var lines = code.Split('\n');
        var res = new ulong[lines.Length + 1];
        for (int i = 0; i < lines.Length; i++)
        {
            var line = lines[i].TrimEnd('\r');
            var r = RangeComment.Match(line);
            if (r.Success && ulong.TryParse(r.Groups[1].Value, NumberStyles.HexNumber, null, out var start))
            {
                // The range comment stands right above the function header.
                res[i + 1] = start;
                if (i + 2 <= lines.Length) res[i + 2] = start;
                continue;
            }
            var m = LineAddr.Match(line);
            if (m.Success && ulong.TryParse(m.Groups[1].Value, NumberStyles.HexNumber, null, out var a))
                res[i + 1] = a;
        }
        return res;
    }

    /// <summary>
    /// Line (1-based) to highlight for a disassembly address: the line with the
    /// greatest address not above it, within the same function range.
    /// </summary>
    public static int LineForAddress(ulong[] lineAddrs, ulong address)
    {
        int best = 0;
        ulong bestAddr = 0;
        for (int i = 1; i < lineAddrs.Length; i++)
        {
            ulong a = lineAddrs[i];
            if (a == 0 || a > address) continue;
            if (a >= bestAddr) { bestAddr = a; best = i; }
        }
        // Too far away: the address is not in the decompiled code.
        return best != 0 && address - bestAddr < 0x1000 ? best : 0;
    }
}
