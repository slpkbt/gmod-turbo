"""Read complete, matched final runs only. See release7/METHOD.md."""
import argparse
import csv
import json
import math
import re
from pathlib import Path
from statistics import median

from summarize_lab import metrics

ROOT = Path(__file__).resolve().parents[1] / "release7"
VARIANTS = ("stock", "v630", "v700")
NAME = re.compile(r"final-([\w.-]+)-([1-9]\d*)-(stock|v630|v700)")
SCHEDULING = ("mat_queue_mode", "gmod_mcore_test")
CONTROLS = ("scene", "source", "gamemode", "cache", "duration", "warm", "command",
            "fixtures", "capture", "changelevel", "reconnect")
VIEWS = ("mode", "map", "w", "h", "pos", "angles", "entities")
LIMITS = ("over16.67", "over33.33", "over50", "over100", "over250")
# Neutral measurements describe work or resource use, not a performance target.
UNITS = {
    **dict.fromkeys(("n", "warm_n", "threads", *LIMITS, *("warm_" + k for k in LIMITS)), "шт."),
    **dict.fromkeys(("seconds", "warm_seconds", "window", "menu_lua", "menu_dom", "wall",
                     "cpu", "map_to_lua", "lua_to_entities", "to_world", "process_to_world",
                     "entities_to_render", "input_command"), "с"),
    **dict.fromkeys(("avg", "low1", "low01"), "FPS"),
    **dict.fromkeys(("p50", "p95", "p99", "p999", "peak", "stdev", "warm_p99", "warm_peak"), "мс"),
    **dict.fromkeys(("peak_wset", "peak_private", "read", "write"), "МиБ"),
    "lua_heap": "КиБ", "primary_load": "%", "cpu_load": "%",
}
NEUTRAL = {"seconds", "n", "warm_n", "warm_seconds", "threads", "primary_load", "cpu_load", "lua_heap"}


