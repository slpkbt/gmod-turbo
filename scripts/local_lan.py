"""Run next to local SRCDS on Windows when the game's UDP route is isolated."""
import argparse
import ctypes
import mmap
from pathlib import Path
import select
import socket
import struct
import subprocess
import time


QUERY = b"\xff" * 4 + b"TSource Engine Query\0"
K = ctypes.WinDLL("kernel32", use_last_error=True)
K.GetTickCount64.restype = ctypes.c_uint64
K.OpenProcess.restype = ctypes.c_void_p
K.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
K.CloseHandle.argtypes = [ctypes.c_void_p]


def discover(port):
    # Only query addresses assigned to this machine, never remote hosts.
    ips = set(socket.gethostbyname_ex(socket.gethostname())[2]) | {"127.0.0.1"}
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.setblocking(False)
        for ip in ips:
            try:
                sock.sendto(QUERY, (ip, port))
            except OSError:
                continue
        challenged = set()
        end = time.monotonic() + 0.45
        while time.monotonic() < end:
            if not select.select([sock], [], [], 0.05)[0]:
                continue
            try:
                data, addr = sock.recvfrom(4096)
                if addr[0] not in ips or addr[1] != port:
                    continue
                if data.startswith(b"\xff" * 4 + b"A") and len(data) >= 9 and addr not in challenged:
                    challenged.add(addr)
                    sock.sendto(QUERY + data[5:9], addr)
                elif data.startswith(b"\xff" * 4 + b"I") and len(data) <= 4080:
                    return struct.pack("<Q4sHH", K.GetTickCount64(), socket.inet_aton(addr[0]), port, len(data)) + data
            except OSError:
                continue
    return b""


def launch(root, port, dry_run):
    original = root / "gmod_win64.exe"
    local = root / "gmod_local_win64.exe"
    if not original.is_file() or not local.is_file() or original.read_bytes() != local.read_bytes():
        raise RuntimeError("Проверьте версии gmod_win64.exe и gmod_local_win64.exe после обновления Steam.")
    args = [str(local), "-steam", "-game", "garrysmod"]
    packet = discover(port)
    if packet:
        fields = packet[22:].split(b"\0", 4)
        if len(fields) == 5 and fields[2] == b"garrysmod":
            address = socket.inet_ntoa(packet[8:12])
            args += ["+connect", f"{address}:{port}"]
    if dry_run:
        print(args)
        return
    processes = subprocess.check_output(["tasklist.exe", "/FO", "CSV", "/NH"], creationflags=subprocess.CREATE_NO_WINDOW)
    if any(line.split(b",", 1)[0].lower() in (b'"gmod.exe"', b'"gmod_win64.exe"', b'"gmod_local_win64.exe"')
           for line in processes.splitlines()):
        raise RuntimeError("Garry’s Mod уже запущен. Закройте игру перед локальным запуском.")
    subprocess.Popen(args, cwd=root)


def main():
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--pid", type=int, help="Local SRCDS process ID")
    mode.add_argument("--launch", type=Path, help="Start a separate local GMod client")
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--port", type=int, default=27016, choices=range(27015, 27026))
    args = parser.parse_args()
    if args.launch:
        try:
            launch(args.launch, args.port, args.dry_run)
        except Exception as exc:
            if args.dry_run:
                raise
            ctypes.windll.user32.MessageBoxW(None, str(exc), "GMod Turbo LAN", 0x30)
        return
    server = K.OpenProcess(0x100000, False, args.pid)
    if not server:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        with mmap.mmap(-1, 4096, tagname=r"Local\GModTurbo_LocalA2S_v1") as view:
            while K.WaitForSingleObject(server, 0) == 258:
                packet = discover(args.port)
                view[:8] = bytes(8)
                if packet:
                    view[8:len(packet)] = packet[8:]
                    view[:8] = packet[:8]
                if K.WaitForSingleObject(server, 1500) != 258:
                    break
    finally:
        K.CloseHandle(server)


if __name__ == "__main__":
    main()
