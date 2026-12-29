"""Control a marked, disposable SRCDS copy. No client launch or network requests.

python tests/local_server.py start --root <lab-server>
python tests/local_server.py status --root <lab-server>
python tests/local_server.py stop --root <lab-server>
python tests/local_server.py summary --root <lab-server>

Use game_lab.py --server <lab-server> --warm 3 --duration 4 --trace-server.
The raw console log stays in the lab. Only allowlisted fields leave the parser.
"""
import argparse
import ctypes as ct
from ctypes import wintypes as wt
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
import uuid

import psutil

HERE = Path(__file__).resolve().parent
HOST, PORT = '127.0.0.1', 27170
EXE = 'srcds_win64.exe'
STATE = 'lab.run.json'
LOG = 'garrysmod/console.log'


def parse_log(text, tag):
    """Parse only this run's log slice. Never return raw player or packet lines."""
    def last(pattern, default=None):
        found = re.findall(pattern, text, re.I | re.M)
        return found[-1] if found else default

    def setting(name):
        if re.search(r'(?im)^.*(?:unknown command|not found)[ :"\x27]*' + name + r'\b', text):
            return 'unsupported'
        value = last(r'^\s*"?' + name + r'"?\s*(?:=|:)\s*"?([01])\b')
        return int(value) if value else 'unverified'

    address = last(r'^udp/ip\s*:\s*([.\d]+:\d+)')
    players = last(r'^players\s*:\s*(\d+) humans?,\s*(\d+) bots?')
    return dict(
        marker=bool(re.search(r'(?m)^' + re.escape(tag) + r'\s*$', text)),
        hostname_ok=last(r'^hostname\s*:\s*(\S+)') == tag,
        loopback_status=address == f'{HOST}:{PORT}' if address else None,
        map_ok=last(r'^map\s*:\s*(\w+)') == 'gm_construct',
        version=last(r'^version\s*:\s*([\d./]+(?: \d+)?)'),
        protocol=last(r'^Protocol version\s+(\d+)'),
        exe_version=last(r'^Exe version\s+([\d./]+)'),
        humans=int(players[0]) if players else None, bots=int(players[1]) if players else None,
        net_showudp=setting('net_showudp'), net_showudp_wire=setting('net_showudp_wire'),
        udp_in_lines=len(re.findall(r'(?im)^.*\bUDP\b.*(?:<-|\brecv\b|\breceived\b)', text)),
        udp_out_lines=len(re.findall(r'(?im)^.*\bUDP\b.*(?:->|\bsend\b|\bsent\b)', text)),
        challenge_lines=len(re.findall(r'(?im)^.*\b(?:getchallenge|challenge)\b', text)),
        loopback_connected_lines=len(re.findall(r'(?im)^.*connected \("?127\.0\.0\.1:', text)),
    )


def snapshot(root, run):
    path = root / LOG
    if not path.exists():
        return parse_log('', run['tag'])
    with path.open('rb') as log:
        log.seek(run['offset'])
        end = run.get('end')
        data = log.read(-1 if end is None else max(0, end - run['offset']))
    return parse_log(data.decode('utf-8', errors='replace'), run['tag'])


def server_pids(root):
    result = set()
    for p in psutil.process_iter(['name']):
        if (p.info['name'] or '').lower() == EXE:
            try:
                if Path(p.exe()).resolve() == root / EXE:
                    result.add(p.pid)
            except psutil.NoSuchProcess:
                continue
    return result


def bindings():
    return [(c.pid, c.laddr.ip) for c in psutil.net_connections('udp')
            if c.laddr and c.laddr.port == PORT]


def owner(root, run):
    proc = psutil.Process(run['pid'])
    args = proc.cmdline()
    expected = ('+hostname', run['tag']), ('-ip', HOST), ('-port', str(PORT))
    if (proc.create_time() != run['created'] or Path(proc.exe()).resolve() != root / EXE
            or int((root / 'lab.pid').read_text()) != proc.pid
            or not re.fullmatch(r'T7Lab[0-9a-f]{12}', run['tag'])
            or not set(expected).issubset(zip(args, args[1:])) or not proc.is_running()):
        raise RuntimeError('Lab process identity mismatch')
    return proc


