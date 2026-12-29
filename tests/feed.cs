using System;
using System.IO;
using System.Text;
using System.Web.Script.Serialization;

internal static class Trust
{
    public static string PublicKey;
    public static string Api = "https://api.github.com/repos/slpkbt/gmod-turbo/releases";
    public static string Assets = "https://github.com/slpkbt/gmod-turbo/releases/download/";
}

// Test-only read of pre-signature release assets, entirely in memory.
internal static partial class Feed
{
    internal static void Legacy()
    {
        string root = Trust.Assets + "v6.3.0/";
        var checksum = new MemoryStream();
        Fetch(root + Package + ".sha256", checksum, 4096, false, false);
        var zip = new MemoryStream();
        Fetch(root + Package, zip, MaxPackage, false, false);
        string actual = Hash(zip);
        if (zip.Length == 0 || !Encoding.ASCII.GetString(checksum.ToArray()).Trim()
                .StartsWith(actual, StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException("Legacy checksum mismatch");
        Console.WriteLine("PASS v6.3.0 HTTPS size=" + zip.Length + " sha256=" + actual);
    }
}

internal static class FeedTest
{
    static int Main(string[] args)
    {
        Feed.Log = Console.WriteLine;
        try
        {
            if (args[0] == "legacy")
            {
                Feed.Legacy();
                return 0;
            }
            if (args[0] == "live")
            {
                Feed.Check(args[1], "7.0.0", false, true);
                return 0;
            }
            Trust.Api = args[2] + "/releases";
            Trust.Assets = args[2] + "/download/";
            Trust.PublicKey = File.ReadAllText(Path.Combine(args[1], "public.xml"));
            var offer = Feed.Check(args[1], args[3], args[4] == "preview", args[5] == "manual");
            if (offer != null)
            {
                Console.WriteLine("date=" + offer.Date + " notes=" + offer.Notes);
                if (args[0] == "download")
                {
                    var hashes = Feed.Download(offer, Path.Combine(args[1], "stage"));
                    Console.WriteLine(new JavaScriptSerializer().Serialize(hashes));
                }
            }
            return 0;
        }
        catch (Exception e)
        {
            Console.WriteLine(e);
            return 1;
        }
    }
}
