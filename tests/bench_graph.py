"""Render the 1080p results from compare_scenes.py as a standalone README SVG."""
import argparse
import csv
import math
from pathlib import Path

SCENES = {"empty": "Empty", "props": "Props", "physics": "Physics",
          "npc": "NPCs", "lua": "Lua", "darkrp": "DarkRP"}
METRICS = {"avg": "Average FPS", "low1": "1% low FPS"}
# src/ui_theme.h
BG, RAIL, LINE, TEXT, MUTED = "#10141D", "#141A25", "#2B3647", "#F0F5FC", "#AABBD1"
VERSIONS = {"stock": ("Vanilla", MUTED), "v630": ("6.3.0", "#6FD8FF"),
            "v700": ("7.0.0 Quality", "#6CE4BD")}


def interval(row, prefix):
    lo, mid, hi = (float(row[f"{prefix}_{key}"]) for key in ("min", "median", "max"))
    if not (0 <= lo <= mid <= hi and math.isfinite(hi)):
        raise ValueError(f"invalid {prefix} range")
    return lo, mid, hi


def read_results(path, *, historical_rc=False):
    data = {}
    rounds = None
    counts = {}
    with path.open(encoding="utf-8-sig", newline="") as stream:
        rows = csv.DictReader(stream)
        for row in rows:
            scene, metric = row["scene"], row["metric"]
            if scene not in SCENES or metric not in METRICS or row["phase"] != "first":
                continue
            base = row["base"]
            context = f"{scene}/{metric}/{base} at line {rows.line_num}"
            if base not in ("stock", "v630") or row["unit"] != "FPS":
                raise ValueError(f"{context}: unexpected comparison")
            n = int(row["rounds"])
            if (n <= 0 or n != int(row["valid"]) or counts.setdefault(scene, n) != n
                    or (not historical_rc and rounds not in (None, n))):
                raise ValueError(f"{context}: incomplete or unequal round counts")
            rounds = n
            series = data.setdefault((scene, metric), {})
            if base in series:
                raise ValueError(f"{context}: duplicate comparison")
            series[base] = interval(row, "reference")
            candidate = interval(row, "v700")
            if series.setdefault("v700", candidate) != candidate:
                raise ValueError(f"{context}: inconsistent 7.0.0 results")

    # A partial series may contain fewer scenes, but never incomplete comparisons.
    scenes = [s for s in SCENES if any((s, m) in data for m in METRICS)]
    if not scenes:
        raise ValueError("no 1080p scenes found")
    for scene in scenes:
        for metric in METRICS:
            if data.get((scene, metric), {}).keys() != VERSIONS.keys():
                raise ValueError(f"{scene}/{metric}: missing comparison")
    return data, scenes, counts if historical_rc else rounds


def axis(peak):
    """Choose a zero-based scale with a handful of evenly spaced ticks."""
    unit = 10 ** math.floor(math.log10(max(peak, 1) / 4))
    step = next(k * unit for k in (1, 2, 2.5, 5, 10) if 5 * k * unit >= peak)
    return step, max(1, math.ceil(peak / step))


def render(data, scenes, rounds):
    width, top, band = 1100, 190, 116
    height = top + band * len(scenes) + 16
    historical = isinstance(rounds, dict)
    versions = VERSIONS.copy()
    if historical:
        versions["v700"] = ("7.0 RC Quality", VERSIONS["v700"][1])
        sample = "Archived results · N = runs per version"
    else:
        sample = f"N = {rounds} {'run' if rounds == 1 else 'runs'} per version per scene"
    svg = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
        f'viewBox="0 0 {width} {height}" role="img" aria-labelledby="title desc">',
        f'<title id="title">GMod Turbo at 1920 × 1080 · {sample}</title>',
        '<desc id="desc">Average FPS and 1% low FPS. Each scene shows Vanilla, 6.3.0 and '
        f'{versions["v700"][0]} from top to bottom. Dots show medians and whiskers show the full range.</desc>',
        '<style>text{font-family:"Segoe UI",Arial,sans-serif;font-variant-numeric:tabular-nums}</style>',
        f'<rect width="{width}" height="{height}" fill="{BG}"/>',
    ]

    def label(x, y, text, size=19, color=TEXT, weight=400, anchor="start"):
        svg.append(f'<text x="{x:g}" y="{y}" font-size="{size}" font-weight="{weight}" '
                   f'text-anchor="{anchor}" fill="{color}">{text}</text>')

    def whisker(x1, x2, y, color):
        svg.append(f'<path d="M{x1:.2f} {y}H{x2:.2f} M{x1:.2f} {y-8}v16 M{x2:.2f} {y-8}v16" '
                   f'stroke="{color}" stroke-width="2.5"/>')

    def dot(x, y, color):
        svg.append(f'<circle cx="{x:.2f}" cy="{y}" r="6" fill="{color}" stroke="{BG}" stroke-width="2"/>')

    label(32, 48, "GMod Turbo", 32, weight=700)
    label(257, 47, "1920 × 1080", 24, MUTED)
    label(1068, 45, sample, 20, MUTED, anchor="end")
    for x, (name, color) in zip((32, 182, 314), versions.values()):
        svg.append(f'<rect x="{x}" y="77" width="16" height="16" rx="3" fill="{color}"/>')
        label(x + 26, 92, name, 20, color, 600)
    dot(787, 85, TEXT)
    label(805, 92, "Median")
    whisker(909, 947, 85, TEXT)
    label(961, 92, "Min–max")
    svg.append(f'<path d="M32 114H1068" stroke="{LINE}" stroke-width="2"/>')

    for i, scene in enumerate(scenes):
        y = top + i * band
        if i % 2 == 0:
            svg.append(f'<rect x="16" y="{y}" width="1068" height="{band}" rx="8" fill="{RAIL}"/>')
        label(32, y + (52 if historical else 66), SCENES[scene], 23, weight=600)
        if historical:
            label(32, y + 79, f"N = {rounds[scene]}", 18, MUTED)

    for x, (metric, name) in zip((162, 638), METRICS.items()):
        plot = 340
        right = x + 414
        peak = max(hi for s in scenes for _, _, hi in data[s, metric].values())
        step, count = axis(peak)
        scale = plot / (step * count)
        label(x, 149, name, 24, weight=700)
        for tick in range(count + 1):
            pos = x + plot * tick / count
            label(pos, 180, f"{tick * step:g}", 17, MUTED, anchor="middle")
            svg.append(f'<path d="M{pos:.2f} {top}V{height-16}" stroke="{LINE}" '
                       f'stroke-width="{2 if tick == 0 else 1}"/>')
        for i, scene in enumerate(scenes):
            for j, (key, (version, color)) in enumerate(versions.items()):
                lo, mid, hi = data[scene, metric][key]
                y = top + i * band + 27 + j * 31
                svg.append(f'<g><title>{SCENES[scene]} · {name} · {version} · '
                           f'{mid:.1f} ({lo:.1f}–{hi:.1f})</title>')
                whisker(x + lo * scale, x + hi * scale, y, color)
                dot(x + mid * scale, y, color)
                label(right, y + 7, f"{mid:.1f}", 21, color, 600, "end")
                svg.append('</g>')
    return "\n".join(svg + ["</svg>", ""])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scenes", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--historical-rc", action="store_true",
                        help="Label 7.0 RC Quality and display separate sample sizes per scene")
    args = parser.parse_args()
    try:
        result = render(*read_results(args.scenes, historical_rc=args.historical_rc))
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(result, encoding="utf-8")
    except (KeyError, TypeError, ValueError, OSError, csv.Error) as error:
        parser.error(str(error))
