"""Standalone, read-only BSP comparisons against the original experimental 70c21a3 checkout.

python tests/render_compare.py path/to/gm_construct.bsp --pairs 8
Only source files, generated binaries and synthetic timing data are used.
"""
import argparse
import csv
import gzip
import hashlib
import io
from pathlib import Path
import re
import statistics
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parents[1]
LAB = ROOT / "dist/render/pairs"
BASE = "70c21a32dd7ca7ab706c27cef5d8ed54b5402b01"
FLAGS = ["zig", "c++", "-target", "x86_64-windows-gnu", "-O3", "-UNDEBUG", "-std=c++20"]
# Instrument copies, never production files. Dump after the timed region.
DEPTH = r"""
        if (argc>3 && !strncmp(argv[3],"dump",4)) {
            FILE* output=std::fopen("depth.bin",i==0?"wb":"ab");
            assert(output);
            assert(std::fwrite(g_hiz.invW,sizeof(g_hiz.invW),1,output)==1);
            assert(std::fwrite(g_hiz.mipMin,sizeof(g_hiz.mipMin),1,output)==1);
            assert(!std::fclose(output));
        }
"""
RELOAD = r"""
    if (argc>3 && !strcmp(argv[3],"reload")) {
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        g_jobPool.Start(4,0);
        std::vector<uint64_t> ticks;
        for (int i=-4; i<50; ++i) {
            const auto t=frame::now();
            assert(LoadBspOccluders(argv[1]));
            const auto duration=frame::now()-t;
            if (i>=0) ticks.push_back(duration);
        }
        g_jobPool.Shutdown();
        printf("geometry=%zu capacity=%zu\n",g_hiz.tris.size(),g_hiz.tris.capacity());
        for (auto dt:ticks) printf("sample reload %.1f\n",dt*1e9/freq.QuadPart);
        return 0;
    }
"""
TIMES = r"""
        for (double ms:d.ms) printf("sample %d %.1f\n",mode,ms*1e6);
"""
SURFACE = r"""
    for (double t:ns) printf("sample %s_%u %.3f\n",kind,length,t);
"""


def execute(*args, cwd=ROOT):
    proc = subprocess.run(args, cwd=cwd, check=True, stdout=subprocess.PIPE)
    return proc.stdout


def inject(src, anchor, extra):
    if src.count(anchor)!=1:
        raise ValueError(f"Test changed, expected one {anchor!r}")
    return src.replace(anchor,extra+anchor)


def build(label, original):
    out = LAB/label
    (out/"src").mkdir(exist_ok=True,parents=True)
    (out/"tests").mkdir(exist_ok=True)
    names = ["src/render_turbo.cpp", "src/surface_turbo.cpp", "tests/prop_commands.h",
             "tests/render_bench.cpp","src/*.h"]
    if original:
        archive = execute("git","archive","--format=tar",BASE,"--",*names)
        with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
            files = {x.name:tar.extractfile(x).read() for x in tar if x.isfile()}
    else:
        files = {p.relative_to(ROOT).as_posix():p.read_bytes() for name in names for p in ROOT.glob(name)}
    files["tests/surface_bench.cpp"]=(ROOT/"tests/surface_bench.cpp").read_bytes()
    for path,data in files.items():
        if path.endswith("_bench.cpp"):
            src=data.decode("utf-8").replace("\r\n","\n")
            if path.endswith("surface_bench.cpp"):
                src=inject(src,"    std::sort(ns.begin(), ns.end());",SURFACE)
            else:
                src=inject(src,"    assert(!LoadBspOccluders(nullptr));",RELOAD)
                src=inject(src,"        auto depth=std::vector<float>",DEPTH)
                src=inject(src,"        d.summarize(0);",TIMES)
            data=src.encode()
        (out/path).write_bytes(data)
    for kind in ["render","surface"]:
        execute(*FLAGS,f"tests/{kind}_bench.cpp","-o",kind+".exe",cwd=out)


def run(label, kind, *args):
    out=LAB/label
    return execute(out/(kind+".exe"),*args,cwd=out).decode().splitlines()


def check(path, destination):
    report=[]
    for label in ["baseline","candidate"]:
        lines=run(label,"render",path,"4","reload")
        report += [label+" "+x for x in lines if x.startswith("geometry=")]
    for workers in [0,1,2,3,4]:
        report += run("candidate","render",path,str(workers),"check")
    report += run("candidate","render",path,"4","check-sse")
    for isa in ["dump","dump-sse"]:
        for label in ["baseline","candidate"]:
            run(label,"render",path,"4",isa)
        a=(LAB/"baseline/depth.bin").read_bytes()
        b=(LAB/"candidate/depth.bin").read_bytes()
        if len(a)!=180*4*(256*144+64*36) or a!=b:
            raise ValueError(f"{isa} 180 depth + mip arrays differ from reference")
        report.append(f"{isa} bytes={len(a)} byte-for-byte matched sha256={hashlib.sha256(a).hexdigest()}")
    (destination/"checks.txt").write_text("\n".join(report)+"\n",encoding="utf-8")
    print("\n".join(report),flush=True)


