"""Report legacy eight-column traces or a QA directory with CPU, Vulkan and DRM clocks."""

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import csv
import hashlib
import json
import math
from pathlib import Path
import re
from statistics import mean, median
from zipfile import BadZipFile, ZipFile

BUDGET = 1_000_000 // 45
PHASES = ("logic", "animation", "encode", "submit", "wait", "readback", "pace+present")
COUNTERS = ("clusters", "visible", "meshlets", "actors", "batches", "triangles", "checks", "rebuilt", "hit", "depth_used", "depth_async", "lit", "merged", "lod", "water", "ghost", "npcs", "near_npcs", "capture", "water_cull", "mobs", "asleep", "paths", "dialog", "attack", "weapon", "hp",
            "sets", "set_hit", "set_saved", "land", "land_hits", "land_tris", "land_rays", "tree_queries", "tree_hits", "tree_updates", "tree_rays",
            "instance_bytes", "objects", "object_tris", "wide", "float_queries", "float_hits", "float_tris", "float_rays", "chains", "commands", "lookups", "vector_fetch", "sections", "texel_tris", "alpha_tris", "water_seen", "queue_bytes", "queue_grows", "retained", "saved_cull", "early_tris", "same_layout")
TIMERS = ("script", "npc", "order", "particles", "interactive", "policy", "perception", "physics", "audio", "music", "animation", "camera", "assistant",
          "bottom", "reuse", "ui_paint", "ui_mesh", "npc_anim", "mob_anim", "opaque", "lookup", "record", "instances", "depth", "visibility", "workers", "index", "index_wait", "index_work",
          "part0", "part1", "part2", "part3", "depth_read", "depth_reduce", "presenter", "gpu", "gpu_prepare", "gpu_geometry",
          "gpu_light", "gpu_post", "gpu_copy")
SPANS = {"critical": ("started", "submitted"), "logic": ("started", "logic_end"),
         "anim_camera": ("logic_end", "anim_end"), "encode": ("anim_end", "encoded"),
         "submit": ("encoded", "submitted"), "wait": ("wait_start", "waited"),
         "readback": ("waited", "copied"), "pace": ("copied", "present"),
         "display": ("present", "complete"), "output": ("waited", "complete"),
         "poll_complete": ("input", "complete")}


