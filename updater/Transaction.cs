using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Web.Script.Serialization;

// The PowerShell installer owns schema 7. Auto-update shares its lock, history
// and interrupted-operation format. Only this fixed set of binaries is writable.
internal static class Transaction
{
    internal static Action<string> Log = delegate {};
    static readonly string[] Binaries = {
        "d3d9_dxvk.dll", "gmodturbo_probe.exe", "GModTurbo.Update.exe", "d3d9.dll"
    };
    static readonly string[] Configs = { "dxvk.conf", "gmod_turbo.ini" };
    static readonly string[] Payload = new List<string>(Binaries) { Configs[0], Configs[1] }.ToArray();

    sealed class Snapshot
    {
        public string Id { get; set; }
        public Dictionary<string, string> Files { get; set; }
        public Dictionary<string, string> Planned { get; set; }
        public string UpdateVersion { get; set; }
    }
    sealed class Health
    {
        public string Id { get; set; }
        public string Version { get; set; }
    }
    sealed class State
    {
        public int Schema { get; set; }
        public List<Snapshot> History { get; set; }
        public Dictionary<string, string> Installed { get; set; }
        public Snapshot Pending { get; set; }
        public Snapshot Prepared { get; set; }
        public Health AwaitingHealth { get; set; }
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool GetDiskFreeSpaceEx(string path, out ulong available, IntPtr total, IntPtr free);

    static string Vault(string bin) { return Path.Combine(bin, "_gmod_turbo_v7"); }
    static string Journal(string bin) { return Path.Combine(Vault(bin), "state.json"); }
    static string Backup(string bin, Snapshot snapshot)
    {
        if (snapshot == null || !Regex.IsMatch(snapshot.Id ?? "", @"\A[a-fA-F0-9]{16}\z"))
            throw new InvalidDataException("Invalid snapshot ID.");
        return Path.Combine(Vault(bin), snapshot.Id);
    }

    static void Regular(string path, bool directory)
    {
        FileAttributes attributes = File.GetAttributes(path);
        if ((attributes & FileAttributes.ReparsePoint) != 0 ||
            ((attributes & FileAttributes.Directory) != 0) != directory)
            throw new InvalidDataException("Unexpected file type or link: " + path);
    }

    static FileStream Lock(string bin)
    {
        Regular(bin, true);
        Regular(Path.Combine(bin, "launcher.dll"), false);
        Regular(Vault(bin), true);
        Regular(Journal(bin), false);
        string path = Path.Combine(Vault(bin), "setup.lock");
        if (File.Exists(path)) Regular(path, false);
        return File.Open(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
    }

    static State Read(string bin)
    {
        Regular(bin, true);
        Regular(Vault(bin), true);
        string path = Journal(bin);
        Regular(path, false);
        if (new FileInfo(path).Length > 1024 * 1024)
            throw new InvalidDataException("Oversized setup state.");
        string json;
        using (var input = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.Read | FileShare.Delete))
        using (var reader = new StreamReader(input, Encoding.UTF8))
            json = reader.ReadToEnd();
        var state = new JavaScriptSerializer().Deserialize<State>(json);
        if (state == null || state.Schema != 7 || state.History == null)
            throw new InvalidDataException("Invalid setup state.");
        var ids = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var snapshot in state.History)
            if (!ids.Add(Backup(bin, snapshot))) throw new InvalidDataException("Duplicate snapshot ID.");
        if ((state.Prepared != null && !ids.Add(Backup(bin, state.Prepared))) ||
            (Interrupted(state) && !ids.Add(Backup(bin, state.Pending))))
            throw new InvalidDataException("Snapshot already in use.");
        return state;
    }

    // Windows scanners can briefly retain the file. These errors leave both
    // names intact. Never retry a partially completed ReplaceFile operation.
    static void Replace(string source, string target, string before, string after)
    {
        for (int attempt = 0; ; attempt++) {
            try {
                if ((before != null && Digest(target) != before) || (after != null && Digest(source) != after))
                    throw new InvalidDataException("File changed during replacement: " + target);
                File.Replace(source, target, null);
                return;
            } catch (IOException ex) {
                int error = ex.HResult & 0xffff;
                if (attempt >= 5 || (error != 32 && error != 33 && error != 1175)) throw;
                Thread.Sleep((attempt + 1) * 50);
            }
        }
    }