def percentile(sorted_values,n):
    return sorted_values[(len(sorted_values)*n+999)//1000-1]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("map",type=Path)
    parser.add_argument("--pairs",type=int,default=8)
    parser.add_argument("--out",type=Path,default=LAB/"results")
    parser.add_argument("--skip-build",action="store_true")
    parser.add_argument("--check-only",action="store_true")
    parser.add_argument("--caller-mask",default="0")
    args=parser.parse_args()
    path=args.map.resolve(strict=True)
    if args.pairs<1 or not re.fullmatch("[0-9a-fA-F]+",args.caller_mask):
        parser.error("Need a positive pair count and a hexadecimal caller mask")
    out=args.out.resolve()
    out.mkdir(parents=True,exist_ok=True)
    labels=["baseline","candidate"]
    if not args.skip_build:
        for label in labels:
            build(label,label=="baseline")
    check(path,out)
    if args.check_only:
        return
    metadata=["zig="+execute("zig","version").decode().strip(),f"baseline={BASE}",
              f"map={path.name} sha256={hashlib.sha256(path.read_bytes()).hexdigest()}",
              f"pairs={args.pairs} caller mask={args.caller_mask}"]
    (out/"run.txt").write_text("\n".join(metadata)+"\n",encoding="utf-8")
    measures={}
    with (out/"pairs.csv").open("w",newline="",encoding="utf-8") as sums, \
         gzip.open(out/"samples.csv.gz","wt",newline="",encoding="utf-8") as raw:
        stats=csv.writer(sums)
        samples=csv.writer(raw)
        stats.writerow(["pair","order","variant","test","mode","count","p50_ns","p95_ns",
                        "p99_ns","p999_ns","max_ns","misses"])
        samples.writerow(["pair","variant","test","mode","samples_ns_in_time_order"])
        for pair in range(1,args.pairs+1):
            for test,workers,isa,delay in [("warm",4,"auto",0),("cold_pool",4,"auto",2300),
                                           ("serial_sse",0,"sse",0),("reload",4,"reload",0),("surface",0,"",0)]:
                for order,label in enumerate(labels if pair%2 else labels[::-1],1):
                    stream=run(label,"surface") if test=="surface" else run(
                        label,"render",path,str(workers),isa,str(delay),"0",args.caller_mask)
                    series={}
                    misses={}
                    for line in stream:
                        if line.startswith("sample "):
                            _,mode,s=line.split()
                            series.setdefault(mode,[]).append(float(s))
                        elif match:=re.search(r"^(\w+) size=(\d+) .*misses=(\d+)",line):
                            misses[f"{match[1]}_{match[2]}"]=int(match[3])
                    if len(series)!=(16 if test=="surface" else 1 if test=="reload" else 3):
                        raise ValueError("Incomplete series")
                    for mode,ns in series.items():
                        if len(ns)!=(101 if test=="surface" else 50 if test=="reload" else 360 if delay else 1800):
                            raise ValueError("Incomplete sample")
                        samples.writerow([pair,label,test,mode," ".join(map(str,ns))])
                        ns.sort()
                        row=[percentile(ns,p) for p in [500,950,990,999,1000]]
                        stats.writerow([pair,order,label,test,mode,len(ns),*row,misses.get(mode,"")])
                        measures.setdefault((test,mode,label),[]).append(row)
                    sums.flush()
            print(f"Pair {pair}/{args.pairs} complete",flush=True)
    with (out/"medians.csv").open("w",newline="",encoding="utf-8") as f:
        table=csv.writer(f)
        table.writerow(["test","mode","percentile","baseline_ns","candidate_ns","delta_pct","faster_pairs"])
        for test,mode,label in measures:
            if label!="baseline": continue
            for index,metric in enumerate(["p50","p95","p99","p99.9","max"]):
                before,after=([r[index] for r in measures[test,mode,key]] for key in labels)
                a,b=statistics.median(before),statistics.median(after)
                table.writerow([test,mode,metric,a,b,round(100*(b/a-1),2),
                                sum(y<x for x,y in zip(before,after))])


if __name__=="__main__":
    main()

