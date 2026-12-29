"""Targeted window messages for game_lab's disposable, windowed x64 child only."""
import ctypes as ct
from ctypes import wintypes as wt
import os
from pathlib import Path
import secrets
import time

import psutil


user = ct.WinDLL('user32', use_last_error=True)
enum_proc = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)


def _api(name, result, *args):
    fn = getattr(user, name)
    fn.restype, fn.argtypes = result, args
    return fn


thread_id = _api('GetWindowThreadProcessId', wt.DWORD, wt.HWND, ct.POINTER(wt.DWORD))
enum_windows = _api('EnumThreadWindows', wt.BOOL, wt.DWORD, enum_proc, wt.LPARAM)
get_class = _api('GetClassNameW', ct.c_int, wt.HWND, wt.LPWSTR, ct.c_int)
get_owner = _api('GetWindow', wt.HWND, wt.HWND, wt.UINT)
get_item = _api('GetDlgItem', wt.HWND, wt.HWND, ct.c_int)
foreground = _api('GetForegroundWindow', wt.HWND)
visible = _api('IsWindowVisible', wt.BOOL, wt.HWND)
iconic = _api('IsIconic', wt.BOOL, wt.HWND)
client_rect = _api('GetClientRect', wt.BOOL, wt.HWND, ct.POINTER(wt.RECT))
send_timeout = _api('SendMessageTimeoutW', ct.c_ssize_t, wt.HWND, wt.UINT, wt.WPARAM,
                    wt.LPARAM, wt.UINT, wt.UINT, ct.POINTER(ct.c_size_t))

WM_GETTEXT, WM_KEYDOWN, WM_KEYUP, WM_CHAR, WM_SYSCOMMAND = 13, 256, 257, 258, 274
SC_MINIMIZE, SC_RESTORE = 0xf020, 0xf120
GRAVE, F11, ENTER = (0xc0, 0x29), (0x7a, 0x57), (13, 0x1c)
CHECKS = ('minimize', 'restore', 'f11', 'f11_close', 'console_open', 'input',
          'echo', 'resolution', 'resolution_restore', 'console_close')


class Stop(Exception):
    """Only fixed diagnostic labels may be returned to game_lab."""


def wait(test, seconds):
    end = time.monotonic() + seconds
    while not test():
        if time.monotonic() >= end:
            return False
        time.sleep(.04)
    return True


def status(ok):
    return 'passed' if ok else 'failed'


def kind(hwnd):
    buf = ct.create_unicode_buffer(64)
    get_class(hwnd, buf, len(buf))
    return buf.value.casefold()


def appended(path, offset):
    try:
        with path.open('rb') as stream:
            stream.seek(offset)
            return stream.read(1 << 20).splitlines()
    except OSError:
        return []


