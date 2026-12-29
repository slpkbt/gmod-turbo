"""No game or live data needed. Synthetic fixtures never enter release7/raw."""
import csv
import json
import tempfile
import unittest
from pathlib import Path

import compare_scenes as scenes


def write(path, data):
    path.write_text(json.dumps(data), encoding="utf-8")


def fixture(folder, variant, order, duration, repeat):
    events = []

    def mark(name, t):
        events.append([name, t, str(t - .1)])

    mark("menu_lua", .4)
    mark("menu_dom", .6)
    for i, name in enumerate(["map_request", repeat] if repeat else ["map_request"]):
        t = 1 + i * (duration + 5)
        mark(name, t)
        mark("client_lua", t + .5)
        mark("entities", t + 1)
        mark("first_render", t + 1.5)
        mark("input_command", t + 1.6)
        mark("complete", t + 2.5 + duration)
        frames = dict(mode="sandbox", map="gm_flatgrass" if name == "changelevel" else "gm_construct",
                      w=1920, h=1080, pos="0 0 0", angles="0 90 0", entities=70, lua_kib=1,
                      cv=dict(fps_max="0", mat_vsync="0", mat_picmip="0", r_lod="-1",
                              gmod_mcore_test=str(int(variant != "stock")),
                              mat_queue_mode="2" if variant == "v700" else "-1"),
                      ms=[5] * 200 * duration if i else [10] * 100 * duration,
                      warm_ms=[10] * 60 + [100, 300])
        write(folder / ("first.json" if repeat and not i else "frames.json"), frames)
    wall = events[-1][1] + .25
    mark("exit", wall)
    times = [i / 4 for i in range(1, int(wall * 4))]
    run = dict(test=folder.name, variant=variant, order=order, duration=duration, warm=1,
               scene="empty", source="listen", cache="warm", gamemode="sandbox", command=["game"],
               video="1920x1080", capture=False, fixtures={"client": "test"}, events=events,
               exit=0, wall=wall, window=.25, reconnect=repeat == "reconnect",
               changelevel=repeat == "changelevel",
               process=[[t, t, t / 4, 1, 2**20, 2**21, 0, 0, 10] for t in times],
               thread_samples=[[t, 1, t / 2, t] for t in times])
    if variant != "stock":
        run.update(ini=variant, dll=variant, overrides=[])
    write(folder / "run.json", run)