def load(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def check(condition, message):
    if not condition:
        raise ValueError(message)


def stamps(events):
    """Read one visit at a time so a missing second event cannot inherit the first."""
    times = {}
    for key, observed, stamp in events:
        check(key not in times, f"duplicate event {key}")
        times[key] = (float(observed), float(stamp))
    return times


def phase_stats(meta, result, events):
    times = stamps(events)
    request = float(events[0][2])
    start = times["client_lua"][1]
    entities = times["entities"][1]
    world = times["first_render"][1]
    check(request <= start <= entities <= world <= times["complete"][1], "invalid visit timeline")
    check(result["mode"] == meta["gamemode"], "unexpected gamemode")
    if "video" in meta:
        check(meta["video"] == f"{result['w']}x{result['h']}", "unexpected resolution")
    cv = result["cv"]
    check({"fps_max", "mat_vsync", "mat_picmip", "r_lod"} <= set(cv), "missing graphics controls")
    view = {k: result[k] for k in VIEWS}
    view["cv"] = {k: v for k, v in cv.items() if k not in SCHEDULING}
    scheduler = tuple(cv.get(k) for k in SCHEDULING)
    values = metrics(result["ms"])
    warm = result.get("warm_ms")
    if warm:
        early = metrics(warm)
        # The crossing interval belongs to warmup. Allow a real stutter to cross
        # either boundary, but reject lost/duplicated time in the two arrays.
        check(-.001 <= early["seconds"] - meta["warm"] <= warm[-1] / 1000 + .001,
              "invalid warmup duration")
        total = early["seconds"] + values["seconds"]
        check(-.001 <= total - meta["warm"] - meta["duration"] <= result["ms"][-1] / 1000 + .001,
              "invalid combined duration")
        if meta["warm"]:
            for key in ("n", "seconds", "p99", "peak", *LIMITS):
                values["warm_" + key] = early[key]
    else:
        check("warm_ms" not in result or meta["warm"] == 0, "empty warmup")
        check(abs(values["seconds"] - meta["duration"]) <= .3, "invalid sample duration")
    view["warm_sampled"] = bool(warm)

    values.update(map_to_lua=start - request, lua_to_entities=entities - start,
                  entities_to_render=world - entities, to_world=world - request, process_to_world=times["first_render"][0],
                  lua_heap=result["lua_kib"])
    if "input_command" in times:
        values["input_command"] = times["input_command"][1] - request

    # Use interior samples only, with a margin for the mark file polling cadence.
    lo = times["first_render"][0] + (early["seconds"] if warm else meta["warm"])
    hi = lo + values["seconds"] - .1
    for key, samples in (("primary_load", meta.get("thread_samples", [])),
                         ("cpu_load", meta["process"])):
        selected = [s for s in samples if lo <= s[0] <= hi]
        if len(selected) < 2:
            continue
        a, b = selected[0], selected[-1]
        if key == "primary_load" and any(s[1] != samples[0][1] for s in selected):
            continue
        delta = b[2] - a[2]
        if key == "cpu_load":
            delta += b[1] - a[1]
        values[key] = delta * 100 / (b[0] - a[0])
    return view, scheduler, values


def read_run(folder, variant):
    meta = load(folder / "run.json")
    check(meta["test"] == folder.name and meta["variant"] == variant, "label mismatch")
    check(meta["exit"] == 0 and not meta.get("timeout"), "process failed or timed out")
    check(not (meta["reconnect"] and meta["changelevel"]), "ambiguous repeat")
    check(meta["duration"] > 0 and meta["warm"] >= 0, "invalid duration")
    control = {k: meta[k] for k in CONTROLS}
    control["session"]="unknown"
    check(meta["fixtures"] and meta["command"], "missing controls")
    if meta.get("session"):
        check(len(meta["session"])==1,"Windows session changed during the run")
        control["session"]=meta["session"][0][1]
    build = {} if variant == "stock" else {k: meta[k] for k in ("ini", "dll", "overrides")}
    if variant == "stock":
        check(not any(meta.get(k) for k in ("ini", "dll", "overrides")), "unexpected stock overrides")
    else:
        check(build["ini"] and build["dll"], "missing build identity")
    events = meta["events"]
    stages = [k for k, _, _ in events]
    requests = ["map_request"] + [k for k in ("reconnect", "changelevel") if meta[k]]
    check([s for s in stages if s in ("map_request", "reconnect", "changelevel")] == requests
          and stages.count("complete") == len(requests) and "abort" not in stages, "incomplete visits")
    boot = stamps(events[:stages.index("map_request")])
    process = meta["process"]
    last = process[-1]
    values = dict(window=meta.get("window"), menu_lua=boot["menu_lua"][0], menu_dom=boot["menu_dom"][0],
                  cpu=last[1] + last[2], peak_wset=max(p[4] for p in process) / 2**20,
                  peak_private=max(p[5] for p in process) / 2**20, read=last[6] / 2**20,
                  write=last[7] / 2**20, threads=max(p[8] for p in process), wall=meta["wall"])
    phases = {"process": values}
    for i, request in enumerate(requests):
        start = stages.index(request)
        end = stages.index("complete", start)
        path = folder / ("first.json" if i + 1 < len(requests) else "frames.json")
        phase = "first" if i == 0 else request
        view, scheduler, stats = phase_stats(meta, load(path), events[start:end + 1])
        if i == 0 and len(requests) == 2:
            check(view["map"] == "gm_construct", "expected gm_construct before repeat")
            check(end < stages.index(requests[1]), "second request overlaps first visit")
        if phase == "changelevel":
            check(view["map"] == "gm_flatgrass", "changelevel did not load gm_flatgrass")
        if phase == "reconnect":
            check(view["map"] == control["first"]["map"], "reconnected to a different map")
        control[phase] = view
        build[phase] = scheduler
        phases[phase] = stats
    for stats in phases.values():
        for key, value in stats.items():
            check(value is None or (math.isfinite(value) and value >= 0), f"invalid {key}")
    return control, build, meta["order"], phases


def collect(raw):
    groups = {}
    for folder in sorted(raw.glob("final-*")):
        if not folder.is_dir():
            continue
        match = NAME.fullmatch(folder.name)
        check(match, f"bad final run name {folder.name}")
        scene, number, variant = match.groups()
        runs = groups.setdefault(scene, {})
        try:
            runs[int(number), variant] = read_run(folder, variant)
        except (KeyError, IndexError, OSError, TypeError, ValueError, ZeroDivisionError) as exc:
            raise ValueError(f"{folder.name}: {exc}") from exc
    check(groups, f"no final runs under {raw}")
    for scene, runs in groups.items():
        rounds = sorted({i for i, _ in runs})
        check(rounds == list(range(1, len(rounds) + 1)), f"{scene}: missing round")
        first = next(iter(runs.values()))[0]
        for i in rounds:
            orders = []
            for variant in VARIANTS:
                check((i, variant) in runs, f"{scene}: missing {i}-{variant}")
                control, build, order, _ = runs[i, variant]
                mismatch = []
                for k in first:
                    if first[k] == control.get(k):
                        continue
                    if k in ("first", "reconnect", "changelevel") and k in control:
                        mismatch.extend(f"{k}.{field}" for field, val in first[k].items()
                                        if control[k].get(field) != val)
                    else:
                        mismatch.append(k)
                check(not mismatch, f"{scene}-{i}-{variant}: unmatched controls {mismatch}")
                check(build == runs[1, variant][1], f"{scene}-{i}-{variant}: build or scheduler changed")
                orders.append(order)
            check(sorted(orders) == [1, 2, 3], f"{scene}-{i}: invalid order {orders}")
            check(runs[i, "v630"][1]["dll"] != runs[i, "v700"][1]["dll"],
                  f"{scene}-{i}: identical DLL for v630 and v700")
    return groups


def spread(values):
    if not values or None in values:
        return None, None, None
    return median(values), min(values), max(values)


def compare(scene, runs, phase, metric, base):
    direction = 0 if metric in NEUTRAL else 1 if UNITS[metric] == "FPS" else -1
    info = dict(scene=scene, phase=phase, metric=metric, unit=UNITS[metric], base=base,
                direction={1: "higher", -1: "lower", 0: "neutral"}[direction])
    pairs = []
    for i in range(1, len(runs) // 3 + 1):
        a, b = runs[i, base], runs[i, "v700"]
        x, y = a[3][phase].get(metric), b[3][phase].get(metric)
        delta = None if x is None or y is None else y - x
        pct = delta * 100 / x if x and delta is not None else None
        outcome = None
        if direction and delta is not None:
            outcome = "tie" if delta == 0 else "win" if direction * delta > 0 else "loss"
        pairs.append(dict(**info, round=i, base_order=a[2], v700_order=b[2],
                          reference=x, v700=y, delta=delta, pct=pct, outcome=outcome))
    valid = sum(p["delta"] is not None for p in pairs)
    summary = dict(**info, rounds=len(pairs), valid=valid)
    for key in ("reference", "v700", "delta", "pct"):
        series = [p[key] for p in pairs]
        for suffix, val in zip(("median", "min", "max"), spread(series)):
            summary[key + "_" + suffix] = val
    for result in ("win", "tie", "loss"):
        summary[result] = (sum(p["outcome"] == result for p in pairs)
                           if direction and valid == len(pairs) else None)
    return summary, pairs


def fmt(value, signed=False):
    if value is None:
        return "—"
    if 0 < abs(value) < .0005:
        return format(value, "+.2g" if signed else ".2g")
    return format(value, "+.3f" if signed else ".3f").rstrip("0").rstrip(".")


def interval(row, field):
    mid, low, high = [row[field + "_" + k] for k in ("median", "min", "max")]
    return fmt(mid) if low == high else f"{fmt(mid)} [{fmt(low)}…{fmt(high)}]"


def effect(row):
    if row["delta_median"] is None:
        return "—"
    shown = (fmt(row["pct_median"], True) + "%" if row["pct_median"] is not None
             else fmt(row["delta_median"], True) + " " + row["unit"])
    if row["win"] is not None:
        shown += f" · {row['win']}/{row['rounds']}"
        if row["win"] and row["loss"]:
            shown += " ↕"
    return shown


def report(groups):
    lines = [
        "# Парные замеры GMod Turbo 7.0",
        "",
        "Медиана [минимум…максимум] по запускам. При равных значениях показано одно число.",
        "Δ показывает медиану изменений 7.0 относительно базы в том же раунде. "
        "При нулевой базе указана разница в единицах строки. Дробь показывает число побед 7.0 из числа пар. "
        "Стрелка ↕ означает смену знака разницы между раундами.",
        "",
        "Рост FPS и снижение задержек считаются выигрышем. Для описательных показателей побед нет. "
        "Прочерк означает пропуск измерения. При ↕ устойчивое направление не установлено. "
        "Даже пять побед из пяти не доказывают эффект на уровне 5% в двустороннем тесте знаков.",
        "",
        "[Методика и ограничения](../METHOD.md) · [Диапазоны разниц](scenes.csv) · [Все пары](pairs.csv)",
    ]
    summaries, all_pairs = [], []
    for scene, runs in sorted(groups.items()):
        control = runs[1, "stock"][0]
        n = len(runs) // 3
        lines += ["", f"## {scene}", "",
                  f"{control['gamemode']} · {control['source']} · {control['scene']} · "
                  f"кэш {control['cache']} · прогрев {control['warm']} с · окно {control['duration']} с · "
                  f"раундов {n}" + (" (меньше пяти)" if n < 5 else "")]
        if n > 1 and any(len({runs[i, v][2] for i in range(1, n + 1)}) == 1 for v in VARIANTS):
            lines += ["", "Порядок запуска части версий не менялся. Возможен систематический сдвиг."]
        for phase in runs[1, "stock"][3]:
            title = {"process": "Весь запуск", "first": "Первый вход", "changelevel": "Смена карты",
                     "reconnect": "Повторное подключение"}[phase]
            lines += ["", "### " + title, ""]
            if phase != "process":
                view = control[phase]
                modes = ", ".join(f"{v} {'/'.join(map(str, runs[1, v][1][phase]))}" for v in VARIANTS)
                lines += [f"{view['map']} · {view['w']}×{view['h']} · сущностей {view['entities']} · "
                          f"mat_queue_mode/gmod_mcore_test по версиям — {modes}", ""]
                if control["warm"] and not view["warm_sampled"]:
                    lines += ["Интервалы при прогреве не записаны.", ""]
            lines += ["| Метрика | Stock | 6.3 | 7.0 | Δ к Stock | Δ к 6.3 |",
                      "|---|---:|---:|---:|---:|---:|"]
            keys = dict.fromkeys(k for run in runs.values() for k in run[3][phase])
            if phase != "process":
                keys.setdefault("input_command", None)
                keys.setdefault("primary_load", None)
                keys.setdefault("cpu_load", None)
            for key in keys:
                for base in VARIANTS[:2]:
                    summary, pairs = compare(scene, runs, phase, key, base)
                    summaries.append(summary)
                    all_pairs.extend(pairs)
                a, b = summaries[-2:]
                cells = [f"{key}, {a['unit']}", interval(a, "reference"), interval(b, "reference"),
                         interval(a, "v700"), effect(a), effect(b)]
                lines.append("| " + " | ".join(cells) + " |")
    return "\n".join(lines) + "\n", summaries, all_pairs


def write_report(raw, out):
    markdown, summaries, pairs = report(collect(raw))
    out.mkdir(parents=True, exist_ok=True)
    for name, rows in (("scenes.csv", summaries), ("pairs.csv", pairs)):
        with (out / name).open("w", encoding="utf-8", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)
    (out / "SCENES.md").write_text(markdown, encoding="utf-8")
    print(f"{len(summaries)} comparisons in {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--raw", type=Path, default=ROOT / "raw")
    parser.add_argument("--out", type=Path, default=ROOT)
    args = parser.parse_args()
    try:
        write_report(args.raw, args.out)
    except (OSError, ValueError) as error:
        parser.error(str(error))