    // Both names live in reserved updater directories under setup.lock. A
    // previous writer may have stopped after flushing but before the rename.
    static void RemoveTemp(string path)
    {
        if (!File.Exists(path)) return;
        Regular(path, false);
        File.Delete(path);
    }

    static void Save(string bin, State state)
    {
        string path = Journal(bin);
        byte[] bytes = Encoding.UTF8.GetBytes(new JavaScriptSerializer().Serialize(state));
        if (bytes.Length > 1024 * 1024) throw new InvalidDataException("Oversized setup state.");
        string temp = Path.Combine(Vault(bin), "state.update.tmp");
        RemoveTemp(temp);
        try {
            using (var output = File.Open(temp, FileMode.CreateNew, FileAccess.Write, FileShare.None)) {
                output.Write(bytes, 0, bytes.Length);
                output.Flush(true);
            }
            Regular(path, false);
            Replace(temp, path, null, null);
        } finally { File.Delete(temp); }
    }

    static string Digest(string path)
    {
        Regular(path, false);
        using (var input = File.OpenRead(path))
        using (var sha = SHA256.Create())
            return BitConverter.ToString(sha.ComputeHash(input)).Replace("-", "");
    }

    static void Verify(string dir, Dictionary<string, string> expected, string[] names)
    {
        Regular(dir, true);
        foreach (string name in names) {
            string hash;
            if (expected == null || !expected.TryGetValue(name, out hash) ||
                !String.Equals(Digest(Path.Combine(dir, name)), hash, StringComparison.OrdinalIgnoreCase))
                throw new InvalidDataException("Unexpected or unmanaged file: " + name);
        }
    }

