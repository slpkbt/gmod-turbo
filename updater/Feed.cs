using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Net;
using System.Text;
using System.Web.Script.Serialization;

internal sealed class Offer
{
    public string Version, Date, Notes;
    public long Size;
    internal string Tag;
}

internal static partial class Feed
{
    public static Action<string> Log = delegate { };
    private static readonly UTF8Encoding Utf8 = new UTF8Encoding(false, true);
    private const string Package = "GModTurbo-x64.zip";
    private const string Manifest = "turbo-update.json";
    private const string Signature = "turbo-update.sig";
    private const int MaxPackage = 128 * 1024 * 1024;
    private const int MaxFeed = 8 * 1024 * 1024;
    private const int MaxManifest = 4096;
    private const int SignatureSize = 384;

    // Keep just the public release fields needed for selection. Never use URLs from the feed.
    private sealed class Asset
    {
        public string name { get; set; }
        public string state { get; set; }
        public long size { get; set; }
    }

    private sealed class Release
    {
        public string tag_name { get; set; }
        public bool? draft { get; set; }
        public bool? prerelease { get; set; }
        public string published_at { get; set; }
        public string body { get; set; }
        public Asset[] assets { get; set; }
    }

    private static long Size(Release release, string name)
    {
        if (release.assets == null) return 0;
        foreach (var asset in release.assets)
            if (asset != null && asset.name == name && (asset.state == null || asset.state == "uploaded"))
                return asset.size;
        return 0;
    }

    private static Offer Select(IEnumerable<Release> releases, FeedVersion current, bool experimental)
    {
        Offer result = null;
        FeedVersion highest = null, selected = current;
        Release latest = null;
        foreach (var item in releases)
        {
            if (item == null || item.draft != false || !item.prerelease.HasValue) continue;
            var version = FeedVersion.Parse(item.tag_name);
            if (version == null || (!experimental && (item.prerelease.Value || version.Preview))) continue;
            if (version.CompareTo(highest) > 0) { highest = version; latest = item; }
            if (version.CompareTo(selected) <= 0) continue;

            long size = Size(item, Package), manifest = Size(item, Manifest);
            if (size <= 0 || size > MaxPackage || manifest <= 0 || manifest > MaxManifest ||
                Size(item, Signature) != SignatureSize) continue;
            DateTimeOffset published;
            if (!DateTimeOffset.TryParse(item.published_at, CultureInfo.InvariantCulture,
                    DateTimeStyles.AssumeUniversal | DateTimeStyles.AdjustToUniversal, out published)) continue;
            result = new Offer {
                Tag = item.tag_name, Version = version.Number, Size = size, Notes = item.body ?? "",
                Date = published.ToString("yyyy-MM-dd", CultureInfo.InvariantCulture)
            };
            selected = version;
        }
        if (latest != null)
            Log("latest=" + latest.tag_name + " zip=" + Size(latest, Package) +
                " manifest=" + Size(latest, Manifest) + " sig=" + Size(latest, Signature));
        Log("offer=" + (result == null ? "none" : result.Version));
        return result;
    }

    // Cache is only a discovery hint. Repeat selection on every read, even after a channel switch.
    public static Offer Check(string cacheDir, string current, bool experimental, bool manual)
    {
        var version = FeedVersion.Parse(current);
        if (version == null) throw new InvalidDataException("Invalid installed version");
        Directory.CreateDirectory(cacheDir);
        string cache = Path.Combine(cacheDir, "releases-v1.json");
        string limit = Path.Combine(cacheDir, "releases-rate.utc");
        var json = new JavaScriptSerializer { MaxJsonLength = MaxFeed, RecursionLimit = 24 };
        if (!manual && File.Exists(cache))
        {
            try
            {
                var file = new FileInfo(cache);
                TimeSpan age = DateTime.UtcNow - file.LastWriteTimeUtc;
                if (age >= TimeSpan.Zero && age < TimeSpan.FromHours(6) && file.Length <= MaxFeed)
                {
                    var cached = json.Deserialize<Release[]>(File.ReadAllText(cache, Utf8));
                    if (cached != null)
                    {
                        Log("feed cache hit");
                        return Select(cached, version, experimental);
                    }
                }
            }
            catch (Exception error) { Log("ignoring invalid feed cache " + error.GetType().Name); }
        }

        if (File.Exists(limit) && new FileInfo(limit).Length <= 32)
        {
            long reset;
            if (Int64.TryParse(File.ReadAllText(limit), out reset) &&
                reset > DateTimeOffset.UtcNow.ToUnixTimeSeconds() &&
                reset <= DateTimeOffset.UtcNow.AddDays(1).ToUnixTimeSeconds())
                throw new RateLimited(reset);
        }
        var releases = new List<Release>();
        int available = MaxFeed;
        for (int page = 1; ; page++)
        {
            if (page > 10 || available == 0) throw new InvalidDataException("GitHub release list too large");
            var data = new MemoryStream();
            WebHeaderCollection headers;
            try
            {
                headers = Fetch(Trust.Api + "?per_page=100&page=" + page, data, available, false, true);
            }
            catch (RateLimited e)
            {
                Save(limit, e.Reset.ToString(CultureInfo.InvariantCulture));
                throw;
            }
            available -= (int)data.Length;
            var items = json.Deserialize<Release[]>(Utf8.GetString(data.ToArray()));
            if (items == null) throw new InvalidDataException("Missing GitHub release list");
            releases.AddRange(items);
            Log("feed HTTP 200 page=" + page + " count=" + items.Length);
            bool more = (headers["Link"] ?? "").Contains("rel=\"next\"");
            if (headers["X-RateLimit-Remaining"] == "0")
            {
                var e = new RateLimited(RetryAt(headers));
                Save(limit, e.Reset.ToString(CultureInfo.InvariantCulture));
                if (more) throw e;
            }
            if (!more) break;
        }

        Offer result = Select(releases, version, experimental);
        Save(cache, json.Serialize(releases));
        return result;
    }

    private static void Save(string path, string content)
    {
        string tmp = path + "." + Guid.NewGuid().ToString("N");
        try
        {
            using (var stream = new FileStream(tmp, FileMode.CreateNew, FileAccess.Write))
            using (var writer = new StreamWriter(stream, Utf8)) writer.Write(content);
            if (File.Exists(path)) File.Replace(tmp, path, null);
            else File.Move(tmp, path);
        }
        catch (Exception e) { Log("feed cache unavailable " + e.GetType().Name); }
        finally { if (File.Exists(tmp)) File.Delete(tmp); }
    }
}
