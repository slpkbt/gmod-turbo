"""Estimate wall time by nearest known subsystem in BootProfiler stacks."""
import csv
import sys
from collections import Counter
from pathlib import Path

GROUPS = {
    'VGUI/GDI': {'vgui2', 'vguimatsurface', 'gdi32full'},
    'Filesystem': {'filesystem_stdio'},
    'DXVK/materials': {'d3d9_dxvk', 'shaderapidx9', 'materialsystem', 'stdshader_dx9'},
    'Steam': {'steamclient64', 'steam_api64', 'tier0_s64'},
    'CEF': {'libcef', 'chromium'},
    'Client': {'client'},
}


def group(stack):
    for frame in stack.lower().split():
        mod = frame.split('+')[0].removesuffix('.dll')
        for name, modules in GROUPS.items():
            if mod in modules:
                return name
    return 'Other'


def report(path):
    with path.open(encoding='utf8', errors='replace') as f:
        fields = dict(x.split('=', 1) for x in f.readline().split()[1:])
        start, end = float(fields['gameui_ms']), float(fields['menu_ms'])
        samples = [(float(r['time_ms']), r['stack']) for r in csv.DictReader(f, delimiter='\t')]
    if not 0 <= start < end or not any(start <= t < end for t, _ in samples):
        raise ValueError('Incomplete GameUI to Menu Lua capture')
    totals = Counter()
    for i, (t, stack) in enumerate(samples):
        if not start <= t < end:
            continue
        # Do not assign long sampler stalls to a single stack.
        following = samples[i+1][0] if i+1 < len(samples) else end
        totals[group(stack)] += min(following-t, end-t, 15)
    totals['Unsampled'] = end-start-sum(totals.values())
    print(path.name, round(end-start, 2), 'ms', {k: round(v, 1) for k,v in totals.most_common()})


if __name__ == '__main__':
    for filename in sys.argv[1:]:
        try:
            report(Path(filename))
        except (ValueError, KeyError, OSError) as exc:
            sys.exit(str(exc))
