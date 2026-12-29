using System;
using System.Text.RegularExpressions;

// Compare numeric identifiers as strings so large valid SemVer numbers never overflow.
internal sealed class FeedVersion : IComparable<FeedVersion>
{
    private static readonly Regex Pattern = new Regex(
        @"\Av?((?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2})" +
        @"(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?" +
        @"(?:\+[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?\z");

    private readonly string[] core, pre;
    public readonly string Number;
    public bool Preview { get { return pre != null; } }

    private FeedVersion(string tag, Match match)
    {
        Number = tag[0] == 'v' ? tag.Substring(1) : tag;
        core = match.Groups[1].Value.Split('.');
        if (match.Groups[2].Success) pre = match.Groups[2].Value.Split('.');
    }

    public static FeedVersion Parse(string tag)
    {
        if (String.IsNullOrEmpty(tag) || tag.Length > 96) return null;
        Match match = Pattern.Match(tag);
        if (!match.Success) return null;
        var version = new FeedVersion(tag, match);
        if (version.Preview)
            foreach (string id in version.pre)
                if (id.Length > 1 && id[0] == '0' && Numeric(id)) return null;
        return version;
    }

    private static bool Numeric(string id)
    {
        foreach (char c in id) if (c < '0' || c > '9') return false;
        return true;
    }

    private static int Compare(string[] a, string[] b)
    {
        for (int i = 0; i < Math.Min(a.Length, b.Length); i++)
        {
            bool x = Numeric(a[i]), y = Numeric(b[i]);
            if (x != y) return x ? -1 : 1;
            if (x && a[i].Length != b[i].Length) return a[i].Length.CompareTo(b[i].Length);
            int result = String.CompareOrdinal(a[i], b[i]);
            if (result != 0) return result;
        }
        return a.Length.CompareTo(b.Length);
    }

    public int CompareTo(FeedVersion other)
    {
        if (other == null) return 1;
        int result = Compare(core, other.core);
        if (result != 0) return result;
        if (Preview != other.Preview) return Preview ? -1 : 1;
        return Preview ? Compare(pre, other.pre) : 0;
    }
}