    static void CheckStage(string bin, string staged)
    {
        string root = Path.Combine(Vault(bin), "updates") + Path.DirectorySeparatorChar;
        string full = Path.GetFullPath(staged);
        if (!full.StartsWith(root, StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException("Invalid update directory.");
        for (var dir = new DirectoryInfo(full); dir != null && dir.FullName.Length >= root.Length - 1; dir = dir.Parent)
            Regular(dir.FullName, true);
    }

    internal static Func<string, ulong> AvailableBytes = delegate(string bin)
    {
        ulong available;
        if (!GetDiskFreeSpaceEx(bin, out available, IntPtr.Zero, IntPtr.Zero))
            throw new Win32Exception(Marshal.GetLastWin32Error());
        return available;
    };

    static void Space(string bin, string dir, string[] names)
    {
        ulong required = 8 * 1024 * 1024;
        foreach (string name in names)
            required = checked(required + (ulong)new FileInfo(Path.Combine(dir, name)).Length);
        if (AvailableBytes(bin) < required) throw new IOException("Insufficient free space for update.");
    }

    static void Copy(string source, string dest)
    {
        Regular(source, false);
        using (var input = File.OpenRead(source))
        using (var output = File.Open(dest, FileMode.CreateNew, FileAccess.Write, FileShare.None)) {
            input.CopyTo(output);
            output.Flush(true);
        }
    }

    // Never delete a history entry, walk an unknown directory, or follow a link.
    static void Discard(string bin, State state, Snapshot old)
    {
        if (old == null) return;
        try {
            string dir = Backup(bin, old);
            foreach (var item in state.History)
                if (String.Equals(item.Id, old.Id, StringComparison.OrdinalIgnoreCase)) return;
            Regular(dir, true);
            RemoveTemp(Path.Combine(dir, "swap.tmp"));
            foreach (string name in Payload) {
                string path = Path.Combine(dir, name);
                if (File.Exists(path) && Digest(path) == old.Files[name]) File.Delete(path);
            }
            Directory.Delete(dir, false);
        } catch (Exception ex) { Log("Backup retained: " + ex.Message); }
    }

    static void Idle(State state)
    {
        if (state.Pending != null || state.AwaitingHealth != null)
            throw new InvalidOperationException("An update is already in progress.");
        if (state.Installed == null || state.History.Count == 0)
            throw new InvalidOperationException("A managed Turbo installation is required.");
    }

    public static void Prepare(string bin, string staged, string version, Dictionary<string, string> hashes)
    {
        using (Lock(bin)) {
            State state = Read(bin);
            Idle(state);
            CheckStage(bin, staged);
            if (String.IsNullOrEmpty(version)) throw new InvalidDataException("Missing version.");
            var planned = new Dictionary<string, string>();
            foreach (string name in Payload) planned.Add(name, hashes[name.ToLowerInvariant()].ToUpperInvariant());
            Verify(staged, planned, Payload);
            Space(bin, bin, Payload);
            var backup = new Snapshot {
                Id = Guid.NewGuid().ToString("N").Substring(0, 16),
                Files = new Dictionary<string, string>(), Planned = planned, UpdateVersion = version
            };
            foreach (string name in Payload) backup.Files[name] = Digest(Path.Combine(bin, name));
            EnsureOwned(state, backup);
            string dir = Backup(bin, backup);
            Log("Preparing snapshot " + backup.Id + " for " + version);
            if (Directory.Exists(dir)) throw new IOException("Snapshot directory already exists.");
            var previous = state.Prepared;
            // Publish ownership before writing any backup data. A terminated
            // preparation can be cancelled, but cannot pass Apply's hash checks.
            state.Prepared = backup;
            Save(bin, state);
            Discard(bin, state, previous);
            Directory.CreateDirectory(dir);
            Regular(dir, true);
            string temp = Path.Combine(dir, "swap.tmp");
            try {
                foreach (string name in Payload) {
                    Copy(Path.Combine(bin, name), temp);
                    File.Move(temp, Path.Combine(dir, name));
                }
                Verify(dir, backup.Files, Payload);
                Space(bin, staged, Binaries);
            } catch {
                state.Prepared = null;
                Save(bin, state);
                Discard(bin, state, backup);
                throw;
            }
            Log("Verified snapshot " + backup.Id);
        }
    }

    public static void Cancel(string bin)
    {
        using (Lock(bin)) {
            State state = Read(bin);
            var old = state.Prepared;
            if (old == null) return;
            Idle(state);
            state.Prepared = null;
            Save(bin, state);
            Discard(bin, state, old);
            Log("Cancelled preparation for " + old.UpdateVersion);
        }
    }

    static void EnsureOwned(State state, Snapshot snapshot)
    {
        foreach (string name in Binaries)
            if (!String.Equals(snapshot.Files[name], state.Installed[name], StringComparison.OrdinalIgnoreCase))
                throw new InvalidDataException("Stale or unmanaged backup: " + name);
    }

    // A config can change while the game is still running. Copy its final bytes
    // into the PowerShell history before the first binary is replaced.
    static void RefreshConfigs(string bin, Snapshot backup)
    {
        string dir = Backup(bin, backup);
        foreach (string name in Configs) {
            string source = Path.Combine(bin, name);
            string hash = Digest(source);
            if (hash != backup.Files[name]) {
                string path = Path.Combine(dir, name);
                string temp = Path.Combine(dir, "swap.tmp");
                try {
                    Copy(source, temp);
                    Replace(temp, path, backup.Files[name], hash);
                } finally { File.Delete(temp); }
                backup.Files[name] = hash;
            }
            backup.Planned[name] = hash;
        }
    }

    // Check all destinations before mutation, then again immediately before
    // each atomic replace. The same operation is repeatable after interruption.
    static void Preflight(string bin, Dictionary<string, string> from, Dictionary<string, string> to)
    {
        foreach (string name in Binaries) {
            string path = Path.Combine(bin, name);
            string actual = Digest(path);
            if (actual == to[name]) continue;
            if (actual != from[name]) throw new InvalidDataException("Installed binary changed: " + name);
            using (File.Open(path, FileMode.Open, FileAccess.ReadWrite, FileShare.None)) {}
        }
    }

    static void Swap(string bin, string source, Snapshot snapshot, bool undo)
    {
        var from = undo ? snapshot.Planned : snapshot.Files;
        var to = undo ? snapshot.Files : snapshot.Planned;
        string temp = Path.Combine(Backup(bin, snapshot), "swap.tmp");
        foreach (string name in Binaries) {
            string path = Path.Combine(bin, name);
            if (Digest(path) == to[name]) continue;
            Log((undo ? "Restoring " : "Replacing ") + name);
            try {
                Copy(Path.Combine(source, name), temp);
                Replace(temp, path, from[name], to[name]);
                if (Digest(path) != to[name]) throw new IOException("Replacement failed: " + name);
                Log("Verified " + name + " " + to[name]);
            } finally { File.Delete(temp); }
        }
        Verify(bin, to, Binaries);
    }

    public static void Apply(string bin, string staged, string version)
    {
        using (Lock(bin)) {
            State state = Read(bin);
            Idle(state);
            Snapshot snapshot = state.Prepared;
            if (snapshot == null || snapshot.UpdateVersion != version)
                throw new InvalidOperationException("No matching update prepared.");
            string dir = Backup(bin, snapshot);
            CheckStage(bin, staged);
            Verify(staged, snapshot.Planned, Payload);
            Verify(dir, snapshot.Files, Payload);
            Verify(bin, state.Installed, Binaries);
            EnsureOwned(state, snapshot);
            Space(bin, staged, Binaries);
            Preflight(bin, snapshot.Files, snapshot.Planned);
            RefreshConfigs(bin, snapshot);
            Verify(dir, snapshot.Files, Configs);
            state.Prepared = null;
            state.Pending = snapshot;
            Save(bin, state);
            try {
                Swap(bin, staged, snapshot, false);
                state.History.Add(new Snapshot { Id = snapshot.Id, Files = snapshot.Files, UpdateVersion = version });
                state.Installed = snapshot.Planned;
                state.Pending = null;
                state.AwaitingHealth = new Health { Id = snapshot.Id, Version = version };
                Save(bin, state);
            } catch {
                // Use only the durable journal, even if the final commit failed.
                Rollback(bin, Read(bin));
                throw;
            }
            Log("Awaiting startup confirmation for " + version);
        }
    }

    static bool Interrupted(State state)
    {
        return state.Pending != null && !String.IsNullOrEmpty(state.Pending.UpdateVersion);
    }

    public static bool Interrupted(string bin)
    {
        return File.Exists(Journal(bin)) && Interrupted(Read(bin));
    }

    public static bool Pending(string bin)
    {
        if (!File.Exists(Journal(bin))) return false;
        var state = Read(bin);
        return Interrupted(state) || state.AwaitingHealth != null;
    }

    static Snapshot Latest(State state)
    {
        if (state.History.Count < 2 || state.History[state.History.Count - 1].Id != state.AwaitingHealth.Id)
            throw new InvalidDataException("Missing update snapshot.");
        return state.History[state.History.Count - 1];
    }

    static string Rollback(string bin, State state)
    {
        if (state.AwaitingHealth != null) {
            if (state.Pending != null) throw new InvalidDataException("Conflicting setup operations.");
            Snapshot last = Latest(state);
            last.Planned = state.Installed;
            last.UpdateVersion = state.AwaitingHealth.Version;
            Verify(Backup(bin, last), last.Files, Binaries);
            state.History.RemoveAt(state.History.Count - 1);
            state.Installed = last.Files;
            state.Pending = last;
            state.AwaitingHealth = null;
            Save(bin, state);
        }
        if (!Interrupted(state)) return null; // PowerShell owns manual interruptions.
        var snapshot = state.Pending;
        EnsureOwned(state, snapshot);
        string dir = Backup(bin, snapshot);
        Log("Rolling back " + snapshot.UpdateVersion + " from " + snapshot.Id);
        Verify(dir, snapshot.Files, Binaries);
        RemoveTemp(Path.Combine(dir, "swap.tmp"));
        Preflight(bin, snapshot.Planned, snapshot.Files);
        Swap(bin, dir, snapshot, true);
        state.Installed = snapshot.Files;
        state.Pending = null;
        Save(bin, state);
        Discard(bin, state, snapshot);
        Log("Restored snapshot " + snapshot.Id);
        return snapshot.UpdateVersion;
    }

    public static string Recover(string bin, string healthyVersion)
    {
        using (Lock(bin)) {
            State state = Read(bin);
            if (String.IsNullOrEmpty(healthyVersion)) return Rollback(bin, state);
            if (Interrupted(state) || (state.AwaitingHealth != null && state.AwaitingHealth.Version != healthyVersion))
                throw new InvalidOperationException("Rollback requires game exit.");
            if (state.AwaitingHealth == null) return null;
            Latest(state);
            Verify(bin, state.Installed, Binaries);
            state.AwaitingHealth = null;
            Save(bin, state);
            Log("Confirmed startup of " + healthyVersion);
            return null;
        }
    }
}
