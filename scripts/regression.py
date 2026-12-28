#!/usr/bin/env python3
"""Frame-level regression capture/compare for the TGB Dual host build.

Commands:
  capture [-o DIR] [--frames N] [--system gb|gbc|sgb|auto]
          [--raw-dir DIR --raw-frames LIST] ROM...
  compare REF MANIFEST
  run [--update] [--raw-frames LIST] [CASE...]

`make test` builds the regression binary and runs the whole suite.
Use `run --update` to refresh baselines after a known-good change.

Suite file (tests/regression/suite.tsv), tab-separated:
  <name> <system: gb|gbc> <frames> <rom path>
ROM paths are relative to $TGB_ROM_ROOT (default ~/roms); missing ROMs are
skipped. Each case runs in its own process and empty directory, with no input,
no save SRAM, no boot ROM and a pinned RTC.
"""

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_HOST = ROOT / "tgbdual_regress_host"
DEFAULT_SUITE = ROOT / "tests" / "regression" / "suite.tsv"
DEFAULT_BASELINES = ROOT / "tests" / "regression" / "baselines"
DEFAULT_CONFIG = "scaling=fit filter=off palette=0 sram=none input=none"
FORMAT_LINE = "# tgbdual-regression v4"
FRAME_RE = re.compile(r"^(\d+)((?:\s+\S+)*)$")
TOKEN_RE = re.compile(r"^([A-Za-z0-9_.-]+)=([^\s]+)$")
MAX_PARALLEL_GAMES = 8


def expand_path(path):
    return Path(os.path.expandvars(os.path.expanduser(str(path))))


