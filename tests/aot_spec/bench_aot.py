#!/usr/bin/env python3
"""AOT compile-speed and GC/allocator runtime benchmark suite for `mcj aot`.

Measures:
  1. Compile latency on CoreTest, gson, okio-kotlin, commons-lang3, junit4:
     - cold vs warm (isolated MCJ_CACHE_DIR per cold run vs reused cache)
     - -j1 vs -jN
     - -O0 / -O1 / -O2 / -O3
  2. Runtime allocation throughput, CPU time (user+sys) & peak RSS comparing
     --gc=stw (default 100M 2 MiB-aligned THP arena plus optional
     --mcj-gc-arena=<size> runs, e.g. 1G) vs --gc=none (and reference OpenJDK
     `java`) on GcAllocBench:
     - short  (millions of short-lived linked objects)
     - medium (int[64] buffers)
     - stress (~400 MB cumulative int[1024] churn with ~1 MB live ring buffer)
"""

import argparse
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from dataclasses import asdict, dataclass
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
MANIFEST_DIR = SCRIPT_DIR / "manifests"
DEFAULT_CACHE_DIR = Path.home() / ".cache" / "mcj" / "spec-tests"

sys.path.insert(0, str(SCRIPT_DIR))
import run_spec_tests as rst  # noqa: E402

COMPILE_TARGETS = ["CoreTest", "gson", "okio-kotlin", "commons-lang3", "junit4", "apksigner", "d8"]

SDK_TOOL_MAIN = {
    "apksigner": ("apksigner.jar", "com.android.apksigner.ApkSignerTool"),
    "d8": ("d8.jar", "com.android.tools.r8.D8"),
}


@dataclass
class CompileBenchResult:
    target: str
    cache_mode: str  # cold | warm
    jobs: int
    opt: int
    gc: str
    status: str
    wall_ms: float
    bin_bytes: int = 0
    stats_line: str = ""
    error: str = ""


@dataclass
class RuntimeBenchResult:
    workload: str
    iters: int
    runtime: str  # java | aot-stw | aot-stw-<arena> | aot-none
    status: str
    wall_ms: float
    peak_rss_kb: int
    allocs_per_sec: float
    checksum: str = ""
    internal_ms: str = ""
    user_s: float = 0.0
    sys_s: float = 0.0
    cpu_s: float = 0.0
    arena: str = ""
    gc_cycles: int | None = None
    gc_pause_ms: float | None = None
    gc_alloc_mb: float | None = None
    error: str = ""


def probe_mcj_flags(mcj_bin: Path) -> set[str]:
    """Detect supported flags from `mcj aot --help` so benchmarks work across versions."""
    supported = set()
    try:
        r = subprocess.run([str(mcj_bin), "aot", "--help"], capture_output=True, text=True, timeout=10)
        txt = r.stdout + "\n" + r.stderr
        for tok in ("--gc", "--jobs", "--no-obj-cache", "--max-loc-per-tu"):
            if re.search(rf"(?<!\w){re.escape(tok)}\b", txt):
                supported.add(tok)
        if re.search(r"(^|\s)-j(\s|,|<|\[)", txt):
            supported.add("-j")
    except Exception:
        pass
    return supported


def find_sdk_tool_jar(jar_name: str) -> str | None:
    """Locate an Android SDK build-tools JAR (newest build-tools version)."""
    sdk_roots = []
    for env_key in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        val = os.environ.get(env_key)
        if val:
            sdk_roots.append(Path(val))
    sdk_roots.append(Path.home() / ".cache" / "classicmaclauncher-sdk")
    for root in sdk_roots:
        bt_dir = root / "build-tools"
        if not bt_dir.is_dir():
            continue
        candidates = sorted(bt_dir.glob(f"*/lib/{jar_name}"))
        if candidates:
            return str(candidates[-1])
    return None


