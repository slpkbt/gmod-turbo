"""Windows-only loopback test of the actual helper and setup, using an inert DLL instead of GMod."""
import base64
import contextlib
import http.server
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
import time
import uuid
import zipfile

from feed import (API, BIN, CSP, EXE, Fixture, MANIFEST, NAMES, PACKAGE, ROOT,
                  SIGNATURE, WEB, feed, release, sha)

OLD, NEW = '7.0.0', '7.1.0'
SCRIPTS = ROOT / 'scripts'
CONFIGS = {'gmod_turbo.ini', 'dxvk.conf'}


def powershell(script, *args, env=None):
    subprocess.run(['pwsh', '-NoProfile', '-NonInteractive', '-File', script, *args],
                   check=True, timeout=60, env=env)


def fixture(root, version, port):
    tree = root / version
    tree.mkdir()
    powershell(SCRIPTS / 'build-updater.ps1', '-Stage', tree, '-Version', version,
               '-PublicPath', root / 'fixture.xml', '-LabPort', str(port))
    src = tree / 'test.c'
    src.write_text('__declspec(dllexport) int revision(void) { return %d; }\n' % (version == NEW))
    subprocess.run(['zig', 'cc', '-shared', '-target', 'x86_64-windows-gnu',
                    src, '-o', tree / 'd3d9.dll'], cwd=tree, check=True, timeout=180)
    shutil.copyfile(tree / 'd3d9.dll', tree / 'd3d9_dxvk.dll')
    shutil.copyfile(tree / EXE, tree / 'gmodturbo_probe.exe')
    for name in CONFIGS:
        (tree / name).write_text('user ' + version)
    lines = ''.join(f'{sha((tree / f).read_bytes())}  bin/win64/{f}\r\n' for f in NAMES)
    (tree / 'payload.sha256').write_bytes(lines.encode())
    return tree


def prepare(root, server):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    # Both workers trust only this throwaway key. No release credentials are used.
    key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
    n = base64.b64encode(key.public_key().public_numbers().n.to_bytes(384, 'big')).decode()
    public = root / 'fixture.xml'
    public.write_text(f'<RSAKeyValue><Modulus>{n}</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>')
    old, new = [fixture(root, v, server.server_port) for v in (OLD, NEW)]
    src = root / 'peer.c'
    src.write_text(r"""
#include <windows.h>
#include <stdio.h>
int main(void) {
    HMODULE h = LoadLibraryW(L"d3d9.dll");
    if (!h) return 1;
    int (*revision)(void) = (int (*)(void)) GetProcAddress(h, "revision");
    if (!revision) return 2;
    printf("%d\n", revision());
    fflush(stdout);
    getchar();
    FreeLibrary(h);
    return 0;
}
""")
    subprocess.run(['zig', 'cc', '-target', 'x86_64-windows-gnu', src, '-o', root / 'peer.exe'],
                   cwd=root, check=True, timeout=180)
    with zipfile.ZipFile(root / PACKAGE, 'w', zipfile.ZIP_DEFLATED) as archive:
        archive.write(new / 'payload.sha256', 'GModTurbo-x64/payload.sha256')
        for name in NAMES:
            archive.write(new / name, BIN + name)
    material = key.private_bytes(serialization.Encoding.DER, serialization.PrivateFormat.PKCS8,
                                 serialization.NoEncryption())
    powershell(SCRIPTS / 'update-manifest.ps1', '-OutRoot', root, '-Version', NEW,
               '-PublicPath', public, '-SignFromEnvironment',
               env=dict(os.environ, TURBO_SIGNING_KEY=base64.b64encode(material).decode()))
    server.requests = []
    server.routes = {API: feed([release(size=(root / PACKAGE).stat().st_size)])}
    for name in (MANIFEST, SIGNATURE, PACKAGE):
        server.routes[WEB + name] = 200, {}, (root / name).read_bytes()
    bundle = root / 'bundle'
    files = bundle / 'bin/win64'
    files.mkdir(parents=True)
    for name in NAMES:
        shutil.copyfile(old / name, files / name)
    for name in ('setup.ps1', 'install.ps1', 'uninstall.ps1'):
        shutil.copyfile(SCRIPTS / name, bundle / name)
    shutil.copyfile(old / 'payload.sha256', bundle / 'payload.sha256')
    return bundle