def console(root, run, action):
    # Run only in a helper process, preserving the caller's console handles.
    class Key(ct.Structure):
        _fields_ = [('down', wt.BOOL), ('count', wt.WORD), ('vk', wt.WORD),
                    ('scan', wt.WORD), ('ch', wt.WCHAR), ('state', wt.DWORD)]

    class Record(ct.Structure):
        _fields_ = [('type', wt.WORD), ('key', Key)]

    kernel = ct.WinDLL('kernel32', use_last_error=True)
    pid = owner(root, run).pid
    kernel.FreeConsole()
    if not kernel.AttachConsole(pid):
        raise ct.WinError(ct.get_last_error())
    try:
        ids = (wt.DWORD * 3)()
        if kernel.GetConsoleProcessList(ids, len(ids)) != 2 or set(ids[:2]) != {pid, os.getpid()}:
            raise RuntimeError('Refusing to write to a shared console')
        owner(root, run)
        # SRCDS may discard everything past the first return from a single input batch.
        command = {'stop':'quit','status':'status','trace':'net_showudp 1','wire':'net_showudp_wire 1','readtrace':'net_showudp','readwire':'net_showudp_wire'}[action]+'\r'
        records = [Record(1, Key(d, 1, ord(ch.upper()), 0, ch, 0)) for ch in command for d in (1, 0)]
        kernel.CreateFileW.restype = wt.HANDLE
        handle = wt.HANDLE(kernel.CreateFileW('CONIN$', 0xc0000000, 3, None, 3, 0, None))
        if handle.value == wt.HANDLE(-1).value:
            raise ct.WinError(ct.get_last_error())
        try:
            n = wt.DWORD()
            if (not kernel.WriteConsoleInputW(handle, (Record * len(records))(*records), len(records), ct.byref(n))
                    or n.value != len(records)):
                raise RuntimeError('Incomplete console input')
        finally:
            kernel.CloseHandle(handle)
    finally:
        kernel.FreeConsole()


def send(root, run, action):
    owner(root, run)
    result = subprocess.run([sys.executable, __file__, action, '--root', str(root), '--console', run['tag']],
                            creationflags=subprocess.CREATE_NO_WINDOW)
    if result.returncode:
        raise RuntimeError('Lab console unavailable')


def save(root, run):
    temp = root / 'lab.run.tmp'
    temp.write_text(json.dumps(run), encoding='ascii')
    temp.replace(root / STATE)


def stop(root, run):
    proc = owner(root, run)
    send(root, run, 'stop')
    proc.wait(timeout=20)
    run['end'] = (root / LOG).stat().st_size if (root / LOG).exists() else 0
    save(root, run)
    if bindings() or server_pids(root):
        raise RuntimeError('Server exited but lab port or copy is still in use')


def start(root, args):
    if bindings() or server_pids(root):
        raise RuntimeError('Lab copy or UDP port already in use')
    for side in ('server', 'client'):
        lua = (HERE / f'lab_{side}.lua').read_text(encoding='utf-8')
        lua = lua.replace('__SCENE__', 'empty').replace('__WARM__', str(args.warm))
        lua = lua.replace('__DURATION__', str(args.duration)).replace('__CAPTURE__', 'false')
        (root / 'garrysmod/lua/autorun' / side / 't7_lab.lua').write_text(lua, encoding='utf-8')
    (root / 'lab.ip').write_text(HOST, encoding='ascii')
    tag = 'T7Lab' + uuid.uuid4().hex[:12]
    offset = (root / LOG).stat().st_size if (root / LOG).exists() else 0
    cmd = [str(root / EXE), '-console', '-game', 'garrysmod', '-nocrashdialog', '-nomaster',
           '-noworkshop', '-noaddons', '-condebug', '-ip', HOST, '-port', str(PORT),
           '+sv_lan', '1', '+sv_hibernate_think', '1', '+hostname', tag, '+maxplayers', '2',
           '+developer', '1', '+echo', tag, '+version', '+find', 'net_showudp',
           '+net_showudp', '1', '+net_showudp_wire', '1', '+gamemode', 'sandbox', '+map', 'gm_construct',
           '+status']
    si = subprocess.STARTUPINFO()
    si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    si.wShowWindow = 0
    child = subprocess.Popen(cmd, cwd=root, startupinfo=si, creationflags=subprocess.CREATE_NEW_CONSOLE)
    run = dict(pid=child.pid, created=psutil.Process(child.pid).create_time(), tag=tag, offset=offset)
    (root / 'lab.pid').write_text(str(child.pid), encoding='ascii')
    save(root, run)
    try:
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            if child.poll() is not None:
                raise RuntimeError('SRCDS exited during startup')
            bound = bindings()
            if bound and bound != [(child.pid, HOST)]:
                raise RuntimeError('Unexpected UDP owner or non-loopback binding')
            if bound and server_pids(root) == {child.pid}:
                for action in ('trace','wire','readtrace','readwire','status'):
                    send(root, run, action)
                    time.sleep(.2)
                await_status(root, run, offset, deadline)
                return run
            time.sleep(.25)
        raise RuntimeError('Lab did not bind UDP in time')
    except BaseException:
        if child.poll() is None:
            stop(root, run)
        raise