def build_compile_bundles(cache_dir: Path, targets: list[str]) -> dict[str, dict]:
    """Build reusable executable/multi-JAR bundles for compile-speed benchmarks."""
    real_manifest = json.loads((MANIFEST_DIR / "real-jars.json").read_text(encoding="utf-8"))
    by_name = {}
    for spec in real_manifest.get("tests", []):
        short = spec["id"].split("/", 1)[-1]
        by_name[short] = spec

    bundle_root = cache_dir / "bench_jars"
    bundle_root.mkdir(parents=True, exist_ok=True)
    bundles: dict[str, dict] = {}

    for t in targets:
        tdir = bundle_root / t
        cls_dir = tdir / "classes"
        jar_path = tdir / "app.jar"
        if t == "CoreTest":
            src = REPO_ROOT / "tests" / "fixtures" / "CoreTest.java"
            if cls_dir.exists():
                shutil.rmtree(cls_dir)
            cls_dir.mkdir(parents=True, exist_ok=True)
            subprocess.check_call(["javac", "-encoding", "UTF-8", "-d", str(cls_dir), str(src)])
            rst.create_jar(jar_path, cls_dir, main_class="test.CoreTest")
            bundles[t] = {"app_jar": str(jar_path), "dep_jars": [], "main_class": "test.CoreTest"}
        elif t in SDK_TOOL_MAIN:
            jar_name, main_cls = SDK_TOOL_MAIN[t]
            jar_p = find_sdk_tool_jar(jar_name)
            if not jar_p:
                print(f"[bench] WARNING: {jar_name} not found in Android SDK; skipping {t}", file=sys.stderr)
                continue
            bundles[t] = {"app_jar": jar_p, "dep_jars": [], "main_class": main_cls}
        else:
            spec = by_name.get(t)
            if not spec:
                print(f"[bench] WARNING: unknown target '{t}', skipping", file=sys.stderr)
                continue
            dep_jars = []
            missing = False
            for dep in spec.get("maven_deps", []):
                p = rst.find_maven_jar(dep["group"], dep["artifact"])
                if not p:
                    print(f"[bench] WARNING: missing JAR {dep['group']}:{dep['artifact']} for {t}, skipping", file=sys.stderr)
                    missing = True
                    break
                dep_jars.append(p)
            if missing:
                continue
            if cls_dir.exists():
                shutil.rmtree(cls_dir)
            cls_dir.mkdir(parents=True, exist_ok=True)
            srcs = [str(SCRIPT_DIR / s) for s in spec["sources"]]
            jc = ["javac", "-encoding", "UTF-8", "-d", str(cls_dir)]
            if dep_jars:
                jc += ["-cp", os.pathsep.join(dep_jars)]
            jc += srcs
            subprocess.check_call(jc)
            rst.create_jar(jar_path, cls_dir, main_class=spec["main_class"])
            bundles[t] = {"app_jar": str(jar_path), "dep_jars": dep_jars, "main_class": spec["main_class"]}
    return bundles


def build_gc_bench_jar(cache_dir: Path, javac_bin: str = "javac") -> Path:
    tdir = cache_dir / "bench_jars" / "GcAllocBench"
    cls_dir = tdir / "classes"
    jar_path = tdir / "app.jar"
    src = SCRIPT_DIR / "real_jars" / "drivers" / "GcAllocBench.java"
    if cls_dir.exists():
        shutil.rmtree(cls_dir)
    cls_dir.mkdir(parents=True, exist_ok=True)
    subprocess.check_call([javac_bin, "--release", "17", "-encoding", "UTF-8", "-d", str(cls_dir), str(src)])
    rst.create_jar(jar_path, cls_dir, main_class="GcAllocBench")
    return jar_path


def run_aot_compile(mcj_bin: Path, bundle: dict, out_bin: Path, opt: int, jobs: int,
                    gc: str, mcj_cache_dir: Path, supported_flags: set[str],
                    timeout_sec: int, no_obj_cache: bool = False) -> tuple[bool, float, int, str, str]:
    cmd = [str(mcj_bin), "aot", "--stats", f"-O{opt}"]
    if "--gc" in supported_flags:
        cmd += ["--gc", gc]
    if "--jobs" in supported_flags:
        cmd += ["--jobs", str(jobs)]
    elif "-j" in supported_flags:
        cmd += ["-j", str(jobs)]
    if no_obj_cache and "--no-obj-cache" in supported_flags:
        cmd.append("--no-obj-cache")
    cmd.append(bundle["app_jar"])
    cmd += bundle["dep_jars"]
    cmd += ["--main", bundle["main_class"], "-o", str(out_bin)]

    env = os.environ.copy()
    env["MCJ_CACHE_DIR"] = str(mcj_cache_dir)

    t0 = time.perf_counter()
    try:
        r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout_sec)
    except subprocess.TimeoutExpired:
        return False, timeout_sec * 1000.0, 0, "", f"timeout after {timeout_sec}s"
    wall_ms = (time.perf_counter() - t0) * 1000.0
    combined = (r.stderr + "\n" + r.stdout).strip()
    stats_lines = [ln.strip() for ln in combined.splitlines() if "[mcj aot]" in ln]
    stats_line = " | ".join(stats_lines)
    if r.returncode != 0 or not out_bin.is_file():
        return False, round(wall_ms, 2), 0, stats_line, rst.strip_java_opts_noise(combined)[:240]
    return True, round(wall_ms, 2), out_bin.stat().st_size, stats_line, ""


