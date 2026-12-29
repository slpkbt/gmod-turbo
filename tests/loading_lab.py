"""Offline loading regression tests. Run from the repository root with Python 3 and Zig."""
import argparse
import csv
import io
import lzma
import statistics
import struct
import subprocess as sp
from pathlib import Path

out = Path("dist/loading")
raw = Path("release7/raw/loading")
root = out / "game"
base = "70c21a32dd7ca7ab706c27cef5d8ed54b5402b01"
flags = ["-target", "x86_64-windows-gnu", "-O3"]


def run(*cmd):
    return sp.run(cmd, check=True, stdout=sp.PIPE, text=True).stdout


def compile_test(test, label="", src=Path("src"), bench=False):
    target = out / f"{label}{test}.exe"
    assert_flags = "-DNDEBUG" if bench else "-UNDEBUG"
    run("zig", "c++", *flags, "-std=c++20", assert_flags, "-I", src, f"tests/{test}.cpp",
        out / "LzmaDec.o", "-o", target)
    return target


def fixtures():
    game = root / "garrysmod"
    script_dir = game / "cache/lua"
    script_dir.mkdir(parents=True, exist_ok=True)
    scripts = []
    for i in range(256):
        header = i.to_bytes(32, "little")
        path = script_dir / (header[:20].hex() + ".lua")
        text = (f"fixture {i} ".encode()) * (20 + i)
        compressed = lzma.compress(text, format=lzma.FORMAT_ALONE, preset=0)
        path.write_bytes(header + compressed[:5] + struct.pack("<Q", len(text)) + compressed[13:])
        scripts.append(path)
    for stem in ["menusystem", "lua_shared", "resources", "client", "server"]:
        binary = game / "bin/win64" / (stem + ".dll")
        binary.parent.mkdir(parents=True, exist_ok=True)
        binary.write_bytes(b"read-ahead fixture")
    cef = root / "bin/win64/libcef.dll"
    cef.parent.mkdir(parents=True, exist_ok=True)
    cef.write_bytes(b"X" * 2**20)
    for item in ["data/shkola/wardrobe/123456.dat", "download/materials/sample.vtf"]:
        path = game / item
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"X" * 4096)
    archive = out / "fixture.gma"
    payload = b"VBSP" + b"\0" * 65536
    archive.write_bytes(b"GMAD\x03" + b"\0" * 24 + struct.pack("<I", 1) +
                        b"maps/fixture.bsp\0" + struct.pack("<QII", len(payload), 0, 0) + payload)
    return scripts, archive


def smoke():
    scripts, archive = fixtures()
    tests = {"loading_cache": [], "fastboot_v4": [], "material_files": [], "prewarm_plan": [],
             "read_ahead": [root], "lua_ahead": scripts[:8], "repeat_join": [root, archive],
             "join_extract": [root], "loading_workshop": [scripts[0]], "loading_plan": []}
    with (raw / "smoke.txt").open("w", encoding="utf8") as log:
        for name, args in tests.items():
            result = run(compile_test(name), *args)
            print(name, "passed", flush=True)
            print((name + " passed " + result).strip(), file=log, flush=True)


def compare(pairs):
    if pairs < 5:
        raise ValueError("Use at least five pairs")
    ref = out / "baseline"
    ref.mkdir(exist_ok=True)
    run("git", "archive", "--format=tar", "-o", out / "src.tar", base, "src", "third_party/lzma")
    run("tar", "-xf", out / "src.tar", "-C", ref)
    targets = {k: [compile_test(t, k, s, True) for t in ["loading_bench", "loading_workshop_bench"]]
               for k, s in [("base", ref/"src"), ("candidate", Path("src"))]}
    samples = {}
    with (raw / "pairs.csv").open("w", newline="", encoding="utf8") as f:
        writer = csv.writer(f)
        writer.writerow(("pair", "version", "case", "rounds", "us", "signature"))
        for pair in range(pairs):
            for label in list(targets)[::1 if pair % 2 == 0 else -1]:
                for target in targets[label]:
                    rows = list(csv.reader(io.StringIO(run(target))))
                    if not rows:
                        raise ValueError("No benchmark output")
                    for name, rounds, us, sig in rows:
                        writer.writerow((pair + 1, label, name, rounds, us, sig))
                        if name.startswith("spec_key"):
                            name = "spec_key_16MiB"
                        samples.setdefault((name, label, pair), []).append(float(us))
                f.flush()
            print("pair", pair+1, flush=True)
    for name in dict.fromkeys(k[0] for k in samples):
        medians = [[statistics.median(samples[name, label, i]) for i in range(pairs)]
                   for label in targets]
        a, b = map(statistics.median, medians)
        print(f"{name} {a:.2f} -> {b:.2f} us ({100*(b/a-1):+.1f}%)",
              "wins", sum(x>y for x, y in zip(*medians)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--pairs", type=int, default=9)
    parser.add_argument("--bench-only", action="store_true")
    parser.add_argument("--tests-only", action="store_true")
    args = parser.parse_args()
    out.mkdir(exist_ok=True, parents=True)
    if args.tests_only: raw = out
    raw.mkdir(exist_ok=True, parents=True)
    run("zig", "cc", *flags, "-DNDEBUG", "-c", "third_party/lzma/LzmaDec.c", "-o", out / "LzmaDec.o")
    if not args.tests_only:
        compare(args.pairs)
    if not args.bench_only:
        smoke()
