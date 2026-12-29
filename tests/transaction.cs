using System;
using System.Collections.Generic;
using System.IO;
using System.Security.Cryptography;

internal static class TransactionFixture
{
    const string Version = "7.1.0";

    public static int Main(string[] args)
    {
        string mode = args[0], bin = args[1];
        string staged = Path.Combine(bin, "_gmod_turbo_v7", "updates", "fixture");
        if (mode == "full") Transaction.AvailableBytes = delegate { return 0; };
        Transaction.Log = delegate(string message) {
            Console.WriteLine(message);
            if (message.StartsWith("Verified d3d9_dxvk.dll ")) {
                if (mode == "interrupt" || mode == "interrupt-rollback") Environment.Exit(13);
                if (mode == "fail") {
                    mode = "restore";
                    throw new IOException("Simulated I/O failure");
                }
            }
        };
        try {
            switch (mode) {
                case "prepare":
                    var hashes = new Dictionary<string, string>();
                    foreach (string path in Directory.GetFiles(staged)) {
                        using (var sha = SHA256.Create())
                        using (var input = File.OpenRead(path))
                            hashes.Add(Path.GetFileName(path).ToLowerInvariant(),
                                BitConverter.ToString(sha.ComputeHash(input)).Replace("-", "").ToLowerInvariant());
                    }
                    Transaction.Prepare(bin, staged, Version, hashes);
                    break;
                case "apply": case "interrupt": case "fail": case "full":
                    Transaction.Apply(bin, staged, Version);
                    break;
                case "cancel": Transaction.Cancel(bin); break;
                case "health": Console.WriteLine("health=" + Transaction.Recover(bin, args[2])); break;
                case "interrupt-rollback":
                case "rollback": Console.WriteLine("rollback=" + Transaction.Recover(bin, "")); break;
                case "status": Console.WriteLine("pending={0} interrupted={1}",
                    Transaction.Pending(bin), Transaction.Interrupted(bin)); break;
                default: throw new ArgumentException(mode);
            }
            return 0;
        } catch (Exception ex) {
            Console.WriteLine(ex.GetType().Name + " " + ex.Message);
            return 1;
        }
    }
}
