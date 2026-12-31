"""Regression tests. Run python -m unittest discover -s port."""
import re
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch
from zipfile import ZipFile

import measure as m
import qa45


class ProductionProfile(unittest.TestCase):
    def test_native_features(self):
        source = Path(__file__).with_name("rgds_profile.h").read_text(encoding="utf8")
        flags = source.split("native45[] = {", 1)[1].split("};", 1)[0]
        candidate = re.findall(r'"([a-z_]+)"', flags)
        self.assertEqual(candidate, qa45.CANDIDATE.split(","))
        qa45.validate_options(",".join(candidate))
        self.assertRegex(source, r"slots\s*=\s*2;")
        self.assertRegex(source, r"panelFps\s*=\s*60;")
        self.assertRegex(source, r"fpsLimit\s*=\s*panelFps;")
        self.assertRegex(source, r"flip\s*=\s*true;")

    def test_first_launch_resolution(self):
        script = Path(__file__).with_name("Gothic2.sh").read_text(encoding="utf8")
        initial = script.split("if [ ! -f Gothic.ini ]; then", 1)[1].split("\nEOF", 1)[0]
        self.assertIn("\n[INTERNAL]\nvidResIndex=0\n", initial)


class Timing(unittest.TestCase):
    def test_nearest_rank(self):
        d = m.distribution(range(100, 0, -1))
        self.assertEqual([d["p50"], d["p95"], d["p99"]], [50, 95, 99])
        self.assertEqual(m.distribution([1, 2])["p50"], 1)

    def test_tail_and_streaks(self):
        d = m.timing([22_222, 33_333, 33_334, 22_222, 35_001] + [20_000]*96)
        self.assertEqual(d["over"], 3)
        self.assertEqual(d["over33"], 3)
        self.assertEqual(d["over30fps"], 2)
        self.assertEqual(m.timing([33_330, 33_331])["over33"], 1)
        self.assertEqual(d["longest"], 2)
        self.assertEqual(d["p99"], 33_334)
        self.assertAlmostEqual(d["low"], 2_000_000/68_335)
        self.assertEqual((d["tail_frames"], d["tail_mean_us"]), (2, 68_335/2))
        self.assertEqual((d["mean_gap_us"], d["gap_us"]), (0, 11_112))
        self.assertAlmostEqual(d["low_gap_us"], 68_335/2-1_000_000/42)
        self.assertFalse(d["meets_timing"])
        self.assertTrue(m.timing([22_222]*100)["meets_timing"])
        self.assertFalse(m.timing([20_000]*99+[30_000])["meets_timing"])
        self.assertGreater(m.timing([22_222, 22_223])["mean_gap_us"], 0)

    def test_completion_path(self):
        for age in (1, 2):
            rows = []
            for n in range(8):
                # An old frame completes after the new frame is submitted.
                t = n*100
                rows.append(dict(id=n, started=t+2, submitted=t+63, logic=n+11, presenter=3,
                                 wait_start=t+age*100+66, waited=t+age*100+90,
                                 complete=t+age*100+100, gpu=n+25))
            rows[2]["complete"] += 1
            rows[3+age]["started"] += 1
            r = m.completion_path(rows)
            self.assertEqual((r["matched"], r["intervals"]), (7-age, 7))
            self.assertEqual(r["age_frames"], {age: 7-age})
            t = r["tail_mean_us"]
            self.assertEqual((t["interval"], t["logic"], t["gpu"]), (101, 13+age, 27))
            self.assertEqual(sum(t[k] for k in ("between", "critical", "presenter", "wait", "output")), 101)
            rows[2]["presenter"] = 1
            self.assertEqual(m.completion_path(rows)["tail_matched"], 0)

    def test_gpu_clock(self):
        log = "QA timestamp bits=8 period_ns=500"
        def frame(fid, start, end, slot):
            return dict(id=fid, gpu_ticks_start=start, gpu_ticks_end=end, slot=slot,
                        gpu=((end-start)&255)//2)
        rows = [frame(1, 210, 248, 0), frame(2, 244, 30, 1), frame(3, 40, 80, 2),
                frame(4, 20, 70, 0), frame(6, 60, 90, 2)]
        r = m.gpu_activity(rows, log)
        self.assertEqual(r["end_interval"]["n"], 2)
        self.assertEqual(r["end_interval"]["max"], 25)
        self.assertEqual(r["overlapping"], 1)
        self.assertEqual(r["overlap"]["max"], 2)
        self.assertEqual(r["gap"]["max"], 5)
        self.assertEqual(r["by_slot"][1]["max"], 21)
        self.assertFalse(m.gpu_activity([{}, {}], log))
        self.assertFalse(m.gpu_activity(rows, ""))
        rows[1]["gpu"] = -1
        self.assertFalse(m.gpu_activity(rows, log))

    def test_invalid_interval(self):
        for values in ([], [0], [1, -2]):
            with self.assertRaises(ValueError):
                m.timing(values)

    def test_legacy(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)/"test.dat"
            path.write_text("0 0 0 0 0 0 0 0\n1000000 1 2 3 4 5 6 7\n1020000 4 3 2 1 6 7 8\n")
            r = m.legacy(path, 1, 1)
            self.assertEqual(r["complete"]["fps"], 50)
            self.assertEqual(r["phases"]["critical"]["n"], 2)
            self.assertEqual(r["phases"]["critical"]["p99"], 10)
            self.assertFalse(r["eligible"])
            path.write_text("0 0 0 0 0 0 0 0\n1 1 2\n")
            with self.assertRaises(ValueError):
                m.legacy(path, 0)

    def test_gameplay_segments(self):
        states = ("load", "play", "play", "save", "play", "play", "play")
        rows = [dict(state=s, game_ms=i*500) for i, s in enumerate(states)]
        with self.assertRaises(ValueError):
            m.gameplay(rows, 0)
        self.assertEqual(m.gameplay(rows, .5, 2), rows[-2:])
        with self.assertRaises(ValueError):
            m.gameplay(rows, 0, 3)

    def test_outstanding(self):
        rows = [dict(id=i, submitted=t, complete=u)
                for i, (t, u) in enumerate([(10, 38), (20, 41), (30, 51), (41, 59), (60, 65)])]
        # First two submissions were still in flight when sampling began.
        pending = m.outstanding(rows, rows[2:])
        self.assertEqual((pending["n"], pending["max"], pending["mean"]), (3, 3, 2))
        self.assertEqual(m.outstanding(rows, rows[3:])["max"], 2)

    def test_visible_frames(self):
        events = [dict(id=12, sequence=0xfffffffe, time=50_000),
                  dict(id=13, sequence=0xffffffff, time=66_667),
                  dict(id=15, sequence=1, time=100_000)]
        frames = [dict(id=i, input=5_000, submitted=20_000) for i in range(12, 16)]
        flips = m.drm(events, frames, True)
        self.assertEqual((flips["n"], flips["skipped"], flips["repeats"]), (2, 1, 1))
        self.assertEqual(flips["poll_flip"]["p50"], 61667)
        self.assertNotIn("poll_flip", m.drm(events, frames, False))
        frames[0]["submitted"] = 50_001
        with self.assertRaisesRegex(ValueError, "before submission"):
            m.drm(events, frames, True)
        events[-1]["id"] = 13
        with self.assertRaises(ValueError):
            m.drm(events, frames, False)

    def test_45_cadence(self):
        events = [dict(id=i, time=seq*16666, sequence=seq) for i, seq in enumerate((0, 1, 2, 4, 5, 6, 7))]
        rows = [dict(id=i) for i in range(len(events))]
        result = m.drm(events, rows, False)
        self.assertEqual(result["cadence_112"], {"matched": 3, "windows": 4})
        self.assertEqual(result["cadence"], {1: 5, 2: 1})
        self.assertNotIn("cadence_112", m.drm(events[:3], rows[:3], False))

    def test_refresh_rollover(self):
        events = [dict(id=4, time=5, sequence=0xffffffff), dict(id=5, time=33338, sequence=1)]
        frames = [dict(id=i) for i in (4, 5)]
        result = m.drm(events, frames, False)
        self.assertEqual((result["refreshes"], result["repeats"]), (2, 1))
        events[-1]["sequence"] = 0xfffffffe
        with self.assertRaises(ValueError):
            m.drm(events, frames, False)

    def test_run_names(self):
        self.assertEqual(qa45.ident("ref-city-0-1"), "ref-city-0-1")
        for name in ("", "-v", "/var", "..", "a/b", "a b", "test;true"):
            with self.assertRaises(ValueError):
                qa45.ident(name)

    def test_direct_scan(self):
        self.assertEqual(m.scanout([{}]), {})
        r = dict(scan_begin=3000, scan_end=3521, seq0=123, seq1=124, ns0=2360000, ns1=3350000)
        result = m.scanout([r, {**r, "ns1": 0}])
        self.assertEqual(result["write_us"]["p50"], 521)
        self.assertEqual(result["start_since_vblank_us"]["p99"], 640)
        self.assertEqual((result["writes"], result["samples"], result["crossed"]), (2, 1, 1))

    def test_quicksave(self):
        def write(path, second=0, payload=b"state", game=0, name=b"name"):
            with ZipFile(path, "w") as z:
                header = b"OpenGothic/Save\0\x37\0"+len(name).to_bytes(4, "little")+name+b"\x01\0\0\0w"
                z.writestr("header", header+bytes([second])+bytes(35)+bytes([game])+bytes(18))
                for key in ("game/session", "game/daedalus", "preview.jpg"):
                    z.writestr(key, b"data")
                z.writestr("game/quests", payload)
        with tempfile.TemporaryDirectory() as d:
            p = Path(d)/"save_slot_0.sav"
            write(p)
            ref = m.save_entries(p)
            write(p, second=27)
            self.assertEqual(m.save_entries(p), ref)
            for change in (dict(game=4), dict(name=b"other"), dict(payload=b"changed")):
                write(p, **change)
                self.assertNotEqual(m.save_entries(p), ref)
            p.write_bytes(b"")
            with self.assertRaisesRegex(ValueError, "Corrupt"):
                m.save_entries(p)

    def test_pair(self):
        with tempfile.TemporaryDirectory() as d:
            a, b = Path(d)/"a", Path(d)/"b"
            for p in (a, b):
                p.mkdir()
                (p/"request").write_text(p.name+" 4")
                (p/"input.txt").write_text("0 up:500")
                (p/"Gothic.ini").write_text("vidResIndex=0")
                (p/"inputs.sha256").write_text("abc  save_slot_4.sav")
                (p/"frame-2.rgba").write_bytes(bytes(640*480*4))
            row = dict(state="play", id=1, game_ms=0, sample=-1, dt_ms=20, x=0, capture=0)
            seq = [row, {**row, "id": 2, "game_ms": 20, "capture": 1}]
            with patch.object(m, "frames", return_value=seq):
                self.assertTrue(m.pair(a, b)["matched"])
                (b/"options").write_text("RGDS_QA_OPT=audit,pixels")
                with self.assertRaisesRegex(ValueError, "Missing per-frame"):
                    m.pair(a, b)
                (b/"options").write_text("RGDS_QA_OPT=audit")
                with self.assertRaisesRegex(ValueError, "Missing NPC"):
                    m.pair(a, b)
                for r in seq:
                    r["actor_state"] = 8
                for p in (a, b):
                    (p/"options").write_text("RGDS_QA_OPT=audit,gestures")
                    (p/"logs").mkdir()
                    (p/"logs/start.log").write_text("QA_GESTURE 0 471 3\n")
                self.assertEqual(m.pair(a, b)["gestures"], [1, 1])
                (b/"logs/start.log").write_text("QA_GESTURE 0 471 5\n")
                self.assertEqual(m.pair(a, b)["differences"]["gestures"]["first_index"], 0)
                (b/"logs/start.log").write_text("QA actor digest=2\n")
                with self.assertRaisesRegex(ValueError, "Different NPC"):
                    m.pair(a, b)
                (a/"options").unlink()
                (b/"options").unlink()
                with (b/"frame-2.rgba").open("r+b") as shot:
                    shot.write(b"rgb")
                self.assertEqual(m.pair(a, b)["different_pixels"], {20: 1})
                (b/"frame-2.rgba").unlink()
                with self.assertRaises(ValueError):
                    m.pair(a, b)
            load = {**row, "id": 0, "state": "load", "dt_ms": 16}
            with patch.object(m, "frames", side_effect=[[load, *seq], [{**load, "dt_ms": 15}, *seq]]):
                with self.assertRaisesRegex(ValueError, "loading or saving"):
                    m.pair(a, b)
            with patch.object(m, "frames", side_effect=[seq, [row, {**seq[1], "dt_ms": 40}]]):
                with self.assertRaises(ValueError):
                    m.pair(a, b)

    def test_effect(self):
        with tempfile.TemporaryDirectory() as d:
            paths = [Path(d)/str(i) for i in range(9)]
            for i, p in enumerate(paths):
                p.mkdir()
                (p/"request").write_text(p.name+" 4")
                (p/"frames.csv").write_text(p.name)
                (p/"inputs.sha256").write_text("abc  save_slot_4.sav")
                (p/"options").write_text("RGDS_QA_STEP=20\n"+("RGDS_QA_OPT=clip" if i%3==2 else ""))
            changed_at = [10_000]*len(paths)
            def series(p):
                i = int(p.name)
                return [{"state": "play", "game_ms": t, "gpu": values[i],
                         "hit": int(t!=changed_at[i]), "rebuilt": 128 if t==changed_at[i] else 0,
                         "opaque": values[i] if t==changed_at[i] else 90_000}
                        for t in (0, 10_000, 10_020)]

            with patch.object(m, "frames", side_effect=series), patch.object(m, "pair", return_value={"matched": True}):
                values = [30_000, 30_020, 20_000]*3
                e = m.effect(paths, "gpu", "p95")
                self.assertTrue(e["consistent"])
                self.assertEqual((e["noise_us"], e["saving_us"]), (20, 10_010))
                self.assertTrue(m.effect(paths, "gpu", "max")["consistent"])
                rebuilt = m.effect(paths, "rebuild_opaque", "p95")
                self.assertEqual((rebuilt["frames_per_run"], rebuilt["saving_us"]), (1, 10_010))
                changed_at[-1] += 20
                with self.assertRaisesRegex(ValueError, "different times"):
                    m.effect(paths, "rebuild_opaque", "p95")
                (paths[3]/"Gothic.ini").write_text("vidResIndex=2")
                with self.assertRaisesRegex(ValueError, "Mixed baselines"):
                    m.effect(paths, "gpu", "p95")
                (paths[3]/"Gothic.ini").unlink()
                values[-1] = 31_000
                self.assertFalse(m.effect(paths, "gpu", "p95")["consistent"])
                values = [30_000, 30_020, 30_000]*3
                self.assertFalse(m.effect(paths, "gpu", "p95")["consistent"])
                (paths[2]/"options").write_text("RGDS_QA_STEP=20\nRGDS_QA_OPT=clip,prime")
                with self.assertRaisesRegex(ValueError, "one change"):
                    m.effect(paths, "gpu", "p95")

    def test_inputs(self):
        samples = [qa45.CITY, qa45.MOTION]
        samples.extend(p.read_text(encoding="utf8") for p in (Path(__file__).parent/"qa45").glob("*.txt"))
        for replay in samples:
            qa45.validate_input(replay)
        for replay in ("", "12 wrong", "-10 A", "1 A:8\n5 B", "0 save; exit", "4294967295 map:3"):
            with self.assertRaises(ValueError, msg=replay):
                qa45.validate_input(replay)
        qa45.validate_options("clip,depthcopy,async,prime")
        for value in ("unknown", "clip,,prime", "clip,clip", "partial,regions", "frustum", "mirror"):
            with self.assertRaises(ValueError, msg=value):
                qa45.validate_options(value)

    def test_recording_and_physics_checks(self):
        for opt in ("single", "duet", "quartet", "plain,early",
                    "floatbvh,cells,pencil,check_float"):
            qa45.validate_options(opt)
        for opt in ("single,duet", "single,quartet", "duet,quartet", "early",
                    "check_float", "cells", "pencil"):
            with self.assertRaises(ValueError, msg=opt):
                qa45.validate_options(opt)

    def test_experiment_dependencies(self):
        for opts in ("guard,balance,check_balance", "order,roster,check_order", "duet,retain",
                     "floatbvh,cells,quadland,check_float",
                     "fixedtree,check_boxes", "duet,stable,trio", "duet,trio", "skin,ondemand",
                     "catalog,active,balance", "quiet,fixedpose,check_pose,park,rest", "speech,check_speech,growth,priority",
                     "partial,upload,borrow", "vertical,boxes,check_boxes", "vertical,localtree,check_boxes",
                     "prime,mirror", "posequeue,check_posequeue", "panel,check_panel", "localtree", "depthcopy,check_depth"):
            qa45.validate_options(opts)
        for opts in ("fixedtree,boxes", "localtree,boxes", "fixedtree,localtree", "catalog", "active,catalog",
                     "screen", "guard", "roster", "retain", "retain,single", "stable", "stable,retain,duet", "trio",
                     "duet,trio,retain", "skin,check_pose", "ondemand", "borrow", "partial,borrow", "vertical",
                     "check_boxes", "check_posequeue", "check_panel", "check_rigid", "check_speech", "check_depth",
                     "priority", "quiet", "park", "rest", "floatbvh,quadland"):
            with self.assertRaises(ValueError, msg=opts):
                qa45.validate_options(opts)

    def test_option_groups_use_supported_flags(self):
        for required, features in qa45.REQUIRES.items():
            self.assertIn(required, qa45.OPTIONS)
            self.assertTrue(set(features) <= qa45.OPTIONS)
        for group in qa45.EXCLUSIVE:
            self.assertTrue(group <= qa45.OPTIONS)

    def test_allocator_and_unsupported_ddr(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d)
            active = [{"started": 1}, {"complete": 5}]
            basic = "time,ddr_read,ddr_write,ddr_cycles"
            (p/"sensors.csv").write_text(basic+"\n2,0,0,0\n4,0,0,0\n")
            self.assertEqual(m.sensors(p, active), {"samples": 2})
            (p/"sensors.csv").write_text(basic+",vk_reserved_kb,vk_alloc_calls,vk_alloc_fail\n"
                                        "0,0,0,0,4000,8,1\n2,0,0,0,300,10,2\n4,0,0,0,100,11,2\n")
            r = m.sensors(p, active)
            self.assertEqual(r["vk_reserved_kb"], [100, 300])
            self.assertEqual((r["vk_alloc_calls"], r["vk_alloc_fail"], r["vk_alloc_fail_total"]), (1, 0, 2))
            self.assertNotIn("ddr_read_mib_s", r)

    def test_audio_counters_and_preload(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d)
            (p/"sensors.csv").write_text(
                "time,ddr_read,ddr_write,ddr_cycles,alsa_xruns,alsa_suspends,alsa_commit_errors\n"
                "0,-1,-1,-1,0,0,0\n2,-1,-1,-1,1,0,0\n4,-1,-1,-1,1,0,1\n6,-1,-1,-1,2,0,1\n")
            result = m.sensors(p, [{"started": 1}, {"complete": 5}])
            self.assertEqual(result["alsa_xruns"], 0)
            self.assertEqual(result["alsa_xruns_total"], 1)
            self.assertEqual(result["alsa_commit_errors"], 1)
            self.assertEqual(result["alsa_commit_errors_total"], 1)

    def test_native_run(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d)
            (p/"request").write_text("demo 4")
            (p/"logs").mkdir()
            (p/"input.txt").write_text(qa45.CITY)
            n = 3601
            rows = []
            with (p/"flips.csv").open("w") as out:
                out.write("id,time,sequence\n")
                for i in range(n):
                    t = i*20000+1
                    rows.append(dict(id=i, state="play", game_ms=i*20, sample=-1, mode="base", round=-1, input=t,
                                     started=t+100, submitted=t+4500, wait_start=t+5100, complete=t+5800,
                                     critical=4400, gpu=4500, assistant=250, bottom=300, prime=0))
                    seq = (6*i+5)//5
                    out.write(f"{i},{seq*16667+6000},{seq}\n")
            log = """QA scene=640x480 depth=640x480 output=640x480 diffuse=640x480 normal=640x480 index=0 aa=0 preset=0 far=12000.000000 sampler=nearest
QA formats R11G11B10UF Depth32F RGBA8 RGBA8 R32U shaders=slot+gbuffer
QA slots=2 flip=1 gpu=1 segments=0 step=0 pose=0 mode=base uncapped=1
QA options=prime
QA maxFpsInv=0 limit=0
RGDS connector 12 CRTC 32
RGDS connector 13 CRTC 34
RGDS touch panel
QA drm monotonic=1
RGDS replay right
RGDS replay left
RGDS replay up
RGDS replay left
RGDS replay right
QA frames=3601 flips=3601 shots=0 saved=1
Gothic2Notr status=0
RESTORED panfrost
"""
            def result(data=log):
                (p/"logs/start.log").write_text(data, encoding="utf8")
                with patch.object(m, "frames", return_value=rows):
                    return m.qa(p, 10)
            r = result()
            self.assertTrue(r["eligible"], r["checks"])
            self.assertEqual(r["prime_frames"], r["active_frames"])
            self.assertTrue(r["complete"]["meets_timing"])
            self.assertEqual(r["phase_p95_gap_us"], {"critical": 0, "gpu": 0})
            for row in rows:
                row["gpu"] = 21_200
            self.assertEqual(result()["phase_p95_gap_us"]["gpu"], 1200)
            self.assertTrue(result()["complete"]["meets_timing"])
            self.assertFalse(r["flip"]["meets_timing"])  # 60 Hz cadence differs from engine completion
            for before, after, key in (("depth=640", "depth=320", "native"),
                                       ("step=0", "step=20", "uncapped"),
                                       ("uncapped=1", "uncapped=0", "uncapped"),
                                       ("uncapped=1", "uncapped=1\nQA limit=45", "uncapped"),
                                       ("segments=0", "segments=1", "timestamps"),
                                       ("options=prime", "options=prime,pixels", "benchmark"),
                                       ("options=prime", "options=check_depth", "benchmark"),
                                       ("options=prime", "options=extra_vertices", "benchmark"),
                                       ("RGDS touch", "disabled", "dual"),
                                       ("flip=1", "flip=0", "flip"),
                                       ("RGDS replay up", "", "replay"),
                                       ("RESTORED panfrost", "", "clean_exit")):
                self.assertFalse(result(log.replace(before, after))["checks"][key])
            rows[-1]["wait_start"] = rows[-1]["started"]
            self.assertFalse(result()["checks"]["clock_order"])
            rows[-1]["game_ms"] = rows[-2]["game_ms"]
            self.assertFalse(result()["checks"]["continuous"])

    def test_qa_candidate(self):
        for extra, limit, opt in (([], 3, None), (["--candidate"], 2, qa45.CANDIDATE),
                                  (["--candidate", "--slots", "3", "--opt", "audit"], 3, qa45.CANDIDATE+",audit")):
            with self.subTest(extra=extra), patch("sys.argv", ["qa45", "--prefix", "quick", *extra]), \
                    patch.object(qa45, "Device") as device:
                qa45.main()
                calls = device.return_value.run.call_args_list
                self.assertEqual([c.args[1] for c in calls], list(qa45.ROUTES))
                for call in calls:
                    config = call.args[-1]
                    self.assertEqual((config.slots, config.opt, config.paced, config.cap45), (limit, opt, False, False))

    def test_qa_cap45(self):
        for option in ("--step 20", "--pose 40000", "--headless", "--direct", "--paced", "--mode empty"):
            with self.subTest(option=option), patch("sys.argv", ["qa45", "--cap45", *option.split()]), \
                    patch("sys.stderr"), patch.object(qa45, "Device") as device, self.assertRaises(SystemExit) as err:
                qa45.main()
            self.assertEqual(err.exception.code, 2)
            device.assert_not_called()
        with patch("sys.argv", ["qa45", "--cap45", "--prefix", "example", "--routes", "city"]), \
                patch.object(qa45, "Device") as device:
            qa45.main()
        self.assertTrue(device.return_value.run.call_args.args[-1].cap45)

    def test_qa_cap60(self):
        for option in ("--cap45", "--step 20", "--pose 40000", "--headless", "--direct", "--paced", "--mode empty"):
            with self.subTest(option=option), patch("sys.argv", ["qa45", "--cap60", *option.split()]), \
                    patch("sys.stderr"), patch.object(qa45, "Device") as device, self.assertRaises(SystemExit) as err:
                qa45.main()
            self.assertEqual(err.exception.code, 2)
            device.assert_not_called()
        with patch("sys.argv", ["qa45", "--cap60", "--candidate", "--prefix", "example", "--routes", "city"]), \
                patch.object(qa45, "Device") as device:
            qa45.main()
        config = device.return_value.run.call_args.args[-1]
        self.assertTrue(config.cap60)
        self.assertFalse(config.cap45)
        self.assertEqual(config.slots, 2)

    def test_suite_layout(self):
        with self.assertRaises(ValueError):
            m.suite([Path("city")]*9)

    def test_suite_identity(self):
        with tempfile.TemporaryDirectory() as d:
            paths = []
            for name, slot in qa45.ROUTES.items():
                for i in range(3):
                    p = Path(d)/f"{name}-{i}"
                    p.mkdir()
                    paths.append(p)
                    (p/"request").write_text(f"{p.name} {slot}")
                    (p/"input.txt").write_text(qa45.CITY if name=="city" else qa45.MOTION)
                    (p/"options").write_text("RGDS_QA_SLOTS=2\n")
                    (p/"Gothic.ini").write_text("vidResIndex=0")
                    (p/"frames.csv").write_text(p.name)
                    (p/"inputs.sha256").write_text(f"a  Gothic2Notr-qa\nb  Gothic2.sh\nc  save_slot_{slot}.sav\n")
            with patch.object(m, "qa", return_value={}):
                self.assertEqual(len(m.suite(paths)), 9)
                self.assertEqual(len(m.suite(paths[::3], quick=True)), 3)
                with self.assertRaises(ValueError):
                    m.suite(paths[::3])
                with self.assertRaisesRegex(ValueError, "per route"):
                    m.suite(paths[:3], quick=True)
                with self.assertRaises(ValueError):
                    m.suite(paths, quick=True)
                (paths[1]/"frames.csv").write_text(paths[0].name)
                with self.assertRaisesRegex(ValueError, "Duplicate trace"):
                    m.suite(paths)
                (paths[1]/"frames.csv").write_text(paths[1].name)
                (paths[-1]/"options").write_text("RGDS_QA_SLOTS=3\n")
                with self.assertRaisesRegex(ValueError, "Mixed"):
                    m.suite(paths)
                (paths[0]/"inputs.sha256").write_text("a  Gothic2Notr-qa\nb  Gothic2.sh\nc  save_slot_2.sav\n")
                with self.assertRaisesRegex(ValueError, "slot"):
                    m.suite(paths)

    def test_matrix_pixels(self):
        rows = [dict(round=0, sample=9, id=i, mode=mode, capture=1)
                for i, mode in enumerate(("base", "repeat", "simple"))]
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)
            for row in rows:
                (path/f"frame-{row['id']}.rgba").write_bytes(bytes(640*480*4))
            with (path/"frame-2.rgba").open("r+b") as f:
                f.write(b"abcde")
            self.assertEqual(m.matrix_pixels(path, rows), {"repeat": 0, "simple": 2})
            with (path/"frame-1.rgba").open("r+b") as f:
                f.write(b"abc")
            with self.assertRaisesRegex(ValueError, "reference and repeat"):
                m.matrix_pixels(path, rows)

    def test_rotations(self):
        variants = "base repeat logic empty simple noactors nostatic noread nodisplay".split()
        rows = [dict(complete=0)]
        for i in range(18):
            for j in range(len(variants)):
                name = variants[(i+j) % len(variants)]
                for k in range(10):
                    interval = 30_000 if k<3 else 20_000 if name=="base" else 18_000
                    rows.append(dict(complete=rows[-1]["complete"]+interval, round=i-2, mode=name, sample=k,
                                     game_ms=25000, x=0, y=0, z=0, yaw=0, visible=100, meshlets=99,
                                     critical=1, gpu=-1, gpu_geometry=-1, gpu_light=-1, gpu_copy=-1,
                                     gpu_post=-1, batches=1, triangles=2, readback=0, display=0))
        with patch.object(m, "frames", return_value=rows):
            r = m.matrix(Path("example"))
            self.assertEqual(r["saving"]["simple"]["interval"], 2000)
            self.assertEqual(r["wins"]["repeat"]["interval"], 16)
            self.assertNotIn("gpu", r["baseline"])
            self.assertEqual(r["noise"]["interval"], 2000)
            rows[-1]["yaw"] = 1
            with self.assertRaises(ValueError):
                m.matrix(Path("example"))
            rows.pop()
            with self.assertRaises(ValueError):
                m.matrix(Path("example"))


if __name__ == "__main__":
    unittest.main()