def run_with_rusage(cmd: list[str], cwd: Path, timeout_sec: int,
                    env: dict[str, str] | None = None) -> tuple[int, str, str, float, int, float, float]:
    """Run subprocess and capture exact per-child peak RSS (KB) and CPU time via os.wait4."""
    t0 = time.perf_counter()
    proc = subprocess.Popen(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    # Poll with deadline via wait4 using WNOHANG so timeouts work without losing rusage
    rusage = None
    rc = None
    deadline = t0 + timeout_sec
    while True:
        pid, status, ru = os.wait4(proc.pid, os.WNOHANG)
        if pid == proc.pid:
            rc = os.waitstatus_to_exitcode(status)
            rusage = ru
            break
        if time.perf_counter() >= deadline:
            proc.kill()
            _, status, ru = os.wait4(proc.pid, 0)
            out, err = proc.communicate()
            return (
                -999, out, f"timeout after {timeout_sec}s\n{err}",
                (time.perf_counter() - t0) * 1000.0, int(ru.ru_maxrss),
                float(ru.ru_utime), float(ru.ru_stime),
            )
        time.sleep(0.0005)
    wall_ms = (time.perf_counter() - t0) * 1000.0
    # Mark Popen reaped so communicate() does not call waitpid() again
    proc.returncode = rc
    out = proc.stdout.read() if proc.stdout else ""
    err = proc.stderr.read() if proc.stderr else ""
    if proc.stdout:
        proc.stdout.close()
    if proc.stderr:
        proc.stderr.close()
    user_s = float(rusage.ru_utime) if rusage else 0.0
    sys_s = float(rusage.ru_stime) if rusage else 0.0
    return rc, out, err, round(wall_ms, 2), int(rusage.ru_maxrss) if rusage else 0, user_s, sys_s


def parse_gc_stats(stderr: str) -> tuple[int | None, float | None, float | None]:
    m_c = re.search(r"\[mcj-gc\].*?\bcycles=(\d+)", stderr)
    m_p = re.search(r"\[mcj-gc\].*?\bpause_ms=([0-9.]+)", stderr)
    m_a = re.search(r"\[mcj-gc\].*?\balloc_MB=([0-9.]+)", stderr)
    return (
        int(m_c.group(1)) if m_c else None,
        float(m_p.group(1)) if m_p else None,
        float(m_a.group(1)) if m_a else None,
    )


def parse_bench_output(stdout: str) -> tuple[str, str]:
    m_cs = re.search(r"CHECKSUM=(-?\d+)", stdout)
    m_ms = re.search(r"MS=(\d+)", stdout)
    return (m_cs.group(1) if m_cs else "", m_ms.group(1) if m_ms else "")


def run_compile_suite(args, mcj_bin: Path, supported_flags: set[str], bundles: dict[str, dict]) -> list[CompileBenchResult]:
    results: list[CompileBenchResult] = []
    modes = [m.strip() for m in args.modes.split(",") if m.strip()]
    jobs_list = [int(j.strip()) for j in args.jobs_list.split(",") if j.strip()]
    opts = [int(o.strip()) for o in args.opts.split(",") if o.strip()]

    print(f"\n=== Compile Speed Benchmark (modes={modes}, jobs={jobs_list}, opts={opts}, gc={args.gc}) ===")
    if "--gc" not in supported_flags:
        print("  NOTE: this mcj binary does not advertise --gc; running with its default GC.")
    if "--jobs" not in supported_flags and "-j" not in supported_flags:
        print("  NOTE: this mcj binary does not advertise --jobs/-j; -j sweep will use default parallelism.")

    with tempfile.TemporaryDirectory(prefix="mcj_cbench_") as tmp_s:
        tmp = Path(tmp_s)
        for opt in opts:
            for jobs in jobs_list:
                if "cold" in modes:
                    for name, bundle in bundles.items():
                        cold_cache = tmp / f"cold_{name}_O{opt}_j{jobs}"
                        cold_cache.mkdir(parents=True, exist_ok=True)
                        out_bin = tmp / f"bin_cold_{name}_O{opt}_j{jobs}"
                        ok, ms, bsz, sline, err = run_aot_compile(
                            mcj_bin, bundle, out_bin, opt, jobs, args.gc,
                            cold_cache, supported_flags, args.compile_timeout, no_obj_cache=True,
                        )
                        res = CompileBenchResult(
                            target=name, cache_mode="cold", jobs=jobs, opt=opt, gc=args.gc,
                            status="PASS" if ok else "FAIL", wall_ms=ms, bin_bytes=bsz,
                            stats_line=sline, error=err,
                        )
                        results.append(res)
                        print(f"  [cold] {name:14s} -O{opt} -j{jobs:<2d} {res.status:4s} {ms:8.1f} ms  {bsz/1024:6.0f} KB  {sline}")
                        shutil.rmtree(cold_cache, ignore_errors=True)
                        if out_bin.exists():
                            out_bin.unlink()

                if "warm" in modes:
                    warm_cache = tmp / f"warm_O{opt}_j{jobs}"
                    warm_cache.mkdir(parents=True, exist_ok=True)
                    # Warm runtime lib + PCH + object cache once per target
                    for name, bundle in bundles.items():
                        warm_bin = tmp / f"bin_warm0_{name}_O{opt}_j{jobs}"
                        run_aot_compile(
                            mcj_bin, bundle, warm_bin, opt, jobs, args.gc,
                            warm_cache, supported_flags, args.compile_timeout, no_obj_cache=False,
                        )
                        if warm_bin.exists():
                            warm_bin.unlink()
                    for name, bundle in bundles.items():
                        out_bin = tmp / f"bin_warm_{name}_O{opt}_j{jobs}"
                        ok, ms, bsz, sline, err = run_aot_compile(
                            mcj_bin, bundle, out_bin, opt, jobs, args.gc,
                            warm_cache, supported_flags, args.compile_timeout, no_obj_cache=False,
                        )
                        res = CompileBenchResult(
                            target=name, cache_mode="warm", jobs=jobs, opt=opt, gc=args.gc,
                            status="PASS" if ok else "FAIL", wall_ms=ms, bin_bytes=bsz,
                            stats_line=sline, error=err,
                        )
                        results.append(res)
                        print(f"  [warm] {name:14s} -O{opt} -j{jobs:<2d} {res.status:4s} {ms:8.1f} ms  {bsz/1024:6.0f} KB  {sline}")
                        if out_bin.exists():
                            out_bin.unlink()
                    shutil.rmtree(warm_cache, ignore_errors=True)
    return results


def run_runtime_suite(args, mcj_bin: Path, supported_flags: set[str], bench_jar: Path,
                      java_bin: str = "java") -> list[RuntimeBenchResult]:
    results: list[RuntimeBenchResult] = []
    workloads = [
        ("short", args.short_iters),
        ("medium", args.medium_iters),
        ("stress", args.stress_iters),
    ]
    gc_modes = ["stw", "none"] if "--gc" in supported_flags else ["stw"]
    extra_arenas = [a.strip() for a in args.gc_arenas.split(",") if a.strip()]
    runs = max(1, args.runs)
    warmup = max(0, args.warmup)
    print(
        f"\n=== Runtime Allocation & GC Benchmark "
        f"(opt=-O{args.rt_opt}, gc_modes={gc_modes}, stw_arenas=['100M (default)']+{extra_arenas}, "
        f"runs={runs}, warmup={warmup}, java={java_bin}) ==="
    )
    if "--gc" not in supported_flags:
        print("  NOTE: this mcj binary does not advertise --gc; skipping separate --gc=none run.")

    env_mcj_cache = os.environ.get("MCJ_CACHE_DIR")
    with tempfile.TemporaryDirectory(prefix="mcj_rbench_") as tmp_s:
        tmp = Path(tmp_s)
        bundle = {"app_jar": str(bench_jar), "dep_jars": [], "main_class": "GcAllocBench"}
        aot_bins: dict[str, Path] = {}
        for gcm in gc_modes:
            cache_d = Path(env_mcj_cache) if env_mcj_cache else (tmp / f"cache_{gcm}")
            cache_d.mkdir(parents=True, exist_ok=True)
            out_bin = tmp / f"gc_bench_{gcm}"
            jobs = args.rt_jobs if args.rt_jobs > 0 else max(1, min(16, os.cpu_count() or 4))
            ok, ms, bsz, sline, err = run_aot_compile(
                mcj_bin, bundle, out_bin, args.rt_opt, jobs, gcm,
                cache_d, supported_flags, args.compile_timeout,
            )
            if ok:
                aot_bins[gcm] = out_bin
                print(f"  Built gc_bench_{gcm} (-O{args.rt_opt}) in {ms:.0f} ms ({bsz/1024:.0f} KB)")
            else:
                print(f"  FAILED building gc_bench_{gcm}: {err}", file=sys.stderr)

        for wl, iters in workloads:
            ref_checksum = None
            runtimes: list[tuple[str, list[str], str, bool]] = [
                ("java", [java_bin, "-jar", str(bench_jar), wl, str(iters)], "", False)
            ]
            if "stw" in aot_bins:
                runtimes.append(("aot-stw", [str(aot_bins["stw"]), wl, str(iters)], "100M", True))
                for arena in extra_arenas:
                    runtimes.append((
                        f"aot-stw-{arena}",
                        [str(aot_bins["stw"]), f"--mcj-gc-arena={arena}", wl, str(iters)],
                        arena,
                        True,
                    ))
            if "none" in aot_bins:
                runtimes.append(("aot-none", [str(aot_bins["none"]), wl, str(iters)], "", False))

            for rt_name, cmd, arena, is_stw in runtimes:
                rcwd = tmp / f"cwd_{wl}_{rt_name}"
                rcwd.mkdir(parents=True, exist_ok=True)
                for _ in range(warmup):
                    run_with_rusage(cmd, rcwd, args.run_timeout)

                samples = []
                last_fail = None
                for _ in range(runs):
                    rc, out, err, wall_ms, rss_kb, user_s, sys_s = run_with_rusage(cmd, rcwd, args.run_timeout)
                    cs, ims = parse_bench_output(out)
                    if rc == 0 and rt_name == "java" and ref_checksum is None:
                        ref_checksum = cs
                    ok_run = (rc == 0) and (ref_checksum is None or cs == ref_checksum)
                    if ok_run:
                        samples.append((wall_ms, rss_kb, user_s, sys_s, cs, ims))
                    else:
                        last_fail = (rc, cs, err, wall_ms, rss_kb, user_s, sys_s, ims)
                        break

                if last_fail is not None:
                    rc, cs, err, wall_ms, rss_kb, user_s, sys_s, ims = last_fail
                    res = RuntimeBenchResult(
                        workload=wl, iters=iters, runtime=rt_name,
                        status="TIMEOUT" if rc == -999 else "FAIL",
                        wall_ms=wall_ms, peak_rss_kb=rss_kb, allocs_per_sec=0.0,
                        checksum=cs, internal_ms=ims,
                        user_s=round(user_s, 4), sys_s=round(sys_s, 4), cpu_s=round(user_s + sys_s, 4),
                        arena=arena,
                        error=f"rc={rc} cs={cs} ref={ref_checksum} {rst.strip_java_opts_noise(err)[:160]}",
                    )
                else:
                    med_wall = round(statistics.median(s[0] for s in samples), 2)
                    med_rss = int(statistics.median(s[1] for s in samples))
                    med_user = round(statistics.median(s[2] for s in samples), 4)
                    med_sys = round(statistics.median(s[3] for s in samples), 4)
                    med_cpu = round(med_user + med_sys, 4)
                    inner_vals = [int(s[5]) for s in samples if s[5]]
                    med_ims = str(int(round(statistics.median(inner_vals)))) if inner_vals else ""
                    cs = samples[0][4]
                    rate = (iters / (med_wall / 1000.0)) if med_wall > 0 else 0.0
                    gc_cycles = gc_pause_ms = gc_alloc_mb = None
                    if args.gc_stats and is_stw:
                        gc_env = os.environ.copy()
                        gc_env["MCJ_GC_STATS"] = "1"
                        _, _, gc_err, _, _, _, _ = run_with_rusage(cmd, rcwd, args.run_timeout, env=gc_env)
                        gc_cycles, gc_pause_ms, gc_alloc_mb = parse_gc_stats(gc_err)
                    res = RuntimeBenchResult(
                        workload=wl, iters=iters, runtime=rt_name,
                        status="PASS",
                        wall_ms=med_wall, peak_rss_kb=med_rss, allocs_per_sec=round(rate, 1),
                        checksum=cs, internal_ms=med_ims,
                        user_s=med_user, sys_s=med_sys, cpu_s=med_cpu,
                        arena=arena,
                        gc_cycles=gc_cycles, gc_pause_ms=gc_pause_ms, gc_alloc_mb=gc_alloc_mb,
                    )
                results.append(res)
                gc_str = (
                    f"  gc={res.gc_cycles}c/{res.gc_pause_ms:.1f}ms/{res.gc_alloc_mb:.0f}MB"
                    if (res.gc_cycles is not None and res.gc_pause_ms is not None and res.gc_alloc_mb is not None)
                    else ""
                )
                print(
                    f"  [{wl:6s} {iters:9d}] {rt_name:12s} {res.status:4s} "
                    f"wall={res.wall_ms:7.1f} ms  inner={res.internal_ms or '-':>5s} ms  "
                    f"cpu={res.cpu_s:6.3f}s  RSS={res.peak_rss_kb/1024:6.1f} MiB  "
                    f"{res.allocs_per_sec/1e6:6.2f} M/s{gc_str}"
                    + (f"  ({res.error})" if res.error else "")
                )
    return results


def print_baseline_comparison(baseline_path: Path, compile_results: list[CompileBenchResult],
                              runtime_results: list[RuntimeBenchResult]):
    """Compare current benchmark results against a saved JSON report (e.g. 572f80c C++20 baseline)."""
    if not baseline_path.is_file():
        print(f"WARNING: baseline JSON not found: {baseline_path}", file=sys.stderr)
        return
    base = json.loads(baseline_path.read_text(encoding="utf-8"))
    b_comp = {
        (r["target"], r["cache_mode"], r["opt"], r["jobs"]): r
        for r in base.get("compile", []) if r.get("status") == "PASS"
    }
    comp_rows = [
        (b_comp[k], r)
        for r in compile_results if r.status == "PASS"
        for k in [(r.target, r.cache_mode, r.opt, r.jobs)]
        if k in b_comp
    ]
    if comp_rows:
        print(f"\n=== Compile Comparison vs {baseline_path.name} ===")
        print(f"  {'Target':14s} {'Mode':4s} {'Opt':>3s} {'J':>3s} {'base ms':>9s} {'curr ms':>9s} {'speedup':>8s} {'base KB':>8s} {'curr KB':>8s}")
        for br, cr in comp_rows:
            spd = (br["wall_ms"] / cr.wall_ms) if cr.wall_ms > 0 else 0.0
            print(
                f"  {cr.target:14s} {cr.cache_mode:4s} -O{cr.opt} {cr.jobs:3d} "
                f"{br['wall_ms']:9.1f} {cr.wall_ms:9.1f} {spd:7.2f}x "
                f"{br.get('bin_bytes', 0)/1024:8.0f} {cr.bin_bytes/1024:8.0f}"
            )

    b_rt = {(r["workload"], r["runtime"]): r for r in base.get("runtime", []) if r.get("status") == "PASS"}
    rt_rows = [(b_rt[(r.workload, r.runtime)], r) for r in runtime_results if r.status == "PASS" and (r.workload, r.runtime) in b_rt]
    if rt_rows:
        print(f"\n=== Runtime Comparison vs {baseline_path.name} ===")
        print(f"  {'Workload':8s} {'Runtime':12s} {'base ms':>9s} {'curr ms':>9s} {'speedup':>8s} {'base RSS':>9s} {'curr RSS':>9s}")
        for br, cr in rt_rows:
            spd = (br["wall_ms"] / cr.wall_ms) if cr.wall_ms > 0 else 0.0
            print(
                f"  {cr.workload:8s} {cr.runtime:12s} {br['wall_ms']:9.1f} {cr.wall_ms:9.1f} {spd:7.2f}x "
                f"{br.get('peak_rss_kb', 0)/1024:8.1f}M {cr.peak_rss_kb/1024:8.1f}M"
            )


def main():
    default_jobs = min(16, os.cpu_count() or 4)
    ap = argparse.ArgumentParser(description="Compile-speed & GC/allocator benchmark harness for mcj aot.")
    ap.add_argument("--mcj", default=str(REPO_ROOT / "build" / "mcj"), help="Path to mcj binary")
    ap.add_argument("--cache-dir", default=str(DEFAULT_CACHE_DIR), help="JAR cache directory")
    ap.add_argument("--skip-compile", action="store_true", help="Skip compile-speed suite")
    ap.add_argument("--skip-runtime", action="store_true", help="Skip runtime allocation/GC suite")
    ap.add_argument("--only", help="Comma-separated compile targets (default: CoreTest,gson,okio-kotlin,commons-lang3,junit4,apksigner,d8)")
    ap.add_argument("--modes", default="cold,warm", help="Compile cache modes: cold,warm")
    ap.add_argument("--jobs-list", default=f"1,{default_jobs}", help=f"Comma-separated -j values (default: 1,{default_jobs})")
    ap.add_argument("--opts", default="0,1,2,3", help="Comma-separated -O levels (default: 0,1,2,3)")
    ap.add_argument("--gc", choices=["stw", "none"], default="stw", help="GC mode for compile benchmark (default: stw)")
    ap.add_argument("--gc-arenas", default="1G", help="Comma-separated extra --mcj-gc-arena sizes for --gc=stw runtime bench (default: 1G; empty to disable)")
    ap.add_argument("--rt-opt", type=int, choices=[0, 1, 2, 3], default=3, help="-O level for runtime bench binaries (default: 3)")
    ap.add_argument("--rt-jobs", type=int, default=0, help="Parallel Clang jobs when building runtime bench binaries (0 = auto, capped at 16)")
    ap.add_argument("--runs", type=int, default=1, help="Timed runs per runtime benchmark (reports median; default: 1)")
    ap.add_argument("--warmup", type=int, default=0, help="Untimed warmup runs per runtime benchmark (default: 0)")
    ap.add_argument("--gc-stats", action="store_true", help="Run a separate MCJ_GC_STATS=1 pass per STW runtime benchmark")
    ap.add_argument("--java", default=None, help="Path to reference OpenJDK java binary (default: java on PATH)")
    ap.add_argument("--short-iters", type=int, default=2_000_000)
    ap.add_argument("--medium-iters", type=int, default=500_000)
    ap.add_argument("--stress-iters", type=int, default=100_000)
    ap.add_argument("--compile-timeout", type=int, default=180)
    ap.add_argument("--run-timeout", type=int, default=60)
    ap.add_argument("--baseline-json", type=Path, help="Compare current results against a saved bench_aot.py JSON report")
    ap.add_argument("--json", help="Write JSON report to path")
    args = ap.parse_args()

    mcj_bin = Path(args.mcj).resolve()
    if not mcj_bin.is_file():
        print(f"ERROR: mcj binary not found at {mcj_bin}", file=sys.stderr)
        sys.exit(2)

    cache_dir = Path(args.cache_dir).resolve()
    supported = probe_mcj_flags(mcj_bin)
    print(f"Benchmarking {mcj_bin} (detected flags: {sorted(supported) or 'baseline'})")

    compile_results: list[CompileBenchResult] = []
    runtime_results: list[RuntimeBenchResult] = []

    if not args.skip_compile:
        targets = [t.strip() for t in args.only.split(",")] if args.only else list(COMPILE_TARGETS)
        bundles = build_compile_bundles(cache_dir, targets)
        if bundles:
            compile_results = run_compile_suite(args, mcj_bin, supported, bundles)

    if not args.skip_runtime:
        java_bin = args.java or "java"
        javac_bin = str(Path(java_bin).parent / "javac") if args.java and (Path(java_bin).parent / "javac").is_file() else "javac"
        bench_jar = build_gc_bench_jar(cache_dir, javac_bin=javac_bin)
        runtime_results = run_runtime_suite(args, mcj_bin, supported, bench_jar, java_bin=java_bin)

    if args.baseline_json:
        print_baseline_comparison(args.baseline_json, compile_results, runtime_results)

    if args.json:
        out_p = Path(args.json)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        payload = {
            "mcj": str(mcj_bin),
            "supported_flags": sorted(supported),
            "compile": [asdict(r) for r in compile_results],
            "runtime": [asdict(r) for r in runtime_results],
        }
        out_p.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"\nWrote JSON report -> {out_p}")

    ok = all(r.status == "PASS" for r in compile_results) and all(r.status == "PASS" for r in runtime_results)
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
