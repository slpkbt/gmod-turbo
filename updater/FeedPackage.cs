using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Security.Cryptography;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;

internal static partial class Feed
{
    private const string Root = "GModTurbo-x64/";
    private const string Bin = "bin/win64/";
    private static readonly string[] Payload = {
        "d3d9.dll", "d3d9_dxvk.dll", "gmodturbo_probe.exe", "GModTurbo.Update.exe",
        "gmod_turbo.ini", "dxvk.conf"
    };
    private static readonly string[] Extras = {
        "install.ps1", "uninstall.ps1", "setup.ps1", "INSTALL.md", "CHANGELOG.md", "LICENSE",
        "licenses/DXVK.txt", "licenses/LZMA.txt", "licenses/Zig.txt", "licenses/MinGW.txt",
        "licenses/libcxx.txt", "licenses/libcxxabi.txt", "licenses/libunwind.txt", "payload.sha256"
    };

    private static string Verify(Offer offer, byte[] manifest, byte[] signature)
    {
        using (var rsa = new RSACryptoServiceProvider(new CspParameters(24)))
        {
            rsa.PersistKeyInCsp = false;
            rsa.FromXmlString(Trust.PublicKey);
            if (rsa.KeySize != 3072 || !rsa.PublicOnly || signature.Length != SignatureSize ||
                !rsa.VerifyData(manifest, CryptoConfig.MapNameToOID("SHA256"), signature))
                throw new InvalidDataException("Invalid manifest signature");
        }
        var fields = new JavaScriptSerializer { MaxJsonLength = MaxManifest, RecursionLimit = 4 }
            .Deserialize<Dictionary<string, object>>(Utf8.GetString(manifest));
        if (fields == null || fields.Count != 5 ||
            !fields.ContainsKey("schema") || !Object.Equals(fields["schema"], 1) ||
            !fields.ContainsKey("target") || !Object.Equals(fields["target"], "win64") ||
            !fields.ContainsKey("version") || !Object.Equals(fields["version"], offer.Version) ||
            !fields.ContainsKey("size") || !Object.Equals(fields["size"], (int)offer.Size) ||
            !fields.ContainsKey("sha256") || !(fields["sha256"] is string) ||
            !Regex.IsMatch((string)fields["sha256"], @"\A[a-f0-9]{64}\z"))
            throw new InvalidDataException("Incompatible release manifest");
        return (string)fields["sha256"];
    }

    private static string Hash(Stream stream)
    {
        stream.Position = 0;
        using (var sha = SHA256.Create())
            return BitConverter.ToString(sha.ComputeHash(stream)).Replace("-", "").ToLowerInvariant();
    }

