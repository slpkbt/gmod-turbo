"""Read-only sampling of GMod thread CPU, total GPU use and Turbo's existing reports."""
import argparse
import collections
import json
import pathlib
import subprocess
import time
import psutil

def snapshot(proc):
    return {t.id: t.system_time + t.user_time for t in proc.threads()}

def counters(proc):
    # Restricted clients may expose scheduling counters only through WMI.
    cmd = (f"Get-CimInstance Win32_PerfRawData_PerfProc_Thread -Filter 'IDProcess={proc.pid}' "
           "| Select-Object IDThread,PercentProcessorTime | ConvertTo-Json -Compress -AsArray")
    data = subprocess.check_output(["pwsh", "-NoProfile", "-Command", cmd], text=True)
    return {r['IDThread']:r['PercentProcessorTime']/1e7 for r in json.loads(data)}

def gpu_counters(proc):
    cmd = ("Get-CimInstance Win32_PerfRawData_GPUPerformanceCounters_GPUEngine "
           f"-Filter \"Name LIKE 'pid_{proc.pid}_%'\" "
           "| Select-Object Name,RunningTime,Timestamp_Sys100NS | ConvertTo-Json -Compress -AsArray")
    try:
        data = subprocess.check_output(["pwsh", "-NoProfile", "-Command", cmd], text=True)
        return {r['Name']:(r['RunningTime'],r['Timestamp_Sys100NS']) for r in json.loads(data)
                if r['Name'].endswith('_3D')}
    except (OSError, ValueError, subprocess.SubprocessError):
        return {}

def capture(proc, seconds):
    log = pathlib.Path(proc.exe()).parent / 'bin/win64/gmod_turbo.log'
    totals = collections.Counter()
    gpu_start = gpu_counters(proc)
    start = time.monotonic()
    prev = snapshot(proc)
    fallback = not prev
    if fallback:
        prev = counters(proc)
        start = time.monotonic()
    samples = []
    with log.open('rb') as f:
        f.seek(0, 2)
        for i in range(seconds):
            time.sleep(max(0, start + i + 1 - time.monotonic()))
            if not fallback or i == seconds - 1:
                cur = counters(proc) if fallback else snapshot(proc)
                totals.update({k: v - prev.get(k, v) for k, v in cur.items()})
                prev = cur
            try:
                gpu = subprocess.check_output(['nvidia-smi','--query-gpu=utilization.gpu,power.draw',
                                               '--format=csv,noheader,nounits'], timeout=2, text=True)
                samples.append([float(x) for x in gpu.splitlines()[0].split(',')])
            except (OSError, subprocess.SubprocessError, ValueError, IndexError):
                pass
        elapsed = time.monotonic() - start
        reports = [line[:280] for line in f.read().decode(errors='replace').splitlines()
                   if 'STATS |' in line or 'FRAME |' in line]
    gpu_end = gpu_counters(proc)
    gpu_pct = {key:round(100*(busy-gpu_start[key][0])/(stamp-gpu_start[key][1]),2)
               for key,(busy,stamp) in gpu_end.items()
               if key in gpu_start and stamp > gpu_start[key][1]}
    if not totals:
        raise RuntimeError("Thread timings unavailable")
    return dict(pid=proc.pid, seconds=round(elapsed,2), thread_cpu_pct_one_core={
        k:round(v*100/elapsed,2) for k,v in totals.most_common(12)},
        game_gpu_3d_pct=gpu_pct, system_gpu_pct_watts=samples, reports=reports)

if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('pid', type=int)
    parser.add_argument('--seconds',type=int,default=32)
    args = parser.parse_args()
    proc = psutil.Process(args.pid)
    if proc.name().lower() != 'gmod_win64.exe' or not 1 <= args.seconds <= 600:
        parser.error('Expected a running gmod_win64.exe and 1..600 seconds')
    print(json.dumps(capture(proc,args.seconds)))