def distribution(values):
    ordered = sorted(values)
    n = len(ordered)
    if not n:
        raise ValueError("Empty sample")
    return {"n": n, "mean": mean(ordered), "max": ordered[-1],
            **{f"p{p}": ordered[(p*n-1)//100] for p in (50, 95, 99)}}


def timing(intervals):
    """All values in microseconds. Keep original order for over-budget streaks."""
    d = distribution(intervals)
    if min(intervals) <= 0:
        raise ValueError("Non-monotonic frame clock")
    slow = sorted(intervals, reverse=True)[:math.ceil(len(intervals)/100)]
    longest = streak = 0
    for t in intervals:
        streak = streak+1 if t > BUDGET else 0
        longest = max(longest, streak)
    tail_mean = mean(slow)
    d.update(seconds=sum(intervals)/1_000_000, fps=1_000_000/d["mean"], low=1_000_000/tail_mean,
             over=sum(t > BUDGET for t in intervals), longest=longest,
             over33=sum(t > 33_330 for t in intervals), over30fps=sum(t > 1_000_000//30 for t in intervals),
             over35=sum(t > 35_000 for t in intervals), tail_frames=len(slow), tail_mean_us=tail_mean,
             mean_gap_us=max(0, d["mean"]-1_000_000/45), low_gap_us=max(0, tail_mean-1_000_000/42),
             gap_us=max(0, d["p99"]-BUDGET))
    d["meets_timing"] = d["fps"] >= 45 and d["p99"] <= BUDGET and d["low"] >= 42
    return d


def intervals(rows, field):
    return [b[field]-a[field] for a, b in zip(rows, rows[1:])]


def outstanding(rows, active):
    """Count submitted frames awaiting software completion, including this one.

    Include older frames submitted during warmup. A signalled GPU fence and a
    completed display flip have different lifetimes from these software slots.
    """
    completed = [r["complete"] for r in rows]
    indices = {r["id"]: i for i, r in enumerate(rows)}
    sizes = []
    for r in active:
        i = indices[r["id"]]
        sizes.append(i + 1 - bisect_right(completed, r["submitted"], 0, i))
    return distribution(sizes)


def legacy(path, warmup, detail=0):
    rows = [tuple(map(int, line.split())) for line in path.read_text().splitlines()]
    if len(rows)<2 or any(len(row)!=8 or min(row)<0 for row in rows):
        raise ValueError("Expected at least two complete eight-column frame records")
    if any(a[0]>=b[0] for a, b in zip(rows, rows[1:])):
        raise ValueError("Non-monotonic frame clock")
    active = [r for r in rows if r[0]-rows[0][0] >= warmup*1_000_000]
    if len(active)<2:
        raise ValueError("No complete frame intervals after warmup")
    times = intervals(active, 0)
    critical = [sum(row[1:5]) for row in active]
    phases = {k: distribution(v) for k, v in zip(PHASES, list(zip(*active[1:]))[1:])}
    phases["critical"] = distribution(critical)
    slow = sorted(zip(times, active[1:]), reverse=True)[:detail]
    return {"name": path.name, "complete": timing(times), "phases": phases,
            "critical_over": sum(t>BUDGET for t in critical), "eligible": False,
            "slowest": [{"seconds": (r[0]-rows[0][0])/1_000_000, "interval": t,
                         **dict(zip(PHASES, r[1:]))} for t, r in slow]}


def records(path):
    with path.open(encoding="utf8", newline="") as stream:
        for row in csv.DictReader(stream):
            if None in row or None in row.values():
                raise ValueError(f"Incomplete row in {path}")
            yield {k: v if k in ("state", "mode") else int(v) for k, v in row.items()}


def frames(path):
    rows = list(records(path/"frames.csv"))
    for i, row in enumerate(rows):
        if i and (row["id"]<=rows[i-1]["id"] or row["complete"]<=rows[i-1]["complete"]):
            raise ValueError(f"Out-of-order frame {row['id']}")
        for key, (start, end) in SPANS.items():
            row[key] = row[end]-row[start]
            if row[key]<0:
                raise ValueError(f"Negative {key} in frame {row['id']}")
    return rows


def gameplay(rows, warmup, segment=None):
    groups = []
    for i, row in enumerate(rows):
        if row["state"]!="play":
            continue
        if not i or rows[i-1]["state"]!="play":
            groups.append([])
        groups[-1].append(row)
    if not groups:
        raise ValueError("No gameplay frames")
    if segment is None and len(groups)>1:
        raise ValueError(f"{len(groups)} gameplay segments. Select one with --segment (1-based)")
    if segment is not None and not 1<=segment<=len(groups):
        raise ValueError("Gameplay segment out of range")
    group = groups[(segment or 1)-1]
    if any(t<0 for t in intervals(group, "game_ms")):
        raise ValueError("Non-monotonic simulation clock")
    active = [r for r in group if r["game_ms"]-group[0]["game_ms"]>=warmup*1000]
    if len(active)<2:
        raise ValueError("No complete frame intervals after warmup")
    return active


def completion_path(active):
    """Match each completion with the newer submission that initiated its wait.

    Restrict this diagnostic to synchronous presentation. The last outstanding
    submissions may have no record at shutdown. Leave those intervals in the
    acceptance statistics but do not invent a CPU sample for them.
    """
    by_submit = {r["submitted"]: r for r in active}
    ranked = sorted(zip(active, active[1:]), key=lambda p: p[0]["complete"]-p[1]["complete"])
    tail_size = math.ceil(len(ranked)/100)
    matched, slow, ages = [], [], Counter()
    for i, (prev, done) in enumerate(ranked):
        if "presenter" not in done:
            continue
        cpu = by_submit.get(done["wait_start"]-done["presenter"])
        if (not cpu or cpu["id"]-done["id"] not in (1, 2)
                or not prev["complete"]<=cpu["started"]<=cpu["submitted"]<=done["wait_start"]):
            continue
        dt = done["complete"]-prev["complete"]
        sample = {"interval": dt, "between": cpu["started"]-prev["complete"],
                  "critical": cpu["submitted"]-cpu["started"], "presenter": done["presenter"],
                  "wait": done["waited"]-done["wait_start"], "output": done["complete"]-done["waited"]}
        # These five spans partition the wall-clock interval. The following
        # CPU details and GPU timestamp pairs can overlap with other spans.
        if min(sample.values())<0:
            continue
        sample.update({k: cpu[k] for k in ("logic", "anim_camera", "encode", "submit", "npc", "index")
                       if k in cpu})
        if done.get("gpu", 0)>0:
            sample["gpu"] = done["gpu"]
        ages[cpu["id"]-done["id"]] += 1
        matched.append(sample)
        if i<tail_size:
            slow.append(sample)

    def averages(group):
        if not group:
            return {}
        return {k: mean(r[k] for r in group) for k in group[0] if all(k in r for r in group)}
    if not matched:
        return {}
    return {"matched": len(matched), "intervals": len(ranked), "age_frames": dict(ages),
            "mean_us": averages(matched), "tail_matched": len(slow), "tail_frames": tail_size,
            "tail_mean_us": averages(slow)}


def gpu_activity(rows, log):
    """Compare GPU timestamp pairs on the device clock alone, including counter wrap."""
    info = re.search(r"QA timestamp bits=(\d+) period_ns=([\d.eE+-]+)", log)
    if not info or len(rows)<2 or "gpu_ticks_start" not in rows[0]:
        return {}
    bits, ns = int(info[1]), float(info[2])
    if not 0<bits<=64 or ns<=0 or not math.isfinite(ns):
        return {}
    mask = (1<<bits)-1
    elapsed, overlap, gaps = [], [], []
    by_slot = defaultdict(list)
    for a, b in zip(rows, rows[1:]):
        # Missing results or an ambiguous half-range jump break the chain.
        if b["id"]!=a["id"]+1 or min(a["gpu"], b["gpu"])<=0:
            continue
        interval = (b["gpu_ticks_end"]-a["gpu_ticks_end"]) & mask
        span = (b["gpu_ticks_end"]-b["gpu_ticks_start"]) & mask
        if min(interval, span)==0 or max(interval, span)>mask//2:
            continue
        elapsed.append(round(interval*ns/1000))
        overlap.append(round(max(0, span-interval)*ns/1000))
        gaps.append(round(max(0, interval-span)*ns/1000))
        by_slot[b["slot"]].append(b["gpu"])
    if not elapsed:
        return {}
    return {"end_interval": distribution(elapsed), "overlapping": sum(v>0 for v in overlap),
            "overlap": distribution(overlap), "gap": distribution(gaps),
            "by_slot": {k: distribution(v) for k, v in sorted(by_slot.items())}}


def drm(events, rows, monotonic):
    by_id = {r["id"]: r for r in rows}
    matched = [e for e in events if e["id"] in by_id]
    if len(matched)<2:
        return {}
    if min(intervals(matched, "id")) <= 0:
        raise ValueError("Repeated or out-of-order DRM frame id")
    deltas = [t & 0xffffffff for t in intervals(matched, "sequence")]
    if min(deltas)==0 or max(deltas)>=2**31:
        raise ValueError("Invalid DRM sequence")
    flips = timing(intervals(matched, "time"))
    flips.update(refreshes=sum(deltas), repeats=sum(deltas)-len(deltas),
                 skipped=len(rows)-len(matched), cadence=dict(Counter(deltas)))
    # At 45 FPS on a 60 Hz panel, every three adjacent intervals should
    # contain two single refreshes and one double, in any starting phase.
    if len(deltas)>=3:
        pattern = {(1, 1, 2), (1, 2, 1), (2, 1, 1)}
        aligned = sum(t in pattern for t in zip(deltas, deltas[1:], deltas[2:]))
        flips["cadence_112"] = {"matched": aligned, "windows": len(deltas)-2}
    if monotonic:
        latency = [e["time"]-by_id[e["id"]]["input"] for e in matched]
        if min(latency)<0:
            raise ValueError("Flip before input polling")
        from_submit = [e["time"]-by_id[e["id"]]["submitted"] for e in matched]
        if min(from_submit)<0:
            raise ValueError("Flip before submission")
        flips["poll_flip"] = distribution(latency)
        flips["submit_flip"] = distribution(from_submit)
    return flips


def scanout(rows):
    """Compare direct writes with CRTC sequence boundaries. This cannot detect a visible tear."""
    marked = [r for r in rows if r.get("scan_begin")]
    if not marked:
        return {}
    valid = [r for r in marked if 0 < r["ns0"] <= r["ns1"] and r["seq1"] >= r["seq0"]]
    result = {"writes": len(marked), "samples": len(valid)}
    if valid:
        result.update(write_us=distribution([r["scan_end"]-r["scan_begin"] for r in valid]),
                      start_since_vblank_us=distribution([r["scan_begin"]-r["ns0"]//1000 for r in valid]),
                      crossed=sum(r["seq1"]!=r["seq0"] for r in valid))
    return result


def captures(path, rows):
    result = {}
    index = {r["id"]: r for r in rows}
    for f in path.glob("frame-*.rgba"):
        r = index[int(f.stem[6:])]
        if r["state"] not in ("play", "paused"):
            continue
        ms = r.get("replay_ms", r["game_ms"])
        if ms in result or f.stat().st_size!=640*480*4:
            raise ValueError(f"Bad or duplicate capture at {ms} in {path}")
        result[ms] = f
    scheduled = sum(r.get("capture", 0) for r in rows)
    if scheduled and scheduled!=len(result):
        raise ValueError(f"Missing capture in {path}")
    return result


def save_entries(path):
    """Check every quicksave member, excluding only the host clock in the pinned save format."""
    result = {}
    try:
        with ZipFile(path) as archive:
            for entry in archive.infolist():
                if entry.filename in result:
                    raise ValueError(f"Duplicate save entry in {path}")
                data = archive.read(entry)
                if entry.filename=="header":
                    if not data.startswith(b"OpenGothic/Save\0\x37\0"):
                        raise ValueError(f"Expected OpenGothic save version 55 in {path}")
                    pos = 18
                    for _ in range(2):  # UTF-8 name and world, with uint32 byte lengths
                        pos += 4+int.from_bytes(data[pos:pos+4], "little")
                    if pos+36+19>len(data):
                        raise ValueError(f"Short save header in {path}")
                    data = data[:pos]+data[pos+36:]  # nine int32 fields of pcTime
                result[entry.filename] = hashlib.sha256(data).digest()
    except BadZipFile as exc:
        raise ValueError(f"Corrupt quicksave in {path}") from exc
    if not {"header", "game/session", "game/daedalus", "game/quests", "preview.jpg"}<=result.keys():
        raise ValueError(f"Incomplete quicksave in {path}")
    return result


def pair(base, candidate):
    """Compare fixed-step replays, including exact RGBA output at every captured time."""
    a, b = frames(base), frames(candidate)
    if not route(base) or route(base)!=route(candidate):
        raise ValueError("Expected a matching route")
    for f in ("input.txt", "Gothic.ini"):
        if (base/f).read_bytes()!=(candidate/f).read_bytes():
            raise ValueError(f"Different {f}")
    def inputs(p):
        return sorted(s for s in (p/"inputs.sha256").read_text().splitlines() if "save_slot_" in s)
    if not inputs(base) or inputs(base)!=inputs(candidate):
        raise ValueError("Different saves")
    def timeline(rows):
        return [r for r in rows if r["state"] in ("play", "paused")]
    x, y = timeline(a), timeline(b)
    if not x or not y or any(r["sample"]>=0 for r in x+y):
        raise ValueError("Pair two non-frozen replays")
    steps = {r["dt_ms"] for r in x+y if r["state"]=="play"}
    if len(steps)!=1 or min(steps)<=0:
        raise ValueError("Expected matching fixed simulation steps")

    # Finalize can install and tick a loaded world in the same frame.
    # Do not silently pair traces that differ before game_ms starts.
    def transitions(rows):
        return [(r["state"], r["game_ms"], r["dt_ms"], r.get("actor_state"))
                for r in rows if r["state"] not in ("play", "paused") and r["dt_ms"]>0]

    if transitions(a)!=transitions(b):
        raise ValueError("Mismatched simulation steps during loading or saving")
    keys = ("state", "dt_ms", "game_ms", "replay_ms", "x", "y", "z", "yaw", "npcs", "near_npcs", "checks", "paths",
            "dialog", "attack", "weapon", "hp", "actor_state", "focus_id", "focus_hp", "rgba_crc", "meshlets", "actors",
            "batches", "triangles", "clusters", "visible", "depth_used", "water", "ghost", "mobs")
    diffs = {}
    for key in keys:
        if (key in x[0])!=(key in y[0]):
            raise ValueError(f"Only one replay reports {key}")
        if key not in x[0]:
            continue
        times = [u["game_ms"] for u, v in zip(x, y) if u[key]!=v[key]]
        if times:
            diffs[key] = {"frames": len(times), "first_ms": times[0]}
    def audit(path, run):
        opts = (path/"options").read_text() if (path/"options").is_file() else ""
        flags = {f for s in re.findall(r"^RGDS_QA_OPT=(.*)$", opts, re.M) for f in s.split(",")}
        if "pixels" in flags and any(not r.get("rgba_crc") for r in run):
            raise ValueError(f"Missing per-frame RGBA checks in {path}")
        if "audit" in flags and any(not r.get("actor_state") for r in run if r["state"]=="play"):
            raise ValueError(f"Missing NPC state in {path}")
        digest, gestures = None, None
        if flags.intersection({"audit", "gestures"}):
            log = (path/"logs/start.log").read_text(encoding="utf8", errors="replace")
            if "audit" in flags:
                version = re.search(r"^QA actor digest=(\d+)", log, re.M)
                digest = int(version[1]) if version else 1
            if "gestures" in flags:
                gestures = re.findall(r"^QA_GESTURE (.+)$", log, re.M)
        return digest, gestures

    version, ga = audit(base, x)
    other, gb = audit(candidate, y)
    if version!=other or (ga is None)!=(gb is None):
        raise ValueError("Different NPC audit or gesture settings")
    if ga!=gb:
        first = next((i for i, (u, v) in enumerate(zip(ga, gb)) if u!=v), min(len(ga), len(gb)))
        diffs["gestures"] = {"events": [len(ga), len(gb)], "first_index": first}
    saved = None
    if re.search(r"^\s*\d+\s+save(?:\s|$)", (base/"input.txt").read_text(), re.M):
        left, right = (save_entries(p/"save_slot_0.sav") for p in (base, candidate))
        saved = [len(left), len(right)]
        if left!=right:
            changed = sorted(k for k in left.keys() | right.keys() if left.get(k)!=right.get(k))
            diffs["quicksave"] = {"changed": len(changed), "first": changed[0]}
    sa, sb = captures(base, a), captures(candidate, b)
    if not sa or sa.keys()!=sb.keys():
        raise ValueError("Expected matching screenshots")
    pixels = {}
    for ms in sorted(sa):
        f, g = sa[ms].read_bytes(), sb[ms].read_bytes()
        if f!=g:
            pixels[ms] = sum(s!=t for s, t in zip(memoryview(f).cast("I"), memoryview(g).cast("I")))
    return {"baseline": base.name, "candidate": candidate.name, "frames": [len(x), len(y)],
            "actor_digest": version, "gestures": None if ga is None else [len(ga), len(gb)],
            "quicksave_entries": saved,
            "rgba_checks": sum(bool(u.get("rgba_crc") and v.get("rgba_crc")) for u, v in zip(x, y)),
            "observed": [k for k in keys if k in x[0] and k in y[0]], "differences": diffs,
            "shots": len(sa), "different_pixels": pixels, "matched": not (diffs or pixels) and len(x)==len(y)}


def sensors(path, active):
    if not (path/"sensors.csv").is_file():
        return {}
    samples = [r for r in records(path/"sensors.csv") if active[0]["started"]<=r["time"]<=active[-1]["complete"]]
    if len(samples)<2:
        return {}
    a, b = samples[0], samples[-1]
    result = {"samples": len(samples)}
    for key in ("temp0_mc", "temp1_mc", "cpu_khz", "gpu_hz", "rss_kb", "hwm_kb", "available_kb", "cma_kb", "swap_kb",
                "vk_reserved_kb", "texture_kb", "mip_kb"):
        v = [s[key] for s in samples if s.get(key, -1)>=0]
        if v:
            result[key] = [min(v), max(v)]
    for key in ("psi_some_us", "psi_full_us", "swapin", "swapout", "allocstall", "compact_fail", "oom",
                "alsa_polls", "alsa_xruns", "alsa_suspends", "alsa_commit_errors", "vk_alloc_calls", "vk_alloc_fail"):
        if key in a and 0<=a[key]<=b[key]:
            result[key] = b[key]-a[key]
    # Active deltas exclude startup. The device counters also expose
    # underruns and failures that occurred before the first active sample.
    for key in ("alsa_xruns", "alsa_suspends", "alsa_commit_errors", "vk_alloc_fail"):
        if key in b and b[key]>=0:
            result[key+"_total"] = b[key]
    if b["ddr_cycles"]>a["ddr_cycles"]>=0:
        for key in ("ddr_read", "ddr_write"):
            if b[key]>a[key]>=0:
                result[key+"_mib_s"] = (b[key]-a[key])*1e6/(b["time"]-a["time"])/(1<<20)
    return result


def route(path):
    request = path / "request"
    fields = request.read_text().split() if request.is_file() else []
    return {"1": "tower", "3": "valley", "4": "city"}.get(fields[-1] if fields else "")


def default_warmup(path):
    if path.is_dir():
        return 15 if route(path)=="tower" else 10
    return 5


def qa(path, warmup, detail=0, segment=None):
    rows = frames(path)
    active = gameplay(rows, warmup, segment)
    if any(r["sample"]>=0 for r in active):
        raise ValueError("Frozen diagnostic run. Use --matrix")
    times = intervals(active, "complete")
    summary = timing(times)
    log = (path/"logs/start.log").read_text(encoding="utf8", errors="replace")
    phases = {}
    for name in (*SPANS, *TIMERS, *COUNTERS):
        v = [r[name] for r in active if r.get(name, -1)>=0]
        if v:
            phases[name] = distribution(v)
    events = list(records(path/"flips.csv"))
    flips = drm(events, active, "QA drm monotonic=1" in log)
    slow = sorted(zip(times, active[1:]), key=lambda t: -t[0])[:detail]
    config = [s for s in log.splitlines() if s.startswith(("QA scene=", "QA formats", "QA slots=", "QA options=", "QA maxFpsInv=", "QA limit="))]
    native = "QA scene=640x480 depth=640x480 output=640x480 diffuse=640x480 normal=640x480 index=0 aa=0 preset=0 far=12000."
    scenes = [s for s in config if s.startswith("QA scene=")]
    formats = [s for s in config if s.startswith("QA formats ")]
    connectors = set(re.findall(r"RGDS connector (\d+) CRTC", log))
    saved = re.search(r"QA frames=(\d+) flips=(\d+) shots=\d+ saved=1", log)
    options = set()
    for entry in re.findall(r"^QA options=(.+)$", log, re.M):
        options.update(entry.split(","))
    diagnostic = {"pixels", "audit", "menus", "mirror", "scan", "lit", "ui", "gestures", "shared_rng", "source_mip", "extra_vertices", "inspect"}
    expected = []
    if (path/"input.txt").is_file():
        expected = [line.split()[1].split(":")[0] for line in (path/"input.txt").read_text().splitlines() if line.strip()]
    actions = re.findall(r"^RGDS replay (\w+)$", log, re.M)
    simulated_ms = active[-1]["game_ms"]-active[0]["game_ms"]
    submitted = timing(intervals(active, "submitted"))
    pending = outstanding(rows, active)
    slots = re.search(r"^QA slots=([23]) ", log, re.M)
    checks = {"duration": min(summary["seconds"], submitted["seconds"], simulated_ms/1000)>=60,
              "queue": bool(slots and pending["max"]<=int(slots[1])),
              "clock_order": all(0<r["input"]<=r["started"]<=r["submitted"]<=r["wait_start"]<=r["complete"]
                                 for r in active),
              "replay": bool(expected) and actions==expected,
              "warmup": warmup>=default_warmup(path),
              "gameplay": segment is None and "QA point " not in log and all(r["mode"]=="base" and r["round"]==-1 for r in active),
              "continuous": all(x==1 for x in intervals(active, "id")) and min(intervals(active, "game_ms"))>0,
              "native": bool(scenes and formats) and all(s.startswith(native) and "sampler=nearest" in s for s in scenes)
                        and all("Depth32F" in s and "shaders=" in s for s in formats),
              "benchmark": not any(r.get("rgba_crc", 0) for r in active) and "QA PRIME mirror" not in log
                           and not options.intersection(diagnostic) and not any(k.startswith("check_") for k in options),
              "timestamps": " gpu=1 segments=0 " in log and all(r["gpu"]>0 for r in active),
              "uncapped": "step=0 pose=0 mode=base uncapped=1" in log and "QA maxFpsInv=0 " in log
                          and "QA limit=" not in log,
              "dual": len(connectors)==2 and "RGDS touch " in log and "assistant resources unavailable" not in log
                      and any(r["assistant"]>0 for r in active) and any(r["bottom"]>0 for r in active),
              "flip": bool(flips) and " flip=1 " in log and "QA page flip error" not in log and "match=0" not in log
                      and abs(flips["seconds"]-summary["seconds"])<0.1 and "poll_flip" in flips,
              "clean_exit": "Gothic2Notr status=0" in log and "RESTORED panfrost" in log
                            and bool(saved) and int(saved.group(1))==len(rows) and int(saved.group(2))==len(events)}
    # The 20 ms targets are diagnostic. Only completion intervals decide
    # the timing gate. CPU and GPU work can overlap across different frames.
    gaps = {k: max(0, phases[k]["p95"]-20_000) for k in ("critical", "gpu") if k in phases}
    return {"name": path.name, "route": route(path), "warmup": warmup, "phase_p95_gap_us": gaps,
            "config": config, "states": dict(Counter(r["state"] for r in rows)),
            "complete": summary, "submission": submitted, "flip": flips,
            "completion_path": completion_path(active),
            "simulation_ms": simulated_ms, "gpu_activity": gpu_activity(active, log), "outstanding": pending,
            "prime_frames": sum(r.get("prime", -1)>=0 for r in active), "active_frames": len(active),
            "phases": phases, "critical_over": sum(r["critical"]>BUDGET for r in active),
            "scanout": scanout(active), "sensors": sensors(path, active), "checks": checks, "eligible": all(checks.values()),
            "slowest": [{"interval": t, **r} for t, r in slow]}


def settings(path):
    data = dict(line.split("=", 1) for line in (path/"options").read_text().splitlines() if line)
    opts = set(filter(None, data.pop("RGDS_QA_OPT", "").split(",")))
    for key in opts:
        data[f"opt.{key}"] = "1"
    for line in (path/"inputs.sha256").read_text().splitlines():
        value, key = line.split()
        data[key] = value
    for name in ("input.txt", "Gothic.ini"):
        if (path/name).is_file():
            data[name] = hashlib.sha256((path/name).read_bytes()).hexdigest()
    return data


def single_change(base, repeat, candidate):
    """Identify a single runtime option, queue depth or binary change."""
    a, b, c = map(settings, (base, repeat, candidate))
    if a!=b:
        raise ValueError("Repeat settings or binary differ from the baseline")
    changed = {k for k in a.keys() | c.keys() if a.get(k)!=c.get(k)}
    if len(changed)!=1:
        raise ValueError(f"Expected one change, found {sorted(changed)}")
    key = changed.pop()
    if key not in ("Gothic2Notr-qa", "RGDS_QA_SLOTS") and not key.startswith("opt."):
        raise ValueError(f"Unexpected setting change {key}")
    return key, a.get(key), c.get(key)


def effect(paths, phase, quantile):
    """Compare independent baseline, repeat and candidate replay triples."""
    if len(paths)<9 or len(paths)%3 or len({p.resolve() for p in paths})!=len(paths):
        raise ValueError("Supply at least three distinct baseline/repeat/candidate triples")
    if len({route(p) for p in paths})!=1:
        raise ValueError("Compare trials of the same route")
    if any(settings(p)!=settings(paths[0]) for p in paths[3::3]):
        raise ValueError("Mixed baselines across trials")
    changes = set()
    trials = []
    traces = set()
    rebuild_times = None
    for i in range(0, len(paths), 3):
        base, repeat, candidate = paths[i:i+3]
        changes.add(single_change(base, repeat, candidate))
        if len(changes)!=1:
            raise ValueError("Different changes in the same comparison")
        pairs = [pair(base, p) for p in (repeat, candidate)]
        if not all(p["matched"] for p in pairs):
            raise ValueError(f"Replay mismatch against {base}. Inspect with --pair")

        def value(p):
            nonlocal rebuild_times
            digest = hashlib.sha256((p/"frames.csv").read_bytes()).digest()
            if digest in traces:
                raise ValueError("Duplicate trace")
            traces.add(digest)
            active = gameplay(frames(p), default_warmup(p))
            if phase=="poll_flip":
                log = (p/"logs/start.log").read_text(encoding="utf8", errors="replace")
                flip = drm(list(records(p/"flips.csv")), active, "QA drm monotonic=1" in log)
                if "poll_flip" not in flip:
                    raise ValueError(f"No monotonic DRM events in {p}")
                return flip["poll_flip"][quantile]
            if phase=="rebuild_opaque":
                # Only the third recording worker runs conditionally. Require
                # identical rebuild times in both controls and every trial.
                changeset = [r for r in active if not r["hit"] and r["rebuilt"]>0]
                times = [r["game_ms"] for r in changeset]
                if rebuild_times is not None and times!=rebuild_times:
                    raise ValueError(f"Index rebuilds occurred at different times in {p}")
                rebuild_times = times
                values = [r["opaque"] for r in changeset]
            else:
                values = intervals(active, "complete") if phase=="interval" else [r[phase] for r in active]
            if not values or min(values)<0 or phase=="gpu" and min(values)==0:
                raise ValueError(f"No complete {phase} series in {p}")
            return distribution(values)[quantile]

        a, b, c = map(value, (base, repeat, candidate))
        trials.append({"runs": [base.name, repeat.name, candidate.name], "values_us": [a, b, c],
                       "noise_us": abs(a-b), "saving_us": (a+b)/2-c})
    noise = median(t["noise_us"] for t in trials)
    saving = median(t["saving_us"] for t in trials)
    wins = sum(t["saving_us"]>0 for t in trials)
    return {"change": changes.pop(), "phase": phase, "statistic": quantile, "trials": trials,
            **({"frames_per_run": len(rebuild_times)} if rebuild_times is not None else {}),
            "wins": wins, "noise_us": noise, "saving_us": saving,
            "consistent": wins==len(trials) and saving>noise}


def suite(paths, *, quick=False):
    """Validate each native run independently, with identical binary, options and route inputs."""
    if __package__:
        from .qa45 import CITY, MOTION, ROUTES
    else:
        from qa45 import CITY, MOTION, ROUTES
    rounds = 1 if quick else 3
    total = rounds*len(ROUTES)
    if len(paths)!=total or len({p.resolve() for p in paths})!=total:
        raise ValueError(f"Expected {total} distinct QA directories")
    seen = Counter()
    builds, configs, runs = set(), set(), []
    routes = defaultdict(set)
    for path in paths:
        name = route(path)
        if not name:
            raise ValueError(f"No route metadata for {path}")
        seen[name] += 1
        if (path/"input.txt").read_text().splitlines()!=(CITY if name=="city" else MOTION).splitlines():
            raise ValueError(f"Unexpected {name} replay in {path}")
        files = {k: v for v, k in (line.split() for line in (path/"inputs.sha256").read_text().splitlines())}
        builds.add((files.pop("Gothic2Notr-qa"), files.pop("Gothic2.sh")))
        if set(files)!={f"save_slot_{ROUTES[name]}.sav"}:
            raise ValueError(f"Save slot and route disagree in {path}")
        configs.add(((path/"options").read_bytes(), (path/"Gothic.ini").read_bytes()))
        routes[name].add((tuple(sorted(files.items())), (path/"input.txt").read_bytes()))
        runs.append(qa(path, default_warmup(path)))
    if seen!=Counter(dict.fromkeys(ROUTES, rounds)):
        raise ValueError(f"Expected {rounds} run(s) per route")
    if len(builds)!=1 or len(configs)!=1 or any(len(v)!=1 for v in routes.values()):
        raise ValueError("Mixed executables, settings, saves or route inputs")
    if len({hashlib.sha256((p/"frames.csv").read_bytes()).digest() for p in paths})!=total:
        raise ValueError("Duplicate trace")
    return runs


def matrix_pixels(path, rows):
    """Compare corresponding frozen images from the first measured rotation."""
    files = {}
    for r in rows:
        if r["round"]!=0 or r["sample"]!=9 or "id" not in r:
            continue
        image = path/f"frame-{r['id']}.rgba"
        if r.get("capture") or "capture" not in r and image.exists():
            files[r["mode"]] = image
    if not files:
        return {}
    if not {"base", "repeat"} <= files.keys() or any(f.stat().st_size!=640*480*4 for f in files.values()):
        raise ValueError("Incomplete frozen captures")
    reference = files.pop("base").read_bytes()
    diffs = {}
    for mode, path in files.items():
        image = path.read_bytes()
        diffs[mode] = 0 if image==reference else sum(a!=b for a, b in zip(memoryview(reference).cast("I"),
                                                                           memoryview(image).cast("I")))
    if diffs["repeat"]:
        raise ValueError("Frozen reference and repeat screenshots differ")
    return diffs


def matrix(path):
    """Use within-block medians after the queue drains, then pair within each rotation."""
    rows = frames(path)
    rotations = [r for r in rows if r.get("sample", -1)>=0]
    modes = [r["mode"] for r in rotations if r["round"]==-2 and r["sample"]==0]
    if not modes or len(set(modes))!=len(modes):
        raise ValueError("Missing warmup or duplicate variants")
    order = [(r-2, modes[(r+j)%len(modes)], k)
             for r in range(18) for j in range(len(modes)) for k in range(10)]
    if [(r["round"], r["mode"], r["sample"]) for r in rotations]!=order:
        raise ValueError("Expected two warmups and 16 rotated blocks")
    view = {tuple(r[k] for k in ("game_ms", "x", "y", "z", "yaw", "visible", "meshlets"))
            for r in rotations if r["mode"] not in ("empty", "logic", "lod")}
    if len(view)!=1:
        raise ValueError("Camera, game clock or visible set counts changed")
    rounds = defaultdict(lambda: defaultdict(list))
    for a, r in zip(rows, rows[1:]):
        if r["round"]>=0 and r["sample"]>=0:
            rounds[r["round"]][r["mode"]].append({**r, "interval": r["complete"]-a["complete"]})
    if set(rounds)!=set(range(16)):
        raise ValueError("Expected 16 complete rotations")
    fields = ("interval", "critical", "gpu", "gpu_geometry", "gpu_light", "gpu_post",
              "gpu_copy", "batches", "triangles", "readback", "display")
    baseline = defaultdict(list)
    savings = defaultdict(lambda: defaultdict(list))
    expected = {"base", "repeat", "logic", "empty", "simple", "noactors", "nostatic", "noread", "nodisplay"}
    log = path/"logs/start.log"
    if log.exists():
        match = re.search(r"^QA variants=(.+)$", log.read_text(encoding="utf8", errors="replace"), re.M)
        if match:
            expected = set(match.group(1).split(","))
            if not {"base", "repeat"}<=expected or expected!=set(rounds[0]):
                raise ValueError("Missing expected variants or repeat baseline")
    for groups in rounds.values():
        if not expected.issubset(groups) or set(groups)!=set(rounds[0]) or any([r["sample"] for r in g]!=list(range(10)) for g in groups.values()):
            raise ValueError("Incomplete variant block")
        for field in fields:
            paired = {}
            for mode, g in groups.items():
                values = [r[field] for r in g[3:] if r[field]>=0]
                if len(values)==7:
                    paired[mode] = median(values)
            if "base" not in paired:
                continue
            base = paired.pop("base")
            baseline[field].append(base)
            for mode, v in paired.items():
                savings[mode][field].append(base-v)
    return {"name": path.name, "warmup_rounds": 2, "rounds": len(rounds), "different_pixels": matrix_pixels(path, rotations),
            "baseline": {k: median(v) for k, v in baseline.items()},
            "noise": {k: median(map(abs, v)) for k, v in savings["repeat"].items()},
            "saving": {mode: {k: median(v) for k, v in fields.items()} for mode, fields in savings.items()},
            "wins": {mode: {k: sum(x>0 for x in v) for k, v in fields.items()} for mode, fields in savings.items()}}


def show(result):
    print(result["name"])
    capped = next((rate for rate in (45, 60) if any(s.startswith(f"QA limit={rate} ")
                                                   for s in result.get("config", ()))), None)
    if capped:
        print(f"{capped} FPS pacing diagnostic, excluded from uncapped qualification")
    if result.get("scanout"):
        print("Direct writes", result["scanout"])
    if "baseline" in result:
        print("Within-round median savings in us or counts")
        print("base", result["baseline"])
        for mode, values in result["saving"].items():
            print(mode, values)
        if result.get("different_pixels"):
            print("Changed RGBA pixels", result["different_pixels"])
        return
    for name in ("complete", "submission", "flip"):
        d = result.get(name)
        if d:
            print(f"{name:11} {d['n']} intervals  {d['seconds']:.2f} s  FPS {d['fps']:.2f}  1% low {d['low']:.2f}"
                  f"  p50 {d['p50']/1000:.2f}  p95 {d['p95']/1000:.2f}  p99 {d['p99']/1000:.2f}"
                  f"  max {d['max']/1000:.2f} ms")
            print(f"  >22.22 ms {d['over']}  longest run {d['longest']}  >33.33 ms {d['over33']}"
                  f"  >35 ms {d['over35']}")
            print(f"  Gaps in ms  mean {d['mean_gap_us']/1000:.3f}  p99 {d['gap_us']/1000:.3f}"
                  f"  slowest 1% mean {d['low_gap_us']/1000:.3f}")
            if name=="flip":
                print(f"  {d['repeats']} repeated refreshes of {d['refreshes']}, {d['skipped']} unflipped frames")
                if capped and "cadence_112" in d:
                    cadence = d["cadence_112"]
                    print(f"  1,1,2 cadence in {cadence['matched']}/{cadence['windows']} three-interval windows")
                if "poll_flip" in d:
                    lat = d["poll_flip"]
                    print(f"  Poll to flip p50 {lat['p50']/1000:.3f} ms  p95 {lat['p95']/1000:.3f} ms")
    path = result.get("completion_path", {})
    if path.get("tail_matched"):
        t = path["tail_mean_us"]
        print(f"Slowest 1% matched waits {path['tail_matched']}/{path['tail_frames']}  mean ms",
              "  ".join(f"{k} {t[k]/1000:.3f}" for k in ("between", "critical", "presenter", "wait", "output")))
    if "outstanding" in result:
        pending = result["outstanding"]
        print(f"Submitted, awaiting completion  mean {pending['mean']:.2f}  max {pending['max']}")
    print(f"{'ms or count':16} {'mean':>10} {'p50':>10} {'p95':>10} {'p99':>10}")
    for name, d in result["phases"].items():
        scale = 1 if name in COUNTERS else 1000
        print(f"{name:16}"+"".join(f"{d[k]/scale:10.3f}" for k in ("mean", "p50", "p95", "p99")))
    critical = result["phases"]["critical"]
    print(f"Start to submit over budget {result['critical_over']} / {critical['n']}")
    for r in result["slowest"]:
        keys = ("seconds", "id", "game_ms", "interval", "logic", "animation", "encode", "submit", "wait", "readback", "gpu")
        print(" ".join(f"{k}={r[k]}" for k in keys if k in r))
    if result["eligible"]:
        print("Native 45 single run", "PASS" if result["complete"]["meets_timing"] else "FAIL")
    else:
        failed = [k for k, v in result.get("checks", {}).items() if not v]
        if capped and "uncapped" in failed:
            failed.remove("uncapped")
        if failed:
            print("Unmet checks", ", ".join(failed))
        elif not capped:
            print("Diagnostic only")


def summarize(path, warmup, detail=0):
    show(qa(path, warmup, detail) if path.is_dir() else legacy(path, warmup, detail))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", nargs="+", type=Path)
    parser.add_argument("--warmup", type=float, help="Seconds to skip (legacy 5, tower 15, other QA 10)")
    parser.add_argument("--effect", choices=("interval", "poll_flip", "rebuild_opaque", *SPANS, *TIMERS),
                        help="Compare 3 or more fixed-step triples in baseline, repeat, candidate order")
    parser.add_argument("--stat", choices=("p50", "p95", "p99", "mean", "max"))
    parser.add_argument("--pair", action="store_true", help="Check a matched pair of fixed-step runs with screenshots")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--suite", action="store_const", const="suite", dest="suite", help="Test three runs of each route")
    group.add_argument("--quick", action="store_const", const="quick", dest="suite", help="Check one run per route")
    parser.add_argument("--slowest", type=int, default=0, help="Show the N slowest frame intervals in microseconds")
    parser.add_argument("--segment", type=int, help="Select a single gameplay segment, starting at 1")
    parser.add_argument("--matrix", action="store_true")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    if args.slowest<0 or (args.warmup is not None and (not math.isfinite(args.warmup) or args.warmup<0)):
        parser.error("--warmup and --slowest must be nonnegative")
    if args.effect:
        if args.pair or args.matrix or args.suite or args.segment or args.slowest or args.warmup is not None:
            parser.error("--effect uses fixed replay warmups and the entire play segment")
        try:
            result = effect(args.trace, args.effect, args.stat or "p95")
        except (ValueError, OSError, KeyError) as e:
            parser.error(str(e))
        print(json.dumps(result, indent=2))
        raise SystemExit(0 if result["consistent"] else 1)
    if args.stat:
        parser.error("--stat requires --effect")
    if args.pair:
        if len(args.trace)!=2 or args.matrix or args.suite or args.segment or args.slowest or args.warmup is not None:
            parser.error("--pair expects two QA directories and optional --json")
        try:
            result = pair(*args.trace)
        except (ValueError, OSError, KeyError) as e:
            parser.error(str(e))
        print(json.dumps(result, indent=2))
        raise SystemExit(0 if result["matched"] else 1)
    if args.suite:
        if args.matrix or args.warmup is not None or args.segment or args.slowest:
            parser.error(f"--{args.suite} uses fixed warmups and the entire play segment")
        try:
            runs = suite(args.trace, quick=args.suite=="quick")
        except (ValueError, OSError, KeyError) as e:
            parser.error(str(e))
        passed = all(r["eligible"] and r["complete"]["meets_timing"] for r in runs)
        if args.json:
            print(json.dumps({"test": args.suite, "passed": passed, "runs": runs}, indent=2))
        else:
            for r in runs:
                t = r["complete"]
                print(f"{r['route']:7} {r['name']}  {t['fps']:.2f} FPS  low {t['low']:.2f}"
                      f"  P99 {t['p99']/1000:.3f} ms  gap {t['gap_us']/1000:.3f} ms"
                      f"  max {t['max']/1000:.3f} ms  >22.22 ms {t['over']}  >33.33 ms {t['over33']}"
                      f"  longest {t['longest']}  eligible {r['eligible']}")
                print("  P95 above 20 ms", "  ".join(f"{k} {v/1000:.3f} ms" for k, v in r["phase_p95_gap_us"].items()))
                if r["flip"]:
                    flip = r["flip"]
                    print(f"  Submit {r['submission']['fps']:.2f} FPS  flip {flip['fps']:.2f} FPS"
                          f"  repeated {flip['repeats']}  unflipped {flip['skipped']}")
                if not r["eligible"]:
                    print("  Failed checks", ", ".join(k for k, v in r["checks"].items() if not v))
            print("Native 45", args.suite, "PASS" if passed else "FAIL")
        raise SystemExit(0 if passed else 1)
    results = []
    for path in args.trace:
        warmup = default_warmup(path) if args.warmup is None else args.warmup
        try:
            if args.matrix:
                result = matrix(path)
            elif path.is_dir():
                result = qa(path, warmup, args.slowest, args.segment)
            else:
                result = legacy(path, warmup, args.slowest)
        except (ValueError, OSError, KeyError) as e:
            parser.error(f"{path} {e}")
        results.append(result)
        if not args.json:
            show(result)
    if args.json:
        print(json.dumps(results, indent=2))


if __name__ == "__main__":
    main()
