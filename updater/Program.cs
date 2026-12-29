using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;

// Runs from a hash-pinned copy in bin/win64/_gmod_turbo_v7/updates.
// No path, script, command line or executable is taken from release metadata.
internal static class Program
{
    static readonly UTF8Encoding Text = new UTF8Encoding(false);
    static readonly string Work = AppDomain.CurrentDomain.BaseDirectory.TrimEnd('\\');
    static readonly string Vault = Path.GetDirectoryName(Work);
    static readonly string Bin = Path.GetDirectoryName(Vault);
    static readonly string LogFile = Path.Combine(Work, "update.log");
    static readonly string Blocked = Path.Combine(Work, "blocked.txt");
    static string token;
    static string Message(string ext) { return Path.Combine(Work, token + "." + ext); }

    static void Log(string line)
    {
        try {
            File.AppendAllText(LogFile, DateTime.UtcNow.ToString("O") + " " + line.Replace("\r"," ").Replace("\n"," ") + "\r\n", Text);
        } catch (IOException) {} catch (UnauthorizedAccessException) {}
    }
    static void Write(string file, string value)
    {
        string temp = file + "." + Guid.NewGuid().ToString("N");
        using (var output = new FileStream(temp, FileMode.CreateNew, FileAccess.Write, FileShare.None))
        {
            byte[] bytes = Text.GetBytes(value);
            output.Write(bytes,0,bytes.Length);
            output.Flush(true);
        }
        try {
            for (int attempt=0; ; ++attempt) {
                try {
                    if (File.Exists(file)) File.Replace(temp,file,null);
                    else File.Move(temp,file);
                    break;
                } catch (IOException e) {
                    int code = e.HResult & 0xffff;
                    if (attempt>=5 || (code!=32 && code!=33 && code!=1175)) throw;
                    Thread.Sleep(50 * (attempt+1));
                }
            }
        } finally { if (File.Exists(temp)) File.Delete(temp); }
    }
    static void Status(string phase, Offer offer = null)
    {
        Log("status=" + phase);
        string body = phase + "\n";
        if (offer != null)
        {
            string notes = offer.Notes.Replace("\r","").Replace('\0',' ');
            if (notes.Length > 8192) notes = notes.Substring(0,8192);
            body += offer.Version + "\n" + offer.Date + "\n" + offer.Size.ToString(CultureInfo.InvariantCulture) + "\n" + notes;
        }
        Write(Message("out"),body);
    }
    static void SafeDirectory(string path)
    {
        if (!Directory.Exists(path) || (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
            throw new InvalidDataException("Expected a local directory");
    }
    static void ValidateLocation()
    {
        if (!Path.GetFileName(Work).Equals("updates",StringComparison.OrdinalIgnoreCase) ||
            !Path.GetFileName(Vault).Equals("_gmod_turbo_v7",StringComparison.OrdinalIgnoreCase) ||
            !Path.GetFileName(Bin).Equals("win64",StringComparison.OrdinalIgnoreCase) ||
            !File.Exists(Path.Combine(Bin,"launcher.dll"))) throw new InvalidDataException();
        SafeDirectory(Bin);
        SafeDirectory(Vault);
        SafeDirectory(Work);
        if (File.Exists(LogFile) && (File.GetAttributes(LogFile) & FileAttributes.ReparsePoint) != 0)
            throw new InvalidDataException();
    }
    static void ClearStage(string path)
    {
        if (!Directory.Exists(path)) return;
        SafeDirectory(path);
        foreach (string name in new[]{"d3d9.dll","GModTurbo.Update.exe","gmodturbo_probe.exe","d3d9_dxvk.dll","gmod_turbo.ini","dxvk.conf"})
            File.Delete(Path.Combine(path,name));
        if (Directory.GetFileSystemEntries(path).Length == 0) Directory.Delete(path);
    }
    static void CheckFiles(string dir, Dictionary<string,string> hashes)
    {
        foreach (var item in hashes)
            using (var sha = SHA256.Create())
            using (var file = File.OpenRead(Path.Combine(dir,item.Key)))
                if (BitConverter.ToString(sha.ComputeHash(file)).Replace("-","").ToLowerInvariant()!=item.Value)
                    throw new InvalidDataException("Staged file changed");
    }
    static void Revert()
    {
        string version = Transaction.Recover(Bin,"");
        if (!String.IsNullOrEmpty(version)) {
            Write(Blocked,version);
            Log("blocked after recovery " + version);
        }
    }
    static void Health(Process game)
    {
        if (!Transaction.Pending(Bin)) { Status("Idle"); return; }
        if (!Transaction.Interrupted(Bin)) {
            var timer = Stopwatch.StartNew();
            while (timer.Elapsed.TotalSeconds < 120) {
                if (File.Exists(Message("health")))
                {
                    if (File.ReadAllText(Message("health"))!=Trust.Version) break;
                    try {
                        Transaction.Recover(Bin,Trust.Version);
                        Status("Installed");
                        return;
                    } catch (InvalidOperationException) { break; }
                }
                if (game.WaitForExit(100) && !File.Exists(Message("health"))) break;
            }
        }
        Log("Startup not confirmed. Waiting for exit before rollback.");
        Status("Recovering");
        game.WaitForExit();
        Revert();
    }
    static void Restart()
    {
#if TURBO_LAB
        Log("Lab restart requested. Harness owns the isolated game launch.");
#else
        // Launch the Steam app only after an explicit Restart choice.
        Process.Start(new ProcessStartInfo("steam://rungameid/4000"){UseShellExecute=true});
        Log("Steam restart requested");
#endif
    }
    static void Update(Process game, Offer offer)
    {
        string path = Message("stage");
        bool prepared = false;
        if (Directory.Exists(path)) throw new IOException("Stage busy");
        Directory.CreateDirectory(path);
        try {
            Log("Download accepted " + offer.Version);
            var hashes = Feed.Download(offer,path);
            CheckFiles(path,hashes);
            Transaction.Prepare(Bin,path,offer.Version,hashes);
            prepared=true;
            Status("Ready",offer);
            var timer = Stopwatch.StartNew();
            string decision = "";
            while (timer.Elapsed.TotalMinutes < 15) {
                if (File.Exists(Message("choice"))) {
                    decision = File.ReadAllText(Message("choice"));
                    break;
                }
                if (game.WaitForExit(150) && !File.Exists(Message("choice"))) break;
            }
            if (decision!="exit" && decision!="restart") {
                Log("No installation consent. Cancelling.");
                Status("Cancelled");
                return;
            }
            Log("Installation accepted " + decision);
            Status("Scheduled");
            game.WaitForExit();
            Log("Game process exited");
            try {
                CheckFiles(path,hashes);
                Transaction.Apply(Bin,path,offer.Version);
                prepared=false;
            } catch {
                Write(Blocked,offer.Version);
                throw;
            }
            if (decision=="restart") Restart();
        } finally {
            if (prepared) {
                try { Transaction.Cancel(Bin); } catch (Exception e) { Log("Cancel " + e.GetType().Name); }
            }
            ClearStage(path);
        }
    }
    static void Run(Process game, string op, bool experimental, string requested)
    {
        Log("Worker " + Trust.Version + " " + op + " channel=" + (experimental ? "experimental" : "stable"));
        if (op=="health") { Health(game); return; }
        if (Transaction.Pending(Bin)) throw new InvalidOperationException("Recovery pending");
        if (op!="auto" && op!="manual" && op!="download") throw new ArgumentException();
        Offer offer = Feed.Check(Work,Trust.Version,experimental,op=="manual");
        if (op=="download") {
            if (offer==null || requested!=offer.Version) throw new InvalidDataException("Stale confirmation");
            Update(game,offer);
        } else if (offer==null) Status("Current");
        else if (op=="auto" && File.Exists(Blocked) && File.ReadAllText(Blocked)==offer.Version) Status("Reverted");
        else Status("Available",offer);
    }
    static int Fail(string phase, Exception e)
    {
        Log(phase + " " + e.GetType().Name + " " + e.Message);
        try { Status(phase); } catch (Exception) {}
        return 1;
    }
    public static int Main(string[] args)
    {
        int pid;
        if (args.Length!=5 || !Int32.TryParse(args[0],out pid) ||
            !Regex.IsMatch(args[1],@"\A[0-9a-f]{32}\z")) return 2;
        token=args[1];
        try { ValidateLocation(); } catch (Exception) { return 2; }
        Feed.Log = Transaction.Log = Log;
        ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
        try {
            using (var game = Process.GetProcessById(pid))
            {
                // Resolve and hold the original process handle before waiting.
                if (game.Handle == IntPtr.Zero || game.HasExited) return 2;
                using (var guard = File.Open(Path.Combine(Work,"worker.lock"),FileMode.OpenOrCreate,FileAccess.ReadWrite,FileShare.None))
                    Run(game,args[2],args[3]=="experimental",args[4]);
            }
            return 0;
        } catch (Feed.RateLimited e) { return Fail("Limited",e); }
          catch (WebException e) { return Fail("Offline",e); }
          catch (InvalidDataException e) { return Fail("Invalid",e); }
          catch (CryptographicException e) { return Fail("Invalid",e); }
          catch (Exception e) { return Fail("Failed",e); }
        finally {
            foreach (var ext in new[]{"health","choice"}) {
                try { File.Delete(Message(ext)); } catch (Exception) {}
            }
        }
    }
}
