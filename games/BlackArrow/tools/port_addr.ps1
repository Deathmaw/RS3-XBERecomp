# Finds Rainbow Six 3 code addresses in Black Arrow's default.xbe by their bytes (Summit Strike's tool, from GR2).
# Usage: tools\port_addr.ps1 0x2C350 d:0x4CDEB8 ...   (Rainbow Six 3 addresses; read only on both xbes)
# For each address it takes GR2's bytes from there, masks call/jmp targets and anything that looks like an
# address in the image, and searches Summit Strike's code sections. It grows the pattern (16..256 bytes) until one
# match is left. Prints: GR2 address -> Summit Strike address (pattern length, matches), or "not found".
param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Addrs)
# the extracted games: Game\RainbowSix3 and Game\BlackArrow
$gr2 = Join-Path $PSScriptRoot '..\..\..\Game\RainbowSix3\default.xbe'
$ss = Join-Path $PSScriptRoot '..\..\..\Game\BlackArrow\default.xbe'
if (-not ('PortAddr' -as [type])) {
Add-Type -TypeDefinition @'
using System; using System.Collections.Generic;
public class Xbe {
  public byte[] D; public uint Base; public List<uint[]> Secs = new List<uint[]>(); // va, vs, raw
  public Xbe(string p) { D = System.IO.File.ReadAllBytes(p); Base = U(0x104);
    uint n = U(0x11C), sp = U(0x120) - Base;
    for (uint i = 0; i < n; i++) { uint o = sp + i * 0x38; Secs.Add(new uint[] { U(o + 4), U(o + 8), U(o + 12), U(o + 16) }); } }
  public uint U(uint o) { return BitConverter.ToUInt32(D, (int)o); }
  public long Off(uint va) { foreach (var s in Secs) if (va >= s[0] && va < s[0] + s[3]) return s[2] + (va - s[0]); return -1; }
  public uint Va(long off) { foreach (var s in Secs) if (off >= s[2] && off < s[2] + s[3]) return (uint)(s[0] + (off - s[2])); return 0; }
}
public static class PortAddr {
  static bool[] Mask(byte[] b) { var m = new bool[b.Length];
    for (int i = 0; i < b.Length; i++) {
      if ((b[i] == 0xE8 || b[i] == 0xE9) && i + 4 < b.Length) for (int k = 1; k <= 4; k++) m[i + k] = true;
      if (b[i] == 0x0F && i + 5 < b.Length && b[i + 1] >= 0x80 && b[i + 1] <= 0x8F) for (int k = 2; k <= 5; k++) m[i + k] = true;
      if (i + 3 < b.Length) { uint v = BitConverter.ToUInt32(b, i); if (v >= 0x10000 && v < 0x700000) for (int k = 0; k < 4; k++) m[i + k] = true; }
    } return m; }
  public static string Find(Xbe a, Xbe b, uint va) {
    long o = a.Off(va); if (o < 0) return "not in GR2's image";
    List<long> hits = null; int len = 0;
    foreach (int n in new int[] { 16, 24, 32, 48, 64, 96, 128, 192, 256 }) {
      len = n; var pat = new byte[n + 8]; Array.Copy(a.D, o, pat, 0, n + 8); var m = Mask(pat);
      var h = new List<long>();
      foreach (var s in b.Secs) { long st = s[2], en = s[2] + s[3] - n;
        for (long p = st; p <= en; p++) { bool ok = true;
          for (int k = 0; k < n; k++) if (!m[k] && b.D[p + k] != pat[k]) { ok = false; break; }
          if (ok) { h.Add(p); if (h.Count > 20) break; } } }
      hits = h; if (h.Count <= 1) break;
    }
    if (hits.Count == 0) {  // nearest: fewest differing (unmasked) bytes over 32
      int n = 32; var pat = new byte[n + 8]; Array.Copy(a.D, o, pat, 0, n + 8); var m = Mask(pat);
      var best = new List<KeyValuePair<int, long>>();
      foreach (var s in b.Secs) { long st = s[2], en = s[2] + s[3] - n;
        for (long p = st; p <= en; p++) { int d = 0;
          for (int k = 0; k < n && d <= 8; k++) if (!m[k] && b.D[p + k] != pat[k]) d++;
          if (d <= 8) best.Add(new KeyValuePair<int, long>(d, p)); } }
      best.Sort((x, y) => x.Key.CompareTo(y.Key));
      var r0 = new List<string>(); for (int i = 0; i < Math.Min(4, best.Count); i++) r0.Add(b.Va(best[i].Value).ToString("X") + "(" + best[i].Key + " diff)");
      return "not exact; nearest: " + (r0.Count > 0 ? string.Join(" ", r0) : "none within 8 bytes");
    }
    var r = new List<string>(); foreach (var p in hits) r.Add(b.Va(p).ToString("X"));
    string same = "";
    if (hits.Count == 1) {  // how far the two agree from there: the whole function the same, field offsets included?
      // Strict: only call targets and 4 byte windows that look like an address on both sides are let differ, and
      // not one followed by a small value (a field offset such as 38 02 00 00 inside 86 38 02 00 is not an address:
      // the loose mask above let those through, and Summit Strike's moved fields went unseen)
      int n = 1024; var x = new byte[n + 8]; var y = new byte[n + 8];
      Array.Copy(a.D, o, x, 0, n + 8); Array.Copy(b.D, hits[0], y, 0, n + 8);
      var m = new bool[n + 8];
      for (int i = 0; i + 4 < n + 8; i++) {
        if ((x[i] == 0xE8 || x[i] == 0xE9) && x[i] == y[i]) for (int k2 = 1; k2 <= 4; k2++) m[i + k2] = true;
        if (x[i] == 0x0F && y[i] == 0x0F && x[i + 1] >= 0x80 && x[i + 1] <= 0x8F && x[i + 1] == y[i + 1] && i + 5 < n + 8) for (int k2 = 2; k2 <= 5; k2++) m[i + k2] = true;
        uint va_ = BitConverter.ToUInt32(x, i), vb_ = BitConverter.ToUInt32(y, i);
        uint na = i + 5 <= n + 8 ? BitConverter.ToUInt32(x, i + 1) : 0, nb = i + 5 <= n + 8 ? BitConverter.ToUInt32(y, i + 1) : 0;
        bool addr = va_ >= 0x10000 && va_ < 0x700000 && vb_ >= 0x10000 && vb_ < 0x700000 && !(na > 0 && na < 0x10000) && !(nb > 0 && nb < 0x10000);
        if (addr) for (int k2 = 0; k2 < 4; k2++) m[i + k2] = true;
      }
      int k = 0;
      while (k < n && (m[k] || x[k] == y[k])) k++;
      same = ", same for " + (k >= n ? "1024+" : k.ToString()) + " bytes";
      if (k < n) same += " (first difference: GR2 " + BitConverter.ToString(x, Math.Max(0, k - 3), 8) + " / here " + BitConverter.ToString(y, Math.Max(0, k - 3), 8) + ")";
    }
    return string.Join(" ", r) + "  (" + len + " bytes, " + hits.Count + (hits.Count == 1 ? " match" : " matches") + same + ")";
  }
  // the one place in b with a's bytes at file offset o (masked like Find), or -1
  static long Unique(Xbe a, Xbe b, long o) {
    foreach (int n in new int[] { 24, 32, 48, 64 }) {
      var pat = new byte[n + 8]; Array.Copy(a.D, o, pat, 0, n + 8); var m = Mask(pat);
      long hit = -1; int count = 0;
      for (int si = 0; si < 9 && si < b.Secs.Count; si++) { var s = b.Secs[si]; long st = s[2], en = s[2] + s[3] - n;
        for (long p = st; p <= en && count < 2; p++) { bool ok = true;
          for (int k = 0; k < n; k++) if (!m[k] && b.D[p + k] != pat[k]) { ok = false; break; }
          if (ok) { hit = p; count++; } } }
      if (count == 1) return hit; if (count == 0) return -1;
    }
    return -1;
  }
  // a data address: find up to 6 instructions in a's code that hold it, find each in b, read the address there
  public static string FindData(Xbe a, Xbe b, uint va) {
    var votes = new Dictionary<uint, int>(); int sites = 0;
    for (int si = 0; si < 9 && si < a.Secs.Count && sites < 6; si++) { var s = a.Secs[si];
      for (long p = s[2]; p < s[2] + s[3] - 4 && sites < 6; p++) {
        if (BitConverter.ToUInt32(a.D, (int)p) != va) continue;
        sites++; long q = Unique(a, b, p - 12); if (q < 0) continue;
        uint v = b.U((uint)(q + 12)); votes[v] = votes.ContainsKey(v) ? votes[v] + 1 : 1; } }
    if (sites == 0) return "no instruction holds it (a field of a bigger global? map its base)";
    if (votes.Count == 0) return "held by " + sites + " instructions, none found";
    var r = new List<string>(); foreach (var kv in votes) r.Add(kv.Key.ToString("X") + " x" + kv.Value);
    return string.Join(", ", r) + "  (of " + sites + " sites)";
  }
}
'@
}
$a = [Xbe]::new($gr2); $b = [Xbe]::new((Resolve-Path $ss).Path)
foreach ($s in $Addrs) {
    # g:ADDR / s:ADDR dumps 48 bytes of GR2's / Summit Strike's image there
    if ($s -match '^([gs]):(?:0x)?([0-9A-Fa-f]+)$') {
        $x = if ($Matches[1] -eq 'g') { $a } else { $b }; $v = [Convert]::ToUInt32($Matches[2], 16); $o = $x.Off($v)
        "{0} {1,8:X}: {2}" -f $Matches[1], $v, (($x.D[$o..($o + 47)] | ForEach-Object { $_.ToString('X2') }) -join ' '); continue
    }
    # d:ADDR maps a data address through the instructions that use it
    if ($s -match '^d:(?:0x)?([0-9A-Fa-f]+)$') {
        $v = [Convert]::ToUInt32($Matches[1], 16); "{0,8:X} -> {1}  (data)" -f $v, [PortAddr]::FindData($a, $b, $v); continue
    }
    $v = [Convert]::ToUInt32(($s -replace '^0x', ''), 16); "{0,8:X} -> {1}" -f $v, [PortAddr]::Find($a, $b, $v)
}