def sha256_file(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def sanitize_name(stem):
    name = re.sub(r"[^A-Za-z0-9._-]+", "_", stem).strip("_")
    return name or "rom"


def detect_system(rom):
    with open(rom, "rb") as f:
        f.seek(0x143)
        b = f.read(1)
    return "gbc" if b and (b[0] & 0x80) else "gb"


def run_capture(host, case_name, system, frames, rom, out_path, config,
                raw_dir=None, raw_frames=None, timeout=300):
    out_path = Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.unlink(missing_ok=True)  # never compare a previous run's output
    env = os.environ.copy()
    for key in ("HOST_ROM", "HOST_SYSTEM",
                "HOST_REGRESS_RAW_DIR", "HOST_REGRESS_RAW_FRAMES"):
        env.pop(key, None)
    env.update({
        "TZ": "UTC",
        "HOST_REGRESS_OUT": str(out_path.resolve()),
        "HOST_REGRESS_FRAMES": str(frames),
        "HOST_REGRESS_CASE": case_name,
        "HOST_REGRESS_SYSTEM": system,
        "HOST_REGRESS_ROM_SHA": sha256_file(rom),
        "HOST_REGRESS_CONFIG": config,
    })
    if raw_dir and raw_frames:
        raw_dir = Path(raw_dir)
        raw_dir.mkdir(parents=True, exist_ok=True)
        env["HOST_REGRESS_RAW_DIR"] = str(raw_dir.resolve())
        env["HOST_REGRESS_RAW_FRAMES"] = raw_frames

    cmd = [str(Path(host).resolve())]
    if system and system != "auto":
        cmd += ["--system", system]
    cmd.append(str(rom))

    rundir_prefix = f"tgb-reg-{sanitize_name(case_name)}-"
    with tempfile.TemporaryDirectory(prefix=rundir_prefix) as rundir:
        try:
            proc = subprocess.run(
                cmd, cwd=rundir, env=env, text=True,
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            raise RuntimeError(
                f"{case_name}: timed out after {timeout}s "
                f"(did the emulator reach {frames} frames?)"
            )
    if proc.returncode != 0 or not out_path.exists():
        tail = "\n".join(proc.stdout.splitlines()[-20:])
        raise RuntimeError(
            f"{case_name}: capture failed (exit {proc.returncode})\n{tail}"
        )
    return out_path


def parse_manifest(path):
    """Return (headers, frames), with every frame expanded to all channels.

    A frame line only lists the channels that changed since the previous one.
    """
    path = Path(path)
    headers = {}
    frames = {}
    previous = {}
    last_idx = -1
    fmt_ok = False
    with open(path, "r", encoding="utf-8") as f:
        for lineno, line in enumerate(f, 1):
            line = line.rstrip("\n")
            if line == FORMAT_LINE:
                fmt_ok = True
                continue
            if line.startswith("#") or not line.strip():
                continue
            m = FRAME_RE.match(line)
            if m:
                idx = int(m.group(1))
                if idx <= last_idx:
                    raise ValueError(
                        f"{path}:{lineno}: frame {idx} is out of order"
                    )
                fields = {}
                for token in m.group(2).split():
                    tm = TOKEN_RE.match(token)
                    if not tm:
                        raise ValueError(
                            f"{path}:{lineno}: malformed frame field: {token}"
                        )
                    key, val = tm.groups()
                    if key in fields:
                        raise ValueError(
                            f"{path}:{lineno}: duplicate frame field: {key}"
                        )
                    fields[key] = val
                if not frames and not fields:
                    raise ValueError(
                        f"{path}:{lineno}: first frame has no fields"
                    )
                unknown = sorted(set(fields) - set(previous)) if frames else []
                if unknown:
                    raise ValueError(
                        f"{path}:{lineno}: field(s) missing from the first "
                        f"frame: {', '.join(unknown)}"
                    )
                previous = {**previous, **fields}
                frames[idx] = previous
                last_idx = idx
                continue
            if ":" in line:
                key, _, val = line.partition(":")
                headers[key.strip()] = val.strip()
                continue
            raise ValueError(f"{path}:{lineno}: malformed manifest line: {line}")
    if not fmt_ok:
        raise ValueError(f"{path}: missing '{FORMAT_LINE}' marker")
    return headers, frames


def is_digest(value):
    return re.fullmatch(r"[0-9a-f]{8}", value) is not None


def compare_manifests(ref_path, cur_path):
    rh, rf = parse_manifest(ref_path)
    ch, cf = parse_manifest(cur_path)

    errors = []
    for key in ("system", "rom_sha256", "frames", "config"):
        if rh.get(key) != ch.get(key):
            errors.append(
                f"header mismatch '{key}': reference={rh.get(key)!r} "
                f"current={ch.get(key)!r}"
            )
    if errors:
        return False, errors

    expected = sorted(rf.keys())
    actual = sorted(cf.keys())
    if expected != actual:
        missing = sorted(set(expected) - set(actual))
        extra = sorted(set(actual) - set(expected))
        if missing:
            errors.append(f"missing frames: {missing[:10]}"
                          + (" ..." if len(missing) > 10 else ""))
        if extra:
            errors.append(f"unexpected frames: {extra[:10]}"
                          + (" ..." if len(extra) > 10 else ""))
        return False, errors

    # parse_manifest gives every frame the same channels as the first one.
    ref_channels = list(next(iter(rf.values()), {}))
    cur_channels = list(next(iter(cf.values()), {}))
    if set(ref_channels) != set(cur_channels):
        missing = sorted(set(ref_channels) - set(cur_channels))
        extra = sorted(set(cur_channels) - set(ref_channels))
        if missing:
            errors.append("missing channels: " + ", ".join(missing))
        if extra:
            errors.append("extra channels: " + ", ".join(extra))
        return False, errors

    diffs = {}
    for name in ref_channels:
        differing = [i for i in expected if rf[i][name] != cf[i][name]]
        if differing:
            diffs[name] = differing
    if not diffs:
        return True, [f"{len(expected)} frames match"]

    idx = min(differing[0] for differing in diffs.values())
    bad = [name for name, differing in diffs.items() if differing[0] == idx]
    same_count = len(ref_channels) - len(bad)
    lines = [
        f"first difference at frame {idx}: {', '.join(bad)} differ"
        + (f" ({same_count} other channel(s) match)" if same_count else "")
    ]
    for name, differing in diffs.items():
        first, last = differing[0], differing[-1]
        rv, cv = rf[first][name], cf[first][name]
        detail = f"  {name}: "
        if not is_digest(rv) and not is_digest(cv):
            detail += f"reference={rv} current={cv} "
        detail += f"({len(differing)} frame(s) differ, first={first}, last={last})"
        lines.append(detail)
    return False, lines


def parse_suite(path, rom_root):
    cases = []
    rom_root = expand_path(rom_root)
    path = Path(path)
    if not path.exists():
        raise FileNotFoundError(f"suite file not found: {path}")
    with open(path, "r", encoding="utf-8") as f:
        for lineno, raw in enumerate(f, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if "\t" in raw:
                parts = [p.strip() for p in raw.rstrip("\n").split("\t", 3)]
            else:
                parts = raw.strip().split(None, 3)
            if len(parts) != 4:
                raise ValueError(
                    f"{path}:{lineno}: expected 4 fields "
                    f"(name, system, frames, rom), got {len(parts)}"
                )
            name, system, frames_s, rom_s = parts
            system = system.lower()
            if system not in ("gb", "gbc", "sgb"):
                raise ValueError(f"{path}:{lineno}: bad system '{system}'")
            try:
                frames = int(frames_s)
            except ValueError:
                raise ValueError(f"{path}:{lineno}: bad frames '{frames_s}'")
            if frames <= 0:
                raise ValueError(f"{path}:{lineno}: frames must be > 0")

            cases.append({
                "name": name,
                "system": system,
                "frames": frames,
                "rom": rom_root / expand_path(rom_s),
            })
    return cases


def cmd_capture(args):
    host = Path(os.path.expanduser(args.host))
    if not host.exists():
        sys.exit(f"regression: host binary not found: {host} (run 'make host HOST_REGRESS=1')")
    outdir = Path(args.outdir)
    outdir.mkdir(parents=True, exist_ok=True)
    config = args.config
    rc = 0
    jobs = []
    for rom_s in args.roms:
        rom = expand_path(rom_s)
        if not rom.exists():
            print(f"regression: no such ROM: {rom}", file=sys.stderr)
            rc = 1
            continue
        name = sanitize_name(rom.stem)
        system = args.system
        if system == "auto":
            system = detect_system(rom)
        raw_dir = Path(args.raw_dir) / name if args.raw_dir else None
        out = outdir / f"{name}.txt"
        jobs.append((name, system, rom, raw_dir, out))

    def capture_one(job):
        name, system, rom, raw_dir, out = job
        try:
            run_capture(
                host, name, system, args.frames, rom, out, config,
                raw_dir=raw_dir, raw_frames=args.raw_frames,
                timeout=args.timeout,
            )
        except RuntimeError as e:
            return False, f"regression: {e}"
        return True, f"{out}: captured {args.frames} frames ({system})"

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for ok, message in pool.map(capture_one, jobs):
            print(message, file=sys.stdout if ok else sys.stderr)
            if not ok:
                rc = 1
    return rc


def cmd_compare(args):
    try:
        ok, lines = compare_manifests(args.ref, args.current)
    except (OSError, ValueError) as e:
        print(f"regression: {e}", file=sys.stderr)
        return 2
    print(f"A={args.ref}")
    print(f"B={args.current}")
    for line in lines:
        print(line)
    return 0 if ok else 1


def cmd_run(args):
    host = Path(os.path.expanduser(args.host))
    if not host.exists():
        if args.no_build:
            print(f"regression: host binary not found: {host}", file=sys.stderr)
            return 2
        print("regression: host binary missing, building it")
        subprocess.run(["make", "-C", str(ROOT), "host",
                        "HOST_REGRESS=1"], check=True)

    cases = parse_suite(args.suite, args.rom_root)
    if args.cases:
        wanted = set(args.cases)
        cases = [c for c in cases if c["name"] in wanted]
        missing_cases = sorted(wanted - {c["name"] for c in cases})
        if missing_cases:
            print("regression: unknown case(s): " + ", ".join(missing_cases),
                  file=sys.stderr)
            return 2

    current_dir = ROOT / "build" / "regression" / "current"
    raw_base = ROOT / "build" / "regression" / "raw"
    baselines = Path(args.baselines)
    if args.update:
        baselines.mkdir(parents=True, exist_ok=True)
    current_dir.mkdir(parents=True, exist_ok=True)

    run_cases = []
    for case in cases:
        if case["rom"].exists():
            run_cases.append(case)
        else:
            print(f"SKIP {case['name']}: ROM not found: {case['rom']}")

    def run_one(case):
        name = case["name"]
        out = current_dir / f"{name}.txt"
        raw_dir = raw_base / name if args.raw_frames else None
        try:
            run_capture(
                host, name, case["system"], case["frames"], case["rom"], out,
                DEFAULT_CONFIG, raw_dir=raw_dir,
                raw_frames=args.raw_frames, timeout=args.timeout,
            )
        except RuntimeError as e:
            return False, [f"FAIL {name}: {e}"]

        base = baselines / f"{name}.txt"
        if args.update:
            shutil.copyfile(out, base)
            return True, [f"UPDATE {name}: {base}"]
        if not base.exists():
            return False, [
                f"FAIL {name}: missing baseline {base} (run 'run --update')"
            ]
        try:
            ok, lines = compare_manifests(base, out)
        except (OSError, ValueError) as e:
            return False, [f"FAIL {name}: {e}"]
        if ok:
            return True, [f"PASS {name}: {lines[0]}"]
        output = [f"FAIL {name}: {lines[0]}", *lines[1:]]
        if raw_dir:
            output.append(f"  raw current frames in {raw_dir}")
        return False, output

    failed = 0
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for ok, lines in pool.map(run_one, run_cases):
            print(*lines, sep="\n")
            failed += not ok

    if not run_cases:
        print("regression: no ROMs found for selected cases "
              "(set TGB_ROM_ROOT or --rom-root)", file=sys.stderr)
        return 2
    print(f"summary: {len(run_cases) - failed} passed, {failed} failed, "
          f"{len(cases) - len(run_cases)} skipped")
    return 1 if failed else 0


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--host", default=os.environ.get("TGB_HOST",
                                                         str(DEFAULT_HOST)),
                        help="path to tgbdual_regress_host binary")
    common.add_argument("--timeout", type=int, default=300,
                        help="per-ROM capture timeout in seconds")
    common.add_argument("--jobs", "-j", type=int, metavar="N",
                        choices=range(1, MAX_PARALLEL_GAMES + 1),
                        default=MAX_PARALLEL_GAMES,
                        help=f"concurrent games, 1-{MAX_PARALLEL_GAMES} "
                             f"(default {MAX_PARALLEL_GAMES})")

    p_cap = sub.add_parser("capture", parents=[common],
                           help="capture frame manifests for ROMs")
    p_cap.add_argument("-o", "--outdir", required=True)
    p_cap.add_argument("--frames", type=int, default=300)
    p_cap.add_argument("--system", choices=("gb", "gbc", "sgb", "auto"),
                       default="auto")
    p_cap.add_argument("--config", default=DEFAULT_CONFIG)
    p_cap.add_argument("--raw-dir", default=None)
    p_cap.add_argument("--raw-frames", default=None,
                       help="'all' or comma-separated frame indices")
    p_cap.add_argument("roms", nargs="+")
    p_cap.set_defaults(func=cmd_capture)

    p_cmp = sub.add_parser("compare", help="compare two frame manifests")
    p_cmp.add_argument("ref")
    p_cmp.add_argument("current")
    p_cmp.set_defaults(func=cmd_compare)

    p_run = sub.add_parser("run", parents=[common],
                           help="run suite against baselines")
    p_run.add_argument("--suite", default=str(DEFAULT_SUITE))
    p_run.add_argument("--baselines", default=str(DEFAULT_BASELINES))
    p_run.add_argument("--rom-root",
                       default=os.environ.get("TGB_ROM_ROOT",
                                              os.environ.get("ROM_ROOT",
                                                             "~/roms")))
    p_run.add_argument("--update", action="store_true",
                       help="write current captures as baselines")
    p_run.add_argument("--raw-frames", default=None,
                       help="dump raw current frames for these indices")
    p_run.add_argument("--no-build", action="store_true")
    p_run.add_argument("cases", nargs="*")
    p_run.set_defaults(func=cmd_run)

    args = parser.parse_args()
    if args.command == "capture" and bool(args.raw_dir) != bool(args.raw_frames):
        p_cap.error("--raw-dir and --raw-frames must be used together")
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
