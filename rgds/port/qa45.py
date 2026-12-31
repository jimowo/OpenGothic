"""Run isolated RG DS replays through BananaOS, preserving the installed game and its saves."""

import argparse
import hashlib
import io
import os
from pathlib import Path
import re
import subprocess
import tarfile
import time

ROOT = Path(__file__).resolve().parents[1]
LOCAL = ROOT / "build/qa45"
PORTS = "/data/roms/ports"
BASE = f"{PORTS}/gothic2/qa/native45"
ENTRY = f"{PORTS}/Gothic2QA45.sh"
IDLE = """test ! -e /run/banana/game.pid && test ! -e /run/banana/game.starting &&
test ! -e /run/banana/launch && test ! -e /run/peel-gpu && test -d /sys/module/panfrost &&
test -c /dev/dri/renderD128 && test ! -e running && test ! -e request"""
ROUTES = {"city": 4, "tower": 1, "valley": 3}
CITY = """20000 right:1200
26000 left:1500
32000 up:1800
39000 left:1200
46000 right:700
"""
MOTION = """20000 right:2900
25000 left:2600
31000 down:900
35000 right:1500
40000 up:1200
45000 left:2200
51000 right:2600
59000 left:1600
"""
MODES = tuple("""
    base logic empty simple noactors nostatic noread nodisplay merge ui trilinear lod dry nowave noblend
    noreflection nodepth noambient nosky clip stash plain shift edge swatch bilinear nearest layer rows texel watch early
""".split())
# Same option order as the single-pass city, tower and valley captures.
CANDIDATE = (
    "clip,depthcopy,async,prime,font,directories,interactive,prefetch,cull,ahead,bodies,fixedpose,"
    "partial,plain,stash,skin,balance,floatbvh,cells,pencil,layer,active,shift,watch,duet,order,"
    "palette,particles,upload,rows,speech,growth,early,sets,ondemand,quiet,roster,park,movement,"
    "catalog,stable,guard,priority,prefix,keys,localtree,vertical,borrow,posequeue,panel,trio,rest,"
    "quadland"
)
OPTIONS = frozenset("""
    active ahead async audit balance bodies borrow boxes caps catalog cells check_active check_balance check_bodies
    check_boxes check_depth check_directories check_float check_mobs check_order check_palette check_panel check_partial
    check_pose check_posequeue check_speech clip cull depthcopy depthrow directories duet early edge fixedpose fixedtree
    floatbvh font gestures growth guard inspect interactive keys layer localtree menus mirror movement ondemand order
    palette panel park partial particles passes pencil pixels plain posequeue prefetch prefix prep prime priority
    quadland quartet quiet regions rest retain roster rows scan sets shared_rng shift single skin source_mip speech stable stage
    stash trio ui upload vertical watch workers xbgr
""".split())
REQUIRES = {
    "active": ("check_active", "catalog"),
    "balance": ("catalog", "check_balance", "guard"),
    "bodies": ("check_bodies",),
    "cells": ("quadland",),
    "clip": ("watch",),
    "directories": ("check_directories",),
    "duet": ("retain", "trio", "stable"),
    "fixedpose": ("quiet", "check_pose"),
    "floatbvh": ("cells", "pencil", "check_float"),
    "growth": ("priority",),
    "interactive": ("check_mobs",),
    "order": ("roster", "check_order"),
    "palette": ("check_palette",),
    "panel": ("check_panel",),
    "partial": ("prefix", "upload", "check_partial"),
    "plain": ("early",),
    "posequeue": ("check_posequeue",),
    "prime": ("mirror",),
    "quiet": ("park", "rest"),
    "skin": ("ondemand",),
    "speech": ("check_speech",),
    "upload": ("borrow",),
}
EXCLUSIVE = (
    {"single", "duet", "quartet"}, {"retain", "stable"}, {"retain", "trio"},
    {"boxes", "localtree", "fixedtree"}, {"partial", "regions"}, {"depthcopy", "depthrow"}, {"edge", "watch"},
)
CONTROLS = {"A", "B", "up", "down", "left", "right", "save", "load", "inventory", "map", "weapon"}
GOVERNORS = "cat /sys/devices/system/cpu/cpufreq/policy0/scaling_governor /sys/class/devfreq/fde60000.gpu/governor"
CHECK = f"""cd /data/roms/ports/gothic2
sha256sum -c qa/native45/before.sha256
for s in save_slot_*.sav; do
  if [ -f "$s" ]; then grep -Fq "  $s" qa/native45/before.sha256; fi
done
test "$(cat /sys/class/drm/card0-DSI-*/enabled | grep -c '^enabled$')" = 2
test ! -d /sys/module/mali_kbase
{GOVERNORS}
if [ -s qa/native45/before.governors ]; then
  {GOVERNORS} | cmp - qa/native45/before.governors
fi
"""