def await_status(root, run, offset, deadline):
    while time.monotonic() < deadline:
        info = snapshot(root, dict(run, offset=offset))
        if info['hostname_ok'] and info['map_ok'] and info['humans'] is not None:
            owner(root, run)
            if not info['loopback_status'] or bindings() != [(run['pid'], HOST)] or server_pids(root) != {run['pid']}:
                raise RuntimeError('Unexpected SRCDS status, port owner or duplicate lab process')
            return
        time.sleep(.25)
    raise RuntimeError('No fresh SRCDS status in console.log')


def main():
    cli = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    cli.add_argument('action', choices=('start', 'status', 'stop', 'summary', 'trace', 'wire', 'readtrace', 'readwire'))
    cli.add_argument('--root', required=True, type=Path)
    cli.add_argument('--warm', type=int, default=3)
    cli.add_argument('--duration', type=int, default=4)
    cli.add_argument('--console', help=argparse.SUPPRESS)
    args = cli.parse_args()
    root = args.root.resolve(strict=True)
    if (args.warm < 0 or args.duration < 1 or 'steamapps' in str(root).lower()
            or (root / '.turbo-lab').read_text().strip() != 'standalone-test-server'):
        cli.error('Expected marked standalone server, nonnegative warmup and positive duration')
    for name in (EXE, STATE, 'lab.run.tmp', 'lab.control.lock', 'lab.pid', 'lab.ip', LOG,
                 'garrysmod/lua/autorun/client/t7_lab.lua', 'garrysmod/lua/autorun/server/t7_lab.lua'):
        if (root / name).resolve() != root / name:
            cli.error('Refusing redirected lab files')
    if args.console:
        run = json.loads((root / STATE).read_text())
        if args.console != run['tag'] or args.action not in ('status', 'stop', 'trace', 'wire', 'readtrace', 'readwire'):
            cli.error('Unexpected console command')
        return console(root, run, args.action)
    if args.action in ('trace','wire','readtrace','readwire'):
        cli.error('Internal lab console command')
    import msvcrt
    with (root / 'lab.control.lock').open('a+b') as lock:
        msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        if args.action == 'start':
            run = start(root, args)
        else:
            run = json.loads((root / STATE).read_text())
            if args.action == 'stop':
                stop(root, run)
            elif args.action == 'status':
                offset = (root / LOG).stat().st_size
                send(root, run, 'status')
                await_status(root, run, offset, time.monotonic() + 10)
        bound = bindings()
        sole = bound == [(run['pid'], HOST)] and server_pids(root) == {run['pid']}
        if sole:
            owner(root, run)
        print(json.dumps(dict(tag=run['tag'], pid=run['pid'], port=PORT, port_free=not bound,
                              sole_loopback_owner=sole, **snapshot(root, run))))


if __name__ == '__main__':
    try:
        main()
    except (OSError, psutil.Error, ValueError, KeyError, RuntimeError) as exc:
        raise SystemExit(str(exc) if isinstance(exc, RuntimeError) else type(exc).__name__)