    private static void RequireSpace(string destination, long bytes)
    {
        var drive = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(destination)));
        if (drive.AvailableFreeSpace < bytes + 8 * 1024 * 1024)
            throw new IOException("Insufficient disk space");
    }

    public static Dictionary<string, string> Download(Offer offer, string destination)
    {
        var version = FeedVersion.Parse(offer.Tag);
        if (version == null || version.Number != offer.Version || offer.Size <= 0 || offer.Size > MaxPackage)
            throw new InvalidDataException("Invalid release offer");
        if ((File.GetAttributes(destination) & FileAttributes.ReparsePoint) != 0 ||
            Directory.GetFileSystemEntries(destination).Length != 0)
            throw new IOException("Expected empty staging directory");

        string url = Trust.Assets + offer.Tag + "/";
        var manifest = new MemoryStream();
        var signature = new MemoryStream();
        Fetch(url + Manifest, manifest, MaxManifest, false, false);
        Fetch(url + Signature, signature, SignatureSize, true, false);
        string expected = Verify(offer, manifest.ToArray(), signature.ToArray());
        Log("verified signed manifest " + offer.Version);
        RequireSpace(destination, offer.Size);
        string temp = Path.Combine(destination, Guid.NewGuid().ToString("N") + ".part");
        using (var stream = new FileStream(temp, FileMode.CreateNew, FileAccess.ReadWrite,
                    FileShare.None, 65536, FileOptions.DeleteOnClose))
        {
            Fetch(url + Package, stream, offer.Size, true, false);
            if (Hash(stream) != expected) throw new InvalidDataException("Package SHA-256 mismatch");
            Log("verified package " + expected);
            stream.Position = 0;
            using (var archive = new ZipArchive(stream, ZipArchiveMode.Read))
                return Extract(archive, destination);
        }
    }

    private static MemoryStream Read(ZipArchiveEntry entry)
    {
        var data = new MemoryStream((int)entry.Length);
        using (var input = entry.Open()) CopyBounded(input, data, entry.Length, entry.Length);
        data.Position = 0;
        return data;
    }

    private static void CheckPe(MemoryStream data, string file)
    {
        if (!file.EndsWith(".exe") && !file.EndsWith(".dll")) return;
        byte[] b = data.GetBuffer();
        if (data.Length >= 64 && b[0] == 'M' && b[1] == 'Z')
        {
            int pe = BitConverter.ToInt32(b, 60);
            if (pe >= 64 && pe <= data.Length - 26 && BitConverter.ToUInt32(b, pe) == 0x4550 &&
                BitConverter.ToUInt16(b, pe + 4) == 0x8664 && BitConverter.ToUInt16(b, pe + 24) == 0x20b &&
                ((BitConverter.ToUInt16(b, pe + 22) & 0x2000) != 0) == file.EndsWith(".dll")) return;
        }
        throw new InvalidDataException("Expected x64 PE " + file);
    }

    private static Dictionary<string, string> Extract(ZipArchive archive, string destination)
    {
        var allowed = new HashSet<string>(StringComparer.Ordinal);
        foreach (string file in Payload) allowed.Add(Root + Bin + file);
        foreach (string file in Extras) allowed.Add(Root + file);
        long total = 0;
        foreach (var entry in archive.Entries)
        {
            int kind = (entry.ExternalAttributes >> 16) & 0xf000;
            if (!allowed.Remove(entry.FullName) || (kind != 0 && kind != 0x8000) ||
                (entry.ExternalAttributes & 0x410) != 0 || entry.Length < 0 ||
                entry.Length > 64 * 1024 * 1024 || (total += entry.Length) > 2L * MaxPackage)
                throw new InvalidDataException("Unexpected or duplicate archive entry");
        }
        RequireSpace(destination, total);
        var list = archive.GetEntry(Root + "payload.sha256");
        if (list == null || list.Length > 4096) throw new InvalidDataException("Missing payload hashes");
        string[] lines = Utf8.GetString(Read(list).ToArray()).Replace("\r\n", "\n").TrimEnd('\n').Split('\n');
        if (lines.Length != Payload.Length) throw new InvalidDataException("Invalid payload list");

        var hashes = new Dictionary<string, string>();
        var created = new List<string>();
        try
        {
            // Only these six constants ever become file names. Each write is exclusive, never replace.
            foreach (string file in Payload)
            {
                var entry = archive.GetEntry(Root + Bin + file);
                if (entry == null || entry.Length == 0) throw new InvalidDataException("Missing " + file);
                using (var data = Read(entry))
                {
                    string hash = Hash(data);
                    if (Array.IndexOf(lines, hash + "  " + Bin + file) < 0)
                        throw new InvalidDataException("Payload SHA-256 mismatch " + file);
                    CheckPe(data, file);
                    hashes.Add(file.ToLowerInvariant(), hash);
                    string path = Path.Combine(destination, file);
                    using (var output = new FileStream(path, FileMode.CreateNew, FileAccess.Write))
                    {
                        created.Add(path);
                        data.WriteTo(output);
                    }
                }
            }
            Log("verified and extracted six payload files");
            return hashes;
        }
        catch
        {
            foreach (string path in created) File.Delete(path);
            throw;
        }
    }
}