def ident(name):
    if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_-]*", name):
        raise ValueError(f"Unsafe run name {name!r}")
    return name


def validate_options(value):
    flags = value.split(",") if value else []
    unknown = set(flags)-OPTIONS
    if unknown or len(flags)!=len(set(flags)):
        raise ValueError(f"Unknown or repeated QA option in {value!r}")
    if "check_boxes" in flags and not {"boxes", "localtree", "fixedtree"}.intersection(flags):
        raise ValueError("check_boxes requires boxes, localtree or fixedtree")
    if "vertical" in flags and not {"boxes", "localtree"}.intersection(flags):
        raise ValueError("vertical requires boxes or localtree")
    if "check_depth" in flags and not {"depthcopy", "depthrow"}.intersection(flags):
        raise ValueError("check_depth requires depthcopy or depthrow")
    for required, features in REQUIRES.items():
        if required not in flags:
            for key in features:
                if key in flags:
                    raise ValueError(f"{key} requires {required}")
    for group in EXCLUSIVE:
        if len(group.intersection(flags))>1:
            raise ValueError(f"Conflicting QA options {sorted(group.intersection(flags))}")


def validate_input(text):
    if not text.strip():
        raise ValueError("Empty replay")
    last = -1
    for i, line in enumerate(text.splitlines(), 1):
        action = re.fullmatch(r"([0-9]+) ([a-zA-Z]+)(?::([0-9]+))?", line)
        if not action or action[2] not in CONTROLS:
            raise ValueError(f"Invalid replay control on line {i}")
        start, hold = int(action[1]), int(action[3] or 0)
        if start<last or start+hold>0xffffffff:
            raise ValueError(f"Overlapping or invalid replay time on line {i}")
        last = start+hold


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Device:
    def __init__(self, args):
        if args.device.startswith("-"):
            raise ValueError("Expected an SSH destination")
        self.remote = args.device
        self.options = ["-i", str(args.key), "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
                        "-o", "ServerAliveInterval=10", "-o", "ServerAliveCountMax=4"]

    def ssh(self, script, binary=False, *, home=True, check=True):
        prefix = f"cd {BASE}\n" if home else ""
        data = subprocess.run(["ssh", *self.options, self.remote, "set -eu\n" + prefix + script],
                              check=check, stdout=subprocess.PIPE)
        if binary:
            return data.stdout
        return data.stdout.decode("utf-8", "replace").strip()

    def idle(self):
        self.ssh(f"{IDLE} || {{ echo 'QA or GPU busy' >&2; exit 1; }}")

    def install(self, binary):
        self.ssh(f"mkdir -p {BASE}", home=False)
        self.idle()
        print(self.ssh(f"""cd {PORTS}/gothic2
if [ ! -s qa/native45/before.sha256 ]; then
  sha256sum Gothic.ini Gothic2Notr ../Gothic2.sh qa/perf/save_slot_[134].sav >qa/native45/before.sha256
  for s in save_slot_*.sav; do
    if [ -f "$s" ]; then sha256sum "$s" >>qa/native45/before.sha256; fi
  done
fi
sha256sum -c qa/native45/before.sha256
for n in 1 3 4; do
  f=save_slot_$n.sav
  test -s qa/perf/$f
  if [ ! -f qa/native45/$f ]; then cp qa/perf/$f qa/native45/; fi
  cmp qa/perf/$f qa/native45/$f
done
cd qa/native45
if [ ! -s before.governors ]; then {GOVERNORS} >before.governors; fi
{GOVERNORS} | cmp - before.governors
if [ -f {ENTRY} ]; then cmp qa45.sh {ENTRY}; fi
if [ ! -s cache.vk ] && [ -s ../perf/cache.vk ]; then cp ../perf/cache.vk cache.vk; fi"""))
        for path, name in ((binary, "Gothic2Notr-qa"), (ROOT/"port/Gothic2.sh", "Gothic2.sh"),
                           (ROOT/"port/qa45.sh", "qa45.sh")):
            sha = digest(path)
            subprocess.run(["scp", "-O", *self.options, str(path), f"{self.remote}:{BASE}/{name}.new"],
                           check=True)
            self.ssh(f"""echo '{sha}  {name}.new' | sha256sum -c -
mv {name}.new {name}
chmod +x {name}""")
        self.ssh(f"cp qa45.sh {ENTRY}")
        print("Installed QA binary", digest(binary))

    def finish(self):
        self.idle()
        print(self.ssh(f"""if [ -f {ENTRY} ]; then cmp qa45.sh {ENTRY}; rm {ENTRY}; fi
{CHECK}"""))

    def collect(self, name):
        ident(name)
        dest = LOCAL / name
        dest.mkdir(parents=True, exist_ok=True)
        archive = self.ssh(f"""cd {name}
set -- Gothic.ini input.txt logs/start.log
for f in status request options inputs.sha256 log.txt trace.dat frames.csv sensors.csv flips.csv save_slot_0.sav frame-*.rgba; do
  if [ -f "$f" ]; then set -- "$@" "$f"; fi
done
tar -czf - "$@" """, binary=True)
        with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as tar:
            for entry in tar:
                if not entry.isfile():
                    raise ValueError(entry.name)
                tar.extract(entry, dest, filter="data")
        return dest

    def run(self, name, route, index, args):
        ident(name)
        self.idle()
        if (LOCAL / name).exists():
            raise FileExistsError(LOCAL / name)
        replay = CITY if route=="city" else MOTION
        if args.input:
            replay = args.input.read_text(encoding="utf8")
        validate_input(replay)
        options = {"RGDS_QA_MS": args.seconds*1000, "RGDS_QA_SLOTS": args.slots,
                   "RGDS_QA_FLIP": int(not args.direct and not args.headless), "RGDS_QA_MODE": args.mode,
                   "RGDS_QA_GPU": int(not args.no_gpu), "RGDS_QA_SEGMENTS": int(args.segments),
                   "RGDS_QA_SHOT_MS": args.shots, "RGDS_QA_POSE": args.pose,
                   "RGDS_SECONDS": max(240, args.seconds+150, args.pose//1000+250)}
        if args.shot_start:
            options["RGDS_QA_SHOT_START"] = args.shot_start
        if args.point:
            if not re.fullmatch("[A-Z0-9_]+", args.point):
                raise ValueError("Expected a waypoint name")
            options["RGDS_QA_POINT"] = args.point
            if args.yaw is not None:
                options["RGDS_QA_YAW"] = args.yaw
        if args.opt:
            validate_options(args.opt)
            options["RGDS_QA_OPT"] = args.opt
        if args.variants:
            options["RGDS_QA_VARIANTS"] = ",".join(args.variants)
        if args.step:
            options["RGDS_QA_STEP"] = args.step
        if args.headless:
            options["RGDS_HEADLESS"] = 1
        if args.cap60:
            options["RGDS_QA_CAP60"] = 1
        elif args.cap45:
            options["RGDS_QA_CAP45"] = 1
        elif not args.paced:
            options["RGDS_UNCAPPED"] = 1
        settings = "\n".join(f"{k}={v}" for k, v in options.items())
        print(time.strftime("%H:%M:%S"), name, "starting", flush=True)
        start = time.monotonic()
        self.ssh(f"""cmp qa45.sh {ENTRY}
mkdir {name}
sed 's/^vidResIndex=.*/vidResIndex={index}/' ../perf/Gothic.ini >{name}/Gothic.ini
grep -q '^vidResIndex={index}$' {name}/Gothic.ini
cat >{name}/input.txt <<'EOF'
{replay.rstrip()}
EOF
cat >{name}/options <<'EOF'
{settings}
EOF
{IDLE} || exit 1
echo '{name} {ROUTES[route]}' >request
set -C
echo '{ENTRY}' >/run/banana/launch""")
        while True:
            try:
                status = self.ssh(f"if [ -s {name}/status ]; then cat {name}/status; else echo waiting; fi")
            except subprocess.CalledProcessError as exc:
                # The handheld can briefly lose Wi-Fi on resume. Only retry
                # the read-only probe, never a request that launches a game.
                if exc.returncode!=255 or time.monotonic()-start>options["RGDS_SECONDS"]+60:
                    raise
                time.sleep(4)
                continue
            elapsed = time.monotonic()-start
            if status=="waiting" and elapsed>30:
                self.ssh(f"""if [ -f request ] && grep -q '^{name} ' request; then mv request {name}/not-launched; fi""")
                raise RuntimeError("BananaOS did not start QA. Return to the system shelf to refresh Ports.")
            if status not in ("started", "waiting"):
                break
            if elapsed > options["RGDS_SECONDS"]+60:
                raise TimeoutError(name)
            time.sleep(4)
        dest = self.collect(name)
        for _ in range(12):
            if self.ssh(f"if {IDLE}; then echo ok; fi")=="ok":
                break
            time.sleep(1)
        self.idle()
        (dest/"restored.txt").write_text(self.ssh(CHECK)+"\n", encoding="utf8")
        log = (dest/"logs/start.log").read_text(encoding="utf8", errors="replace")
        if status!="0" or "RESTORED panfrost" not in log or "saved=1" not in log:
            raise RuntimeError(f"{name} failed ({status})\n{log[-1000:]}")
        print(name, "finished", int(elapsed), "s", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--device", default=os.getenv("RGDS_DEVICE", "root@192.168.10.61"))
    p.add_argument("--key", type=Path, default=Path.home()/".ssh/rgds")
    p.add_argument("--install", action="store_true")
    p.add_argument("--binary", type=Path, help="Install a specific local QA build for comparisons")
    p.add_argument("--finish", action="store_true")
    p.add_argument("--collect", nargs="+")
    p.add_argument("--prefix")
    p.add_argument("--routes", nargs="+", choices=ROUTES, default=list(ROUTES))
    p.add_argument("--indices", type=int, nargs="+", choices=[0, 1, 2], default=[0])
    p.add_argument("--rounds", type=int, default=1)
    p.add_argument("--seconds", type=int, default=77)
    p.add_argument("--slots", type=int, choices=[2, 3], help="In-flight limit (default 3, or 2 with --candidate)")
    p.add_argument("--mode", choices=MODES, default="base")
    p.add_argument("--pose", type=int, default=0, help="Freeze at this simulation time in ms and run the matrix")
    p.add_argument("--step", type=int, default=0)
    p.add_argument("--variants", nargs="+", choices=MODES+("repeat",), help="Matrix subset including base and repeat")
    p.add_argument("--candidate", action="store_true", help="Use the native 45 FPS candidate options")
    p.add_argument("--opt", help="Comma-separated QA experiments, added to --candidate if present")
    p.add_argument("--shots", type=int, default=0, help="Screenshot interval in ms, buffered until shutdown")
    p.add_argument("--shot-start", type=int, default=0, help="First screenshot time in replay ms")
    p.add_argument("--input", type=Path)
    p.add_argument("--point", help="Diagnostic waypoint in the loaded world")
    p.add_argument("--yaw", type=int, help="Override waypoint direction in degrees")
    for name in ("direct", "headless", "segments", "no-gpu", "paced"):
        p.add_argument("--"+name, action="store_true")
    rates = p.add_mutually_exclusive_group()
    rates.add_argument("--cap45", action="store_true", help="Reproduce the previous 45 FPS software pacing")
    rates.add_argument("--cap60", action="store_true", help="Use the shipping 60 Hz vblank pacing")
    args = p.parse_args()
    if args.slots is None:
        args.slots = 2 if args.candidate else 3
    if args.candidate:
        args.opt = CANDIDATE+(","+args.opt if args.opt else "")
    if (args.cap45 or args.cap60) and (args.paced or args.headless or args.direct or args.step or args.pose or args.mode!="base"):
        p.error("Frame pacing requires real-time base mode with page flips and cannot be combined with --paced")
    if min(args.seconds, args.rounds)<1 or min(args.pose, args.shots, args.shot_start, args.step)<0 or args.step>100:
        p.error("Check durations, step and rounds")
    if args.yaw is not None and (not args.point or not -360<=args.yaw<=360):
        p.error("--yaw requires --point and a value between -360 and 360")
    if 0<args.step<5 or (args.pose and args.pose%(args.step or 20)):
        p.error("Step must be zero or at least 5 ms. Pose time must be a multiple of the step")
    if args.variants and (not args.pose or len(set(args.variants))!=len(args.variants)
                          or not {"base", "repeat"}.issubset(args.variants)):
        p.error("--variants requires a pose, base, repeat and no duplicates")
    if args.mode=="nodepth" or args.pose and args.mode!="base":
        p.error("Use --variants for pose diagnostics. nodepth requires frozen depth")
    if "early" in (args.variants or [args.mode]) and not {"plain","inspect"}.issubset((args.opt or "").split(",")):
        p.error("early view requires --opt plain,inspect")
    if "texel" in (args.variants or [args.mode]) and "inspect" not in (args.opt or "").split(","):
        p.error("texel requires --opt inspect")
    if args.pose and args.shots:
        p.error("Pose runs already capture each rendered variant after warmup")
    if args.headless and args.direct:
        p.error("Choose either direct scanout or headless rendering")
    if len(set(args.routes))!=len(args.routes) or len(set(args.indices))!=len(args.indices):
        p.error("Use --rounds to repeat a route or resolution")
    try:
        if args.prefix:
            ident(args.prefix)
        if args.input:
            validate_input(args.input.read_text(encoding="utf8"))
        validate_options(args.opt)
    except (ValueError, OSError) as exc:
        p.error(str(exc))
    device = Device(args)
    if args.binary and not args.install:
        p.error("--binary requires --install")
    if args.install:
        binary = args.binary or LOCAL/"Gothic2Notr-qa"
        if not binary.is_file():
            p.error(f"QA build not found at {binary}")
        device.install(binary)
    for name in args.collect or ():
        print(device.collect(name))
    if args.prefix:
        ident(args.prefix)
        for n in range(args.rounds):
            for route in args.routes:
                for index in args.indices:
                    device.run(f"{args.prefix}-{route}-{index}-{n+1}", route, index, args)
    if args.finish:
        device.finish()


if __name__ == "__main__":
    main()