@contextlib.contextmanager
def peer(path, expected):
    # A child actually loads the proxy fixture, calls its export and stays alive until released.
    proc = subprocess.Popen([path.with_name('peer.exe')],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    try:
        assert proc.stdout.readline().strip() == str(expected).encode(), 'wrong DLL loaded'
        yield proc
    finally:
        if proc.poll() is None:
            proc.stdin.close()
        assert proc.wait(timeout=15) == 0


class Worker:
    def __init__(self, process, target, op):
        token = uuid.uuid4().hex
        work = target / '_gmod_turbo_v7/updates'
        work.mkdir(exist_ok=True)
        binary = work / (token + '.exe')
        shutil.copyfile(target / EXE, binary)
        self.file = lambda suffix: work / (token + '.' + suffix)
        self.proc = subprocess.Popen([binary, str(process.pid), token, op, 'stable', NEW])

    def send(self, ext, value):
        tmp = self.file('tmp')
        tmp.write_text(value)
        tmp.replace(self.file(ext))

    def phase(self, expected):
        end = time.monotonic() + 20
        while time.monotonic() < end:
            code = self.proc.poll()
            try:
                line = self.file('out').read_text('utf-8').splitlines()[0]
            except (FileNotFoundError, PermissionError):
                line = None
            if line == expected:
                return
            if code is not None:
                raise AssertionError((expected, line, code))
            time.sleep(0.01)
        raise AssertionError((expected, line, 'timeout'))

    def finished(self, status=0):
        assert self.proc.wait(timeout=20) == status
        assert not any(self.file(f).exists() for f in ('stage', 'choice', 'health'))


def bridge(root, target, verify):
    # Run the real C++ watcher without loading game code or opening a window.
    binary = target / 'watcher.exe'
    digest = sha((target / EXE).read_bytes())
    subprocess.run(['zig', 'c++', '-std=c++20', '-target', 'x86_64-windows-gnu', '-g0',
                    '-DTURBO_UPDATES', f'-DTURBO_VERSION="{OLD}"', f'-DTURBO_WORKER_HASH="{digest}"',
                    '-I' + str(ROOT / 'src'), ROOT / 'tests/update_review.cpp', ROOT / 'src/updates.cpp',
                    '-ladvapi32', '-luser32', '-o', binary], cwd=root, check=True, timeout=240)

    def watch(mode):
        subprocess.run([binary, mode], cwd=target, check=True, timeout=20)

    work = target / '_gmod_turbo_v7/updates'
    watch('cancel')
    assert not verify(OLD)
    cached = work / ('worker-' + digest + '.exe')
    assert sha(cached.read_bytes()) == digest
    cached.write_bytes(b'incomplete')
    watch('skip')
    assert sha(cached.read_bytes()) == digest
    print('PASS automatic repair of truncated worker cache')
    watch('later')
    watch('deferred')
    print('PASS watcher offer, skip across processes, manual override, persisted reminder')

    # Reuse the transaction fixture with its simulated exit moved to the last step
    # before proxy replacement. Only the temporary copy has a different checkpoint.
    template = (ROOT / 'tests/transaction.cs').read_text('utf-8')
    checkpoint = 'Verified d3d9_dxvk.dll '
    assert template.count(checkpoint) == 1
    source = root / 'interrupt.cs'
    source.write_text(template.replace(checkpoint, 'Verified ' + EXE + ' '))
    harness = root / 'transaction.exe'
    subprocess.run([CSP, '/nologo', '/platform:x64', '/r:System.Web.Extensions.dll',
                    '/out:' + str(harness), ROOT / 'updater/Transaction.cs', source], check=True)
    stage = work / 'fixture'
    stage.mkdir()
    for name in NAMES:
        shutil.copyfile(root / NEW / name, stage / name)
    subprocess.run([harness, 'prepare', target], check=True, timeout=10)
    assert subprocess.run([harness, 'interrupt', target], timeout=10).returncode == 13
    assert (target / EXE).read_bytes() == (root / NEW / EXE).read_bytes()
    assert (target / 'd3d9.dll').read_bytes() == (root / OLD / 'd3d9.dll').read_bytes()
    try:
        watch('interrupt')
    finally:
        time.sleep(0.5)
    end = time.monotonic() + 15
    while not (work / 'blocked.txt').exists() and time.monotonic() < end:
        time.sleep(0.05)
    assert (work / 'blocked.txt').read_text() == NEW
    assert not verify(OLD)
    print('PASS interrupted helper swap, cached worker invoked by old proxy, automatic rollback')


def scenarios(root, server):
    bundle = prepare(root, server)
    untouched = ('launcher.dll', 'other.dll', 'profile.json', 'locale.ini')

    def install(game):
        target = game / 'bin/win64'
        target.mkdir(parents=True)
        for name in untouched:
            (target / name).write_bytes(b'original')
        powershell(bundle / 'install.ps1', '-GModPath', game)
        return target, target / '_gmod_turbo_v7'

    game = root / 'Mock Game'
    target, vault = install(game)
    shutil.copyfile(root / 'peer.exe', target / 'peer.exe')
    proxy = target / 'd3d9.dll'

    def state():
        return json.loads((vault / 'state.json').read_bytes())

    def verify(version):
        record = state()
        for f in set(NAMES) - CONFIGS:
            expected = sha((root / version / f).read_bytes())
            assert sha((target / f).read_bytes()) == expected == record['Installed'][f].lower(), f
        assert all((target / f).read_bytes() == b'original' for f in untouched)
        assert not record.get('Pending') and not record.get('Prepared')
        return record.get('AwaitingHealth')

    def ready(proc):
        task = Worker(proc, target, 'download')
        task.phase('Ready')
        assert state()['Prepared']['UpdateVersion'] == NEW
        return task

    with peer(proxy, 0) as proc:
        task = Worker(proc, target, 'manual')
        task.finished()
        task.phase('Available')
        assert server.requests == [API]
        for asset in (SIGNATURE, PACKAGE):
            item = server.routes[WEB + asset]
            data = item[2]
            server.routes[WEB + asset] = 200, {}, bytes([data[0] ^ 1]) + data[1:]
            task = Worker(proc, target, 'download')
            task.finished(1)
            task.phase('Invalid')
            server.routes[WEB + asset] = item
            assert not verify(OLD)
        task = ready(proc)
        task.send('choice', 'cancel')
        task.finished()
        task.phase('Cancelled')
        assert not verify(OLD)
        task = ready(proc)
    task.finished()
    assert not verify(OLD)
    print('PASS offer, invalid signature, invalid ZIP hash, cancel, exit without consent')

    def apply(fast=False):
        with peer(proxy, 0) as proc:
            task = ready(proc)
            (target / 'gmod_turbo.ini').write_bytes(b'custom settings')
            task.send('choice', 'exit')
            if not fast:
                task.phase('Scheduled')
                assert task.proc.poll() is None
                assert proxy.read_bytes() == (root / OLD / 'd3d9.dll').read_bytes()
        task.finished()
        assert verify(NEW)['Version'] == NEW
        assert (target / 'gmod_turbo.ini').read_bytes() == b'custom settings'

    apply()
    with peer(proxy, 1) as proc:
        task = Worker(proc, target, 'health')
        time.sleep(0.6)
        assert task.proc.poll() is None
    task.finished()
    assert not verify(OLD)
    assert (vault / 'updates/blocked.txt').read_text() == NEW
    with peer(proxy, 0) as proc:
        task = Worker(proc, target, 'auto')
        task.finished()
        task.phase('Reverted')
    print('PASS held DLL, exit swap, failed startup rollback and no repeat offer')

    with peer(proxy, 0) as second:
        with peer(proxy, 0) as proc:
            task = ready(proc)
            task.send('choice', 'exit')
            task.phase('Scheduled')
        task.finished(1)
        assert not verify(OLD) and second.poll() is None
        print('PASS second process still holding DLL, no partial installation')

    apply()
    with peer(proxy, 1) as proc:
        task = Worker(proc, target, 'health')
        task.send('health', NEW)
        task.finished()
        task.phase('Installed')
        assert not verify(NEW)
        task = Worker(proc, target, 'auto')
        task.finished()
        task.phase('Current')
    assert len(state()['History']) == 2
    (target / 'dxvk.conf').write_bytes(b'custom backend')
    powershell(bundle / 'uninstall.ps1', '-GModPath', game, '-Rollback')
    assert not verify(OLD)
    assert (target / 'dxvk.conf').read_bytes() == b'custom backend'
    print('PASS positive startup, no repeat offer, manual rollback, preservation of edits')
    for version in (OLD, NEW):
        print(version, sha((root / version / 'd3d9.dll').read_bytes()))
    apply(fast=True)
    print('PASS consent followed immediately by process exit')
    with peer(proxy, 1) as proc:
        task = Worker(proc, target, 'health')
        task.send('health', OLD)
        task.phase('Recovering')
        assert verify(NEW)['Version'] == NEW
    task.finished()
    assert not verify(OLD)
    print('PASS mismatched health receipt, rollback only after exit')
    target, vault = install(root / 'Watcher Game')
    bridge(root, target, verify)


def run():
    base = ROOT / 'dist/review-up'
    base.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=base) as folder:
        root = Path(folder)
        with http.server.ThreadingHTTPServer(('127.0.0.1', 0), Fixture) as server:
            threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                scenarios(root, server)
            except Exception:
                for log in root.glob('*/bin/win64/_gmod_turbo_v7/updates/update.log'):
                    print(log.read_text('utf-8')[-1600:])
                raise
            finally:
                server.shutdown()


if __name__ == '__main__':
    run()