class Comparisons(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(dir=Path(__file__).parent)
        self.addCleanup(temp.cleanup)
        self.raw = Path(temp.name)
        self.folder = self.raw / "final-lab-1-v700"
        self.group("lab")

    def group(self, name, count=1, duration=2, repeat=None):
        for i in range(1, count + 1):
            for slot, variant in enumerate(scenes.VARIANTS):
                folder = self.raw / f"final-{name}-{i}-{variant}"
                folder.mkdir()
                fixture(folder, variant, 1 + (i - 1 + slot) % 3, duration, repeat)

    def test_session_changed(self):
        path=self.folder / "run.json"
        obj=scenes.load(path)
        obj["session"]=[[0,"unlocked"],[2,"locked"]]
        write(path,obj)
        with self.assertRaisesRegex(ValueError,"session changed"):
            scenes.collect(self.raw)

    def test_session_mismatch(self):
        for folder in self.raw.iterdir():
            path=folder/"run.json"
            obj=scenes.load(path)
            obj["session"]=[[0,"locked" if folder==self.folder else "unlocked"]]
            write(path,obj)
        with self.assertRaisesRegex(ValueError,"unmatched controls"):
            scenes.collect(self.raw)

    def test_paired_median_is_not_ratio_of_medians(self):
        runs = {}
        for n, (x, y) in enumerate([(100, 110), (200, 220), (300, 150)], 1):
            for name, value in (("stock", x), ("v700", y), ("v630", 1)):
                runs[n, name] = (None, None, 1, {"first": {"avg": value, "p99": value}})
        row, _ = scenes.compare("lab", runs, "first", "avg", "stock")
        self.assertEqual((row["pct_median"], row["pct_min"], row["pct_max"]), (10, -50, 10))
        self.assertEqual((row["delta_median"], row["win"], row["loss"]), (10, 2, 1))
        self.assertIn("↕", scenes.effect(row))
        reverse, _ = scenes.compare("lab", runs, "first", "p99", "stock")
        self.assertEqual(reverse["win"], 1)

    def test_distinct_windows_revisit_and_csv(self):
        self.group("reload-map", 2, 4, "changelevel")
        self.group("retry", 1, 3, "reconnect")
        (self.raw / "baseline-1-stock").mkdir()
        out = self.raw / "report"
        scenes.write_report(self.raw, out)
        with (out / "scenes.csv").open(encoding="utf-8", newline="") as f:
            data = list(csv.DictReader(f))
        with (out / "pairs.csv").open(encoding="utf-8", newline="") as f:
            pairs = list(csv.DictReader(f))
        self.assertEqual(len(pairs), sum(int(r["rounds"]) for r in data))
        self.assertEqual({r["base"] for r in data}, {"stock", "v630"})
        self.assertIn("gm_flatgrass", (out / "SCENES.md").read_text(encoding="utf-8"))
        rows = {(r["scene"], r["phase"], r["metric"]): r for r in data}
        for scene, phase, key, expected in [
            ("lab", "process", "peak_private", 2), ("lab", "first", "seconds", 2),
            ("reload-map", "first", "avg", 100), ("reload-map", "changelevel", "avg", 200),
            ("retry", "reconnect", "seconds", 3), ("retry", "reconnect", "warm_p99", 300),
            ("retry", "reconnect", "warm_over100", 1), ("retry", "reconnect", "warm_peak", 300),
            ("retry", "reconnect", "primary_load", 50), ("retry", "reconnect", "cpu_load", 125),
        ]:
            self.assertAlmostEqual(float(rows[scene, phase, key]["v700_median"]), expected)
        zero = rows["lab", "first", "over50"]
        self.assertEqual((zero["tie"], zero["pct_median"]), ("1", ""))

    def test_second_input_not_inherited_and_thread_mismatch(self):
        self.group("again", repeat="reconnect")
        path = self.raw / "final-again-1-stock/run.json"
        run = scenes.load(path)
        run["events"] = [e for e in run["events"] if e[0] != "input_command" or e[1] < 5]
        run["thread_samples"][-3][1] = 99
        write(path, run)
        phases = scenes.collect(self.raw)["again"][1, "stock"][3]
        self.assertIn("input_command", phases["first"])
        self.assertNotIn("input_command", phases["reconnect"])
        self.assertNotIn("primary_load", phases["reconnect"])

    def test_bad_run_prevents_publication(self):
        path = self.folder / "run.json"
        run = scenes.load(path)
        for mutation in (dict(cache="cold"), dict(exit=1), dict(timeout=True),
                         dict(order=1), dict(variant="stock"), dict(reconnect=True), dict(dll="v630"),
                         dict(fixtures={"client": "changed"}), dict(events=run["events"][:-2])):
            with self.subTest(mutation=list(mutation)):
                write(path, {**run, **mutation})
                with self.assertRaises(ValueError):
                    scenes.write_report(self.raw, self.raw / "report")
                self.assertFalse((self.raw / "report").exists())

    def test_changed_build_and_scheduler(self):
        self.group("pair", 2)
        directory = self.raw / "final-pair-2-v630"
        for name in ("dll", "ini", "mat_queue_mode"):
            path = directory / ("frames.json" if name == "mat_queue_mode" else "run.json")
            original = scenes.load(path)
            obj = scenes.load(path)
            (obj["cv"] if "cv" in obj else obj)[name] = "changed"
            write(path, obj)
            with self.assertRaisesRegex(ValueError, "build or scheduler"):
                scenes.collect(self.raw)
            write(path, original)

    def test_incomplete_triple(self):
        (self.raw / "final-lab-2-stock").mkdir()
        fixture(self.raw / "final-lab-2-stock", "stock", 1, 2, None)
        with self.assertRaisesRegex(ValueError, "missing 2-v630"):
            scenes.collect(self.raw)

    def test_invalid_frame_stream_or_view(self):
        path = self.folder / "frames.json"
        f = scenes.load(path)
        for mutation in (dict(ms=[0]), dict(ms=[float("nan")]), dict(ms=[10]),
                         dict(warm_ms=[100]), dict(warm_ms=[]), dict(entities=99),
                         dict(angles="changed"), dict(w=1280),
                         dict(cv={**f["cv"], "r_lod": "2"}), dict(mode="darkrp")):
            with self.subTest(mutation=list(mutation)):
                write(path, {**f, **mutation})
                with self.assertRaises(ValueError):
                    scenes.collect(self.raw)

    def test_boundary_stutter_preserved(self):
        path = self.folder / "frames.json"
        data = scenes.load(path)
        data["warm_ms"] = [990, 410]
        data["ms"] = [10] * 159 + [500]
        write(path, data)
        values = scenes.collect(self.raw)["lab"][1, "v700"][3]["first"]
        self.assertEqual((values["warm_over250"], values["over250"]), (2, 1))
        self.assertAlmostEqual(values["seconds"], 2.09)

    def test_frame_tail_math(self):
        stats = scenes.metrics([1] * 198 + [50, 100])
        self.assertAlmostEqual(stats["avg"], 200000 / 348)
        self.assertAlmostEqual(stats["low1"], 2000 / 150)
        self.assertEqual((stats["low01"], stats["p99"], stats["p999"]), (10, 1, 100))
        self.assertEqual((stats["over50"], stats["over100"]), (1, 0))


if __name__ == "__main__":
    unittest.main()