class Lab:
    def __init__(self, root, pid, hwnd, result):
        self.root, self.pid, self.game = root.resolve(), pid, hwnd
        self.result = result
        self.console = self.edit = None
        self.marker = self.root / '.turbo-lab'
        self.exe = self.root / 'gmod_win64.exe'
        self.engine_log = self.root / 'garrysmod/console.log'
        self.turbo_log = self.root / 'bin/win64/gmod_turbo.log'
        self.check_copy()
        self.process = psutil.Process(pid)
        if self.process.ppid() != os.getpid() or Path(self.process.exe()) != self.exe:
            raise Stop('not_lab_child')
        args = self.process.cmdline()
        if not {'-windowed', '-noaddons', '-noworkshop', '-condebug'}.issubset(args):
            raise Stop('unexpected_launch')
        self.original = tuple(int(args[args.index(k)+1]) for k in ('-w', '-h'))
        self.thread = self.owner(hwnd)
        self.guard(hwnd)

    def check_copy(self):
        if ('steamapps' in str(self.root).lower() or not self.marker.is_file()
                or self.marker.resolve() != self.marker
                or self.marker.read_bytes().strip() != b'standalone-test-copy'
                or self.exe.resolve(strict=True) != self.exe):
            raise Stop('not_lab_copy')

    def owner(self, hwnd):
        pid = wt.DWORD()
        tid = thread_id(hwnd, ct.byref(pid))
        if not tid or pid.value != self.pid:
            raise Stop('wrong_owner')
        return tid

    def guard(self, hwnd, allow_hidden=False):
        self.check_copy()
        # psutil caches exe() per Process. Query a fresh instance on each send.
        if not self.process.is_running() or Path(psutil.Process(self.pid).exe()) != self.exe:
            raise Stop('wrong_process')
        if self.owner(self.game) != self.thread or kind(self.game) not in ('valve001', 'sdl_app'):
            raise Stop('wrong_game_window')
        if hwnd == self.game:
            return
        if (not self.console or self.owner(self.console) != self.thread
                or get_owner(self.console, 4) != self.game  # GW_OWNER
                or kind(self.console) != 'gmodturbo.console'
                or not hwnd or hwnd != self.edit or self.owner(hwnd) != self.thread
                or get_item(self.console, 3) != hwnd or kind(hwnd) != 'edit'
                or (not allow_hidden and not visible(hwnd))):
            raise Stop('wrong_console')

    def send(self, hwnd, msg, key, data=0):
        # The edit hides itself synchronously on the closing grave keydown.
        self.guard(hwnd, allow_hidden=msg in (WM_KEYUP, WM_GETTEXT))
        if key == F11[0] and msg == WM_KEYDOWN and foreground() != self.game:
            raise Stop('focus_lost')
        result = ct.c_size_t()
        # SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT. Never inject desktop input.
        if not send_timeout(hwnd, msg, key, data, 0x22, 750, ct.byref(result)):
            raise Stop('message_timeout')

    def key(self, hwnd, code):
        key, scan = code
        flags = (scan << 16) | 1
        self.send(hwnd, WM_KEYDOWN, key, flags)
        self.send(hwnd, WM_KEYUP, key, flags | 0xc0000000)

    def size(self):
        self.guard(self.game)
        r = wt.RECT()
        if not client_rect(self.game, ct.byref(r)):
            raise Stop('no_client_rect')
        return r.right, r.bottom

    def minimize(self):
        before = self.size()
        if iconic(self.game):
            raise Stop('already_minimized')
        try:
            self.send(self.game, WM_SYSCOMMAND, SC_MINIMIZE)
            self.result['minimize'] = status(wait(lambda: iconic(self.game), 1))
        finally:
            if iconic(self.game):
                self.send(self.game, WM_SYSCOMMAND, SC_RESTORE)
                self.result['restore'] = status(wait(
                    lambda: not iconic(self.game) and self.size() == before, 1.5))
        if iconic(self.game):
            raise Stop('still_minimized')

    def menu(self):
        # Only the opening branch calls EnginePatch_PrintLiveStatus. The
        # watcher can take four seconds to flush the DLL's buffered log.
        logs = {p: p.stat().st_size if p.is_file() else 0
                for p in (self.engine_log, self.turbo_log)}
        self.result['f11_focus'] = wait(lambda: foreground() == self.game, .4)
        if not self.result['f11_focus']:
            return

        def live_status():
            if foreground() != self.game:
                self.result['f11_focus'] = False
            return any(b'[GMod Turbo 7.0.0]' in line and b'1% Low' in line
                       for path, offset in logs.items() for line in appended(path, offset))

        self.key(self.game, F11)
        opened = wait(live_status, 4.6)
        if self.result['f11_focus']:
            self.result['f11'] = status(opened)
        if opened and foreground() == self.game:
            time.sleep(.24)  # engine debounce is 120 ms
            self.key(self.game, F11)
            time.sleep(.24)
            self.result['f11_close_focus'] = foreground() == self.game

    def find_console(self):
        self.guard(self.game)
        found = []

        @enum_proc
        def inspect(hwnd, _):
            if (kind(hwnd) == 'gmodturbo.console' and get_owner(hwnd, 4) == self.game
                    and visible(hwnd)):
                found.append(hwnd)
            return True

        enum_windows(self.thread, inspect, 0)
        if not found:
            return False
        self.console = found[0]
        self.edit = get_item(self.console, 3)
        self.guard(self.edit)
        return True

    def open_console(self):
        self.key(self.game, GRAVE)
        return wait(self.find_console, 1)

    def command(self, text):
        def content():
            buf = ct.create_unicode_buffer(128)
            self.send(self.edit, WM_GETTEXT, len(buf), ct.addressof(buf))
            return buf.value

        if content():
            raise Stop('nonempty_input')
        for ch in text:
            self.send(self.edit, WM_CHAR, ord(ch), 1)
        if content() != text:
            raise Stop('input_mismatch')
        self.key(self.edit, ENTER)
        if content():
            raise Stop('input_not_cleared')

    def video(self):
        r = self.result
        initial = self.size()
        r['client_before'] = initial
        # Never guess the restore mode from a DPI-scaled or clipped window.
        if initial != self.original or initial not in ((1920, 1080), (2560, 1440)):
            r['video_skip'] = 'unexpected_client_size'
            return
        offset = self.engine_log.stat().st_size
        try:
            self.command('mat_setvideomode 1280 720 1')
            changed = wait(lambda: self.size() == (1280, 720), 2.5)
            if changed:
                time.sleep(.25)
            r['client_changed'] = self.size()
            if not changed and any(b'unknown command' in line.lower() and b'mat_setvideomode' in line
                                   for line in appended(self.engine_log, offset)):
                r['video_skip'] = 'unknown_command'
            else:
                r['resolution'] = status(changed and r['client_changed'] == (1280, 720))
        finally:
            # Restore even when the first resize appeared late or was ignored.
            if not self.find_console() and not self.open_console():
                raise Stop('no_restore_console')
            self.command('mat_setvideomode %d %d 1' % initial)
            time.sleep(.3)
            restored = wait(lambda: self.size() == initial, 3)
            r['client_after'] = self.size()
            restored = restored and r['client_after'] == initial
            if r['resolution'] == 'passed' or not restored:
                r['resolution_restore'] = status(restored)

    def run(self):
        r = self.result
        if self.find_console():
            raise Stop('console_already_open')
        self.minimize()
        self.menu()
        opened = self.open_console()
        r['console_open'] = status(opened)
        # While the F11 menu is open it consumes the grave key before gameProc.
        if r['f11'] == 'passed' and r.get('f11_close_focus') and opened:
            r['f11_close'] = 'passed'
        if not opened:
            return
        try:
            token = 'T7_ECHO_' + secrets.token_hex(8)
            offset = self.engine_log.stat().st_size if self.engine_log.is_file() else 0
            self.command('echo ' + token)
            r['input'] = 'passed'
            r['echo'] = status(wait(lambda: any(line.strip() == token.encode()
                for line in appended(self.engine_log, offset)), 2))
            if r['echo'] == 'passed':
                self.video()
        finally:
            if self.find_console():
                self.key(self.edit, GRAVE)
                r['console_close'] = status(wait(lambda: not visible(self.console), .8))


def exercise(root: Path, pid: int, hwnd: int) -> dict:
    """Run after first_render on a worker in the process which launched the game."""
    result = dict.fromkeys(CHECKS, 'unverified')
    start = time.monotonic()
    try:
        Lab(root, pid, hwnd, result).run()
    except Stop as exc:
        result['reason'] = str(exc)
        if str(exc) in ('input_mismatch', 'input_not_cleared') and result['input'] != 'passed':
            result['input'] = 'failed'
    except (OSError, psutil.Error, IndexError, ValueError) as exc:
        result['reason'] = type(exc).__name__
    result['seconds'] = round(time.monotonic() - start, 3)
    return result
