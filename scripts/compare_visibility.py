"""Read eight complete visibility benchmark windows from a local Turbo log."""
import argparse
from pathlib import Path
import re
from statistics import mean

def windows(lines):
    pending = None
    result = []
    for line in lines:
        if "FRAME |" in line:
            fields = dict(re.findall(r"(\w+)=(-?[\d.]+)",line))
            pending = fields if fields.get('ab') in ('0','1') else None
        if pending and 'STATS |' in line:
            match = re.search(r'FPS: ([\d.]+) \(1% Low: ([\d.]+).*Draws/f: (\d+)', line)
            if match:
                fps,low,draws = map(float,match.groups())
                result.append((int(pending['ab']), fps,low, draws,float(pending['p99']),
                               1000*(float(pending['project'])+float(pending['raster'])),
                               int(pending['parallel']),int(pending['bands'])))
            pending = None
    return result

if __name__ == '__main__':
    cli = argparse.ArgumentParser()
    cli.add_argument('log',type=Path)
    rows=windows(cli.parse_args().log.read_text(errors='replace').splitlines())[-8:]
    print('mode fps low1 draws p99_ms visibility_us parallel_frames band_frames')
    for row in rows:
        print(*row)
    if [row[0] for row in rows] != [0,1,1,0,1,0,0,1]:
        cli.error('Incomplete experiment or interrupted sequence')
    if max(r[3] for r in rows) > min(r[3] for r in rows)*1.05 or min(r[3] for r in rows)<10:
        cli.error('Draw workload changed or scene inactive. Do not infer FPS gain.')
    if any(r[5]<1 for r in rows) or not any(r[6] or r[7] for r in rows):
        cli.error('Cached camera or inactive parallel path. Do not infer FPS gain.')
    for mode in [0,1]:
        print('Window means',mode,*(round(mean(col),3) for col in
              list(zip(*(r for r in rows if r[0]==mode)))[1:]))
