#!/usr/bin/env python3
"""Differential conformance, verification, and benchmark runner for mcj's Java frontend.

Compares `mcj` against reference `javac` on:
  1. Positive differential fixtures (`tests/javac/fixtures/*.java` + core fixtures)
     - Compiles with `javac` and `mcj --no-android --stats -d ... --dex ...`
     - Verifies `mcj` `.class` files with `java -Xverify:all`
     - Runs both on the JVM and compares stdout + exit code
     - Verifies `mcj` `.dex` output with `dexdump -f` (if available)
     - Tracks `.class` total bytes, raw `Code` bytecode bytes, and `mcj` phase timings
  2. Negative diagnostic fixtures (`tests/javac/negative/*.java`)
     - Checks non-zero exit code, `file:line:col` format, and `// EXPECT_ERROR:` hints
  3. Optional `--spec` mode: compiles & diffs cached ART/OpenJDK spec-test manifests
     (`~/.cache/mcj/spec-tests/`) with `mcj` vs `javac`
  4. Optional `--bench` mode: measures median `parse`/`sema`/`emit`/`dex`/total latency
     and `.class` + `Code` bytecode size on core fixtures, a deterministic 200-file
     Java workload, and (if present) SDL2 Android Java (`classicmac`).
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from collections import Counter
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent.parent
JAVAC_TEST_DIR = ROOT_DIR / "tests" / "javac"
FIXTURES_DIR = JAVAC_TEST_DIR / "fixtures"
NEGATIVE_DIR = JAVAC_TEST_DIR / "negative"
MANIFEST_DIR = ROOT_DIR / "tests" / "aot_spec" / "manifests"
SPEC_CACHE_DIR = Path.home() / ".cache" / "mcj" / "spec-tests"

STATS_RE = re.compile(
    r"in\s+([0-9.]+)\s*ms\s*\(cp=([0-9.]+)ms\s*\[(\d+)\s*cls\],\s*"
    r"parse=([0-9.]+)ms,\s*sema=([0-9.]+)ms,\s*emit=([0-9.]+)ms"
    r"(?:,\s*dex=([0-9.]+)ms)?\)"
)
PKG_RE = re.compile(r"^\s*package\s+([A-Za-z0-9_.]+)\s*;", re.MULTILINE)
PUB_CLASS_RE = re.compile(
    r"\bpublic\s+(?:final\s+|abstract\s+|sealed\s+|non-sealed\s+)*"
    r"(?:class|interface|enum|record)\s+([A-Za-z_$][A-Za-z0-9_$]*)"
)


def find_dexdump() -> str | None:
    android_home = os.environ.get("ANDROID_HOME") or str(
        Path.home() / ".cache" / "classicmaclauncher-sdk"
    )
    bt = Path(android_home) / "build-tools"
    if not bt.is_dir():
        return None
    versions = sorted([p for p in bt.iterdir() if p.is_dir()], key=lambda p: p.name)
    for v in reversed(versions):
        dd = v / "dexdump"
        if dd.is_file() and os.access(dd, os.X_OK):
            return str(dd)
    return None


def find_tools(args: argparse.Namespace) -> tuple[str, str, str, str | None, dict[str, str]]:
    mcj = args.mcj or str(ROOT_DIR / "build" / "mcj")
    env = os.environ.copy()
    if args.jdk:
        jdk_bin = Path(args.jdk) / "bin"
        javac = str(jdk_bin / "javac")
        java = str(jdk_bin / "java")
        env["JAVA_HOME"] = str(args.jdk)
    else:
        javac = shutil.which("javac") or "javac"
        java = shutil.which("java") or "java"
        if not env.get("JAVA_HOME") and Path(javac).is_file():
            cand = Path(javac).resolve().parent.parent
            if (cand / "jmods" / "java.base.jmod").is_file():
                env["JAVA_HOME"] = str(cand)
    dexdump = None if args.no_dexdump else find_dexdump()
    return mcj, javac, java, dexdump, env


def clean_jvm_stderr(s: str) -> str:
    lines = []
    for ln in s.splitlines():
        if ln.startswith("Picked up _JAVA_OPTIONS:") or ln.startswith("Picked up JAVA_TOOL_OPTIONS:"):
            continue
        lines.append(ln)
    return "\n".join(lines).strip()


def class_code_bytes(class_path: Path) -> int:
    """Return sum of JVM `Code` attribute bytecode lengths in a `.class` file."""
    data = class_path.read_bytes()
    if len(data) < 24 or data[:4] != b"\xca\xfe\xba\xbe":
        return 0
    pos = 8
    cp_count = struct.unpack_from(">H", data, pos)[0]
    pos += 2
    cp_utf8: dict[int, bytes] = {}
    i = 1
    while i < cp_count and pos < len(data):
        tag = data[pos]
        pos += 1
        if tag == 1:
            ln = struct.unpack_from(">H", data, pos)[0]
            pos += 2
            cp_utf8[i] = data[pos : pos + ln]
            pos += ln
        elif tag in (3, 4, 9, 10, 11, 12, 17, 18):
            pos += 4
        elif tag in (5, 6):
            pos += 8
            i += 1
        elif tag in (7, 8, 16, 19, 20):
            pos += 2
        elif tag == 15:
            pos += 3
        else:
            return 0
        i += 1
    if pos + 8 > len(data):
        return 0
    pos += 6  # access_flags, this_class, super_class
    iface_cnt = struct.unpack_from(">H", data, pos)[0]
    pos += 2 + 2 * iface_cnt
    if pos + 2 > len(data):
        return 0
    fields_cnt = struct.unpack_from(">H", data, pos)[0]
    pos += 2
    for _ in range(fields_cnt):
        pos += 6
        ac = struct.unpack_from(">H", data, pos)[0]
        pos += 2
        for _ in range(ac):
            pos += 2
            al = struct.unpack_from(">I", data, pos)[0]
            pos += 4 + al
    if pos + 2 > len(data):
        return 0
    methods_cnt = struct.unpack_from(">H", data, pos)[0]
    pos += 2
    total_code = 0
    for _ in range(methods_cnt):
        pos += 6
        ac = struct.unpack_from(">H", data, pos)[0]
        pos += 2
        for _ in range(ac):
            aname_idx = struct.unpack_from(">H", data, pos)[0]
            al = struct.unpack_from(">I", data, pos + 2)[0]
            pos += 6
            if cp_utf8.get(aname_idx) == b"Code" and al >= 8 and pos + 8 <= len(data):
                code_len = struct.unpack_from(">I", data, pos + 4)[0]
                total_code += code_len
            pos += al
    return total_code


def dir_class_stats(d: Path) -> tuple[int, int, int]:
    """Return (num_classes, total_file_bytes, total_code_bytes)."""
    if not d.is_dir():
        return 0, 0, 0
    files = list(d.rglob("*.class"))
    total_bytes = sum(f.stat().st_size for f in files)
    total_code = sum(class_code_bytes(f) for f in files)
    return len(files), total_bytes, total_code


def parse_stats(stderr_or_stdout: str) -> dict[str, float]:
    m = STATS_RE.search(stderr_or_stdout)
    if not m:
        return {}
    res = {
        "total_ms": float(m.group(1)),
        "cp_ms": float(m.group(2)),
        "cp_cls": float(m.group(3)),
        "parse_ms": float(m.group(4)),
        "sema_ms": float(m.group(5)),
        "emit_ms": float(m.group(6)),
    }
    if m.group(7) is not None:
        res["dex_ms"] = float(m.group(7))
    res["frontend_ms"] = res["parse_ms"] + res["sema_ms"] + res["emit_ms"]
    return res


def detect_main_class(java_file: Path) -> str:
    txt = java_file.read_text(encoding="utf-8", errors="replace")
    m_main = re.search(r"//\s*MAIN:\s*(\S+)", txt)
    if m_main:
        return m_main.group(1)
    pkg_m = PKG_RE.search(txt)
    cls_m = PUB_CLASS_RE.search(txt)
    cls_name = cls_m.group(1) if cls_m else java_file.stem
    return f"{pkg_m.group(1)}.{cls_name}" if pkg_m else cls_name


def detect_jvm_args(java_file: Path) -> list[str]:
    txt = java_file.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"//\s*JVM_ARGS:\s*(.+)", txt)
    return m.group(1).strip().split() if m else []


def detect_mcj_extra(java_file: Path) -> list[str]:
    txt = java_file.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"//\s*MCJ_ARGS:\s*(.+)", txt)
    return m.group(1).strip().split() if m else []


def detect_skip_dex(java_file: Path) -> bool:
    txt = java_file.read_text(encoding="utf-8", errors="replace")
    return bool(re.search(r"//\s*SKIP_DEX\b", txt))


def classify_failure(stage: str, msg: str) -> str:
    if stage == "mcj_compile":
        for pat, label in (
            ("expected identifier", "parse:expected_ident"),
            ("unexpected token", "parse:unexpected_token"),
            ("expected '{'", "parse:expected_lbrace"),
            ("expected '}'", "parse:expected_rbrace"),
            ("expected ';'", "parse:expected_semi"),
            ("void not allowed", "parse:void_not_allowed"),
            ("Segmentation fault", "mcj:segfault"),
        ):
            if pat in msg:
                return label
        return "mcj:compile_error"
    if stage == "dexdump":
        return "dex:dexdump_fail"
    if stage == "mcj_run":
        for exc in (
            "VerifyError",
            "ClassFormatError",
            "NoSuchMethodError",
            "NoSuchFieldError",
            "NoClassDefFoundError",
            "IncompatibleClassChangeError",
            "AbstractMethodError",
            "IllegalAccessError",
            "LinkageError",
            "ClassCastException",
            "NullPointerException",
            "ArrayIndexOutOfBoundsException",
            "AssertionError",
        ):
            if exc in msg:
                return f"jvm:{exc}"
        return "jvm:runtime_error"
    return stage


def run_diff_case(
    name: str,
    java_files: list[Path],
    main_class: str,
    mcj: str,
    javac: str,
    java: str,
    dexdump: str | None,
    env: dict[str, str],
    jvm_args: list[str] | None = None,
    mcj_extra: list[str] | None = None,
    run_dex: bool = True,
    timeout: int = 15,
) -> dict:
    jvm_args = jvm_args or []
    mcj_extra = mcj_extra or []
    res: dict = {"name": name, "ok": False, "stage": "", "reason": "", "detail": ""}
    with tempfile.TemporaryDirectory(prefix="mcj-javac-") as td:
        tdp = Path(td)
        ref_dir = tdp / "ref"
        mcj_dir = tdp / "mcj"
        ref_dir.mkdir()
        mcj_dir.mkdir()
        dex_path = tdp / "classes.dex"
        srcs = [str(p) for p in java_files]

        # 1. Reference javac compile
        t0 = time.perf_counter()
        rc_ref = subprocess.run(
            [javac, "-encoding", "UTF-8", "-d", str(ref_dir)] + srcs,
            capture_output=True,
            text=True,
            env=env,
            timeout=timeout,
        )
        res["javac_ms"] = (time.perf_counter() - t0) * 1000.0
        if rc_ref.returncode != 0:
            res["stage"] = "javac_compile"
            res["reason"] = "ref:javac_fail"
            res["detail"] = clean_jvm_stderr(rc_ref.stderr or rc_ref.stdout)[:600]
            return res
        ref_n, ref_bytes, ref_code = dir_class_stats(ref_dir)
        res["ref_classes"] = ref_n
        res["ref_bytes"] = ref_bytes
        res["ref_code_bytes"] = ref_code

        # 2. mcj compile
        mcj_cmd = [mcj, "--no-android", "--stats", "-d", str(mcj_dir)]
        if run_dex:
            mcj_cmd += ["--dex", str(dex_path)]
        mcj_cmd += mcj_extra + srcs
        t0 = time.perf_counter()
        try:
            rc_mcj = subprocess.run(
                mcj_cmd,
                capture_output=True,
                text=True,
                env=env,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            res["stage"] = "mcj_compile"
            res["reason"] = "mcj:timeout"
            return res
        res["mcj_wall_ms"] = (time.perf_counter() - t0) * 1000.0
        stats = parse_stats(rc_mcj.stdout + "\n" + rc_mcj.stderr)
        res["stats"] = stats
        if rc_mcj.returncode != 0:
            msg = (rc_mcj.stderr + "\n" + rc_mcj.stdout).strip()
            res["stage"] = "mcj_compile"
            if rc_mcj.returncode < 0:
                res["reason"] = f"mcj:signal_{-rc_mcj.returncode}"
            else:
                res["reason"] = classify_failure("mcj_compile", msg)
            res["detail"] = msg[:600]
            return res
        mcj_n, mcj_bytes, mcj_code = dir_class_stats(mcj_dir)
        res["mcj_classes"] = mcj_n
        res["mcj_bytes"] = mcj_bytes
        res["mcj_code_bytes"] = mcj_code
        if run_dex and dex_path.is_file():
            res["dex_bytes"] = dex_path.stat().st_size

        # 3. dexdump verification
        if run_dex and dexdump and dex_path.is_file():
            rc_dd = subprocess.run(
                [dexdump, "-f", str(dex_path)],
                capture_output=True,
                text=True,
                env=env,
                timeout=timeout,
            )
            if rc_dd.returncode != 0:
                res["stage"] = "dexdump"
                res["reason"] = "dex:dexdump_fail"
                res["detail"] = (rc_dd.stderr + "\n" + rc_dd.stdout).strip()[:600]
                return res

        # 4. Run reference on JVM (in isolated cwd so tests never pollute repo root)
        ref_cwd = tdp / "ref_cwd"
        mcj_cwd = tdp / "mcj_cwd"
        ref_cwd.mkdir()
        mcj_cwd.mkdir()
        try:
            run_ref = subprocess.run(
                [java, "-Xverify:all"] + jvm_args + ["-cp", str(ref_dir), main_class],
                capture_output=True,
                text=True,
                cwd=str(ref_cwd),
                env=env,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            res["stage"] = "ref_run"
            res["reason"] = "ref:timeout"
            return res

        # 5. Run mcj on JVM with -Xverify:all
        try:
            run_mcj = subprocess.run(
                [java, "-Xverify:all"] + jvm_args + ["-cp", str(mcj_dir), main_class],
                capture_output=True,
                text=True,
                cwd=str(mcj_cwd),
                env=env,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            res["stage"] = "mcj_run"
            res["reason"] = "jvm:timeout"
            return res

        if run_mcj.returncode != run_ref.returncode:
            err = clean_jvm_stderr(run_mcj.stderr)
            res["stage"] = "mcj_run"
            res["reason"] = classify_failure("mcj_run", err + "\n" + run_mcj.stdout)
            res["detail"] = (
                f"exit ref={run_ref.returncode} mcj={run_mcj.returncode}\n"
                f"mcj stderr: {err[:450]}\nref stderr: {clean_jvm_stderr(run_ref.stderr)[:150]}"
            )
            return res

        if run_mcj.stdout != run_ref.stdout:
            norm_ref = run_ref.stdout
            norm_mcj = run_mcj.stdout
            # Normalize JVM default Object.toString() identity hashes (e.g. `Foo$Bar@63d4e2ba`)
            if name == "openjdk-hotspot/indy/MethodRef4":
                norm_ref = re.sub(r"(MethodRef4\$[A-Za-z0-9_$]+)@[0-9a-fA-F]+", r"\1@<HASH>", norm_ref)
                norm_mcj = re.sub(r"(MethodRef4\$[A-Za-z0-9_$]+)@[0-9a-fA-F]+", r"\1@<HASH>", norm_mcj)
            if norm_mcj != norm_ref:
                res["stage"] = "stdout_diff"
                res["reason"] = "diff:stdout_mismatch"
                res["detail"] = f"ref={run_ref.stdout[:250]!r}\nmcj={run_mcj.stdout[:250]!r}"
                return res

        res["ok"] = True
        return res


def run_negative_case(java_file: Path, mcj: str, env: dict[str, str]) -> dict:
    txt = java_file.read_text(encoding="utf-8", errors="replace")
    expects = re.findall(r"//\s*EXPECT_ERROR:\s*(.+)", txt)
    with tempfile.TemporaryDirectory(prefix="mcj-neg-") as td:
        rc = subprocess.run(
            [mcj, "--no-android", "-d", td, str(java_file)],
            capture_output=True,
            text=True,
            env=env,
            timeout=15,
        )
        out = (rc.stderr + "\n" + rc.stdout).strip()
        if rc.returncode == 0:
            return {
                "name": java_file.name,
                "ok": False,
                "detail": "expected compile error, but mcj exited 0",
            }
        if rc.returncode < 0:
            return {
                "name": java_file.name,
                "ok": False,
                "detail": f"mcj crashed with signal {-rc.returncode}",
            }
        has_loc = bool(re.search(r":\d+:\d+:", out))
        if not has_loc:
            return {
                "name": java_file.name,
                "ok": False,
                "detail": f"missing file:line:col in diagnostic:\n{out[:400]}",
            }
        for exp in expects:
            if exp.strip().lower() not in out.lower():
                return {
                    "name": java_file.name,
                    "ok": False,
                    "detail": f"missing expected substring {exp.strip()!r} in:\n{out[:400]}",
                }
        return {"name": java_file.name, "ok": True, "detail": out.splitlines()[0] if out else ""}


def generate_bench_200(out_dir: Path) -> list[Path]:
    """Generate 200 deterministic Java classes exercising arithmetic, strings, branches, switches, loops."""
    out_dir.mkdir(parents=True, exist_ok=True)
    files: list[Path] = []
    for i in range(200):
        prev = f"Bench{(i - 1) // 10 * 10:03d}" if i > 0 and i % 10 != 0 else None
        p = out_dir / f"Bench{i:03d}.java"
        extra_call = f"sum += {prev}.compute(x + 1);" if prev else ""
        code = f"""package bench;

public class Bench{i:03d} {{
    public static final int BASE = {i * 7 + 3};
    public static final String TAG = "bench_" + "item_" + {i};
    private int acc;

    public Bench{i:03d}(int start) {{
        this.acc = start + BASE;
    }}

    public static int compute(int x) {{
        int sum = (10 + 20) * 3 - (4 << 1) + 0;
        {extra_call}
        for (int k = 0; k < 16; k++) {{
            if (true && (k & 1) == 0) {{
                sum += k * 4 + x * 1;
            }} else if (false) {{
                sum -= 9999;
            }} else {{
                sum += (k | 0) ^ (x * 0 + 5);
            }}
        }}
        switch (x & 7) {{
            case 0: sum += 11; break;
            case 1: sum += 22; break;
            case 2: sum += 33; break;
            case 3: sum += 44; break;
            case 4: sum += 55; break;
            case 5: sum += 66; break;
            default: sum += 77; break;
        }}
        return sum + (true ? BASE : -BASE);
    }}

    public String describe(int n) {{
        String s = TAG + ":" + "v=" + (n + 0) + ",ok=" + (n > 0);
        return s + ":" + (acc + n * 2);
    }}
}}
"""
        p.write_text(code, encoding="utf-8")
        files.append(p)
    return files


def bench_workload(
    label: str,
    java_files: list[Path],
    mcj: str,
    javac: str,
    env: dict[str, str],
    extra_mcj: list[str] | None = None,
    extra_javac: list[str] | None = None,
    runs: int = 5,
    with_dex: bool = True,
) -> dict:
    extra_mcj = extra_mcj or []
    extra_javac = extra_javac or []
    samples: list[dict[str, float]] = []
    wall_samples: list[float] = []
    mcj_n = mcj_b = mcj_c = 0
    ref_n = ref_b = ref_c = 0
    javac_ms = 0.0
    srcs = [str(p) for p in java_files]
    with tempfile.TemporaryDirectory(prefix="mcj-bench-") as td:
        tdp = Path(td)
        ref_dir = tdp / "ref"
        ref_dir.mkdir()
        t0 = time.perf_counter()
        rc_ref = subprocess.run(
            [javac, "-encoding", "UTF-8", "-d", str(ref_dir)] + extra_javac + srcs,
            capture_output=True,
            text=True,
            env=env,
        )
        javac_ms = (time.perf_counter() - t0) * 1000.0
        if rc_ref.returncode == 0:
            ref_n, ref_b, ref_c = dir_class_stats(ref_dir)

        # Warmup
        for r in range(runs + 1):
            md = tdp / f"m{r}"
            md.mkdir()
            cmd = [mcj, "--stats", "-d", str(md)]
            if with_dex:
                cmd += ["--dex", str(tdp / f"d{r}.dex")]
            cmd += extra_mcj + srcs
            t0 = time.perf_counter()
            rc = subprocess.run(cmd, capture_output=True, text=True, env=env)
            dt = (time.perf_counter() - t0) * 1000.0
            if rc.returncode != 0:
                return {"label": label, "ok": False, "error": (rc.stderr + rc.stdout)[:400]}
            if r == 0:
                continue
            wall_samples.append(dt)
            samples.append(parse_stats(rc.stdout + "\n" + rc.stderr))
            if r == runs:
                mcj_n, mcj_b, mcj_c = dir_class_stats(md)

    def med(key: str) -> float:
        vals = [s[key] for s in samples if key in s]
        return statistics.median(vals) if vals else 0.0

    return {
        "label": label,
        "ok": True,
        "files": len(java_files),
        "mcj_classes": mcj_n,
        "mcj_bytes": mcj_b,
        "mcj_code_bytes": mcj_c,
        "ref_classes": ref_n,
        "ref_bytes": ref_b,
        "ref_code_bytes": ref_c,
        "javac_ms": round(javac_ms, 2),
        "mcj_wall_ms": round(statistics.median(wall_samples), 2),
        "total_ms": round(med("total_ms"), 2),
        "cp_ms": round(med("cp_ms"), 2),
        "parse_ms": round(med("parse_ms"), 2),
        "sema_ms": round(med("sema_ms"), 2),
        "emit_ms": round(med("emit_ms"), 2),
        "frontend_ms": round(med("frontend_ms"), 2),
        "dex_ms": round(med("dex_ms"), 2),
    }


def collect_spec_cases(suites: list[str]) -> list[tuple[str, list[Path], str]]:
    cases: list[tuple[str, list[Path], str]] = []
    for sname in suites:
        mf = MANIFEST_DIR / f"{sname}.json"
        if not mf.is_file():
            continue
        data = json.loads(mf.read_text(encoding="utf-8"))
        for t in data.get("tests", []):
            tid = t["id"]
            if data.get("source") == "art":
                src_dir = SPEC_CACHE_DIR / "art" / "test" / t["art_test"] / "src"
                if not src_dir.is_dir():
                    continue
                files = sorted(src_dir.rglob("*.java"))
                if not files:
                    continue
                cases.append((tid, files, "Main"))
            elif data.get("source") == "openjdk":
                p = SPEC_CACHE_DIR / "openjdk" / t["path"]
                if not p.is_file():
                    continue
                cases.append((tid, [p], t.get("main_class", p.stem)))
    return cases


def main() -> int:
    ap = argparse.ArgumentParser(description="mcj Java frontend differential test & benchmark runner")
    ap.add_argument("--mcj", help="Path to mcj binary (default: build/mcj)")
    ap.add_argument("--jdk", help="Path to JDK root for javac/java")
    ap.add_argument("--no-dexdump", action="store_true", help="Skip dexdump verification")
    ap.add_argument("--filter", help="Substring filter for fixture/spec names")
    ap.add_argument("--spec", action="store_true", help="Also run cached ART/OpenJDK spec suites")
    ap.add_argument(
        "--spec-suites",
        default="art-core,art-opcodes,openjdk-lang,openjdk-hotspot,openjdk-util",
        help="Comma-separated spec manifest names",
    )
    ap.add_argument("--spec-only", action="store_true", help="Only run --spec")
    ap.add_argument("--bench", action="store_true", help="Run compile-time & bytecode-size benchmarks")
    ap.add_argument("--bench-only", action="store_true", help="Only run --bench")
    ap.add_argument("--jobs", "-j", type=int, default=min(12, os.cpu_count() or 4))
    ap.add_argument("--json", dest="json_out", help="Write summary JSON to path")
    ap.add_argument("--compare", help="Compare against a baseline summary JSON")
    ap.add_argument("--verbose", "-v", action="store_true")
    args = ap.parse_args()

    mcj, javac, java, dexdump, env = find_tools(args)
    if not Path(mcj).is_file():
        print(f"ERROR: mcj binary not found at {mcj}", file=sys.stderr)
        return 2

    report: dict = {"fixtures": [], "negative": [], "spec": {}, "bench": []}
    overall_ok = True

    if not args.spec_only and not args.bench_only:
        pos_files = [
            ROOT_DIR / "tests" / "fixtures" / "CoreTest.java",
            ROOT_DIR / "tests" / "fixtures" / "OopAndLambdaTest.java",
        ]
        if FIXTURES_DIR.is_dir():
            pos_files += sorted(FIXTURES_DIR.glob("*.java"))
        if args.filter:
            pos_files = [p for p in pos_files if args.filter in p.name]

        print(f"=== Positive differential fixtures ({len(pos_files)}) ===")
        tot_mcj_b = tot_ref_b = tot_mcj_c = tot_ref_c = 0
        passed = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            futs = [
                ex.submit(
                    run_diff_case,
                    p.name,
                    [p],
                    detect_main_class(p),
                    mcj,
                    javac,
                    java,
                    dexdump,
                    env,
                    detect_jvm_args(p),
                    detect_mcj_extra(p),
                    not detect_skip_dex(p),
                )
                for p in pos_files
            ]
            for fut in futs:
                r = fut.result()
                report["fixtures"].append(r)
                if r["ok"]:
                    passed += 1
                    tot_mcj_b += r.get("mcj_bytes", 0)
                    tot_ref_b += r.get("ref_bytes", 0)
                    tot_mcj_c += r.get("mcj_code_bytes", 0)
                    tot_ref_c += r.get("ref_code_bytes", 0)
                    if args.verbose:
                        st = r.get("stats", {})
                        print(
                            f"  PASS {r['name']:34s} "
                            f"cls={r['mcj_bytes']:5d}B (ref {r['ref_bytes']:5d}B) "
                            f"code={r['mcj_code_bytes']:4d}B (ref {r['ref_code_bytes']:4d}B) "
                            f"fe={st.get('frontend_ms', 0):.2f}ms"
                        )
                else:
                    overall_ok = False
                    print(f"  FAIL {r['name']:34s} [{r['reason']}]")
                    for ln in r.get("detail", "").splitlines()[:6]:
                        print(f"       {ln}")
        print(
            f"Positive: {passed}/{len(pos_files)} passed | "
            f".class={tot_mcj_b}B (ref {tot_ref_b}B) | "
            f"Code={tot_mcj_c}B (ref {tot_ref_c}B)"
        )

        neg_files = sorted(NEGATIVE_DIR.glob("*.java")) if NEGATIVE_DIR.is_dir() else []
        if args.filter:
            neg_files = [p for p in neg_files if args.filter in p.name]
        if neg_files:
            print(f"\n=== Negative diagnostic fixtures ({len(neg_files)}) ===")
            n_pass = 0
            for p in neg_files:
                r = run_negative_case(p, mcj, env)
                report["negative"].append(r)
                if r["ok"]:
                    n_pass += 1
                    if args.verbose:
                        print(f"  PASS {r['name']:34s} {r['detail'][:70]}")
                else:
                    overall_ok = False
                    print(f"  FAIL {r['name']:34s} {r['detail']}")
            print(f"Negative: {n_pass}/{len(neg_files)} passed")

    if args.spec or args.spec_only:
        suites = [s.strip() for s in args.spec_suites.split(",") if s.strip()]
        cases = collect_spec_cases(suites)
        if args.filter:
            cases = [c for c in cases if args.filter in c[0]]
        print(f"\n=== Spec suites differential ({len(cases)} tests across {', '.join(suites)}) ===")
        results: list[dict] = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            futs = [
                ex.submit(run_diff_case, tid, files, main_cls, mcj, javac, java, dexdump, env)
                for tid, files, main_cls in cases
            ]
            for fut in concurrent.futures.as_completed(futs):
                results.append(fut.result())
        results.sort(key=lambda r: r["name"])
        by_suite: dict[str, list[dict]] = {}
        reasons: Counter[str] = Counter()
        for r in results:
            suite = r["name"].split("/")[0]
            by_suite.setdefault(suite, []).append(r)
            if not r["ok"]:
                reasons[r["reason"]] += 1
        for suite in sorted(by_suite):
            sr = by_suite[suite]
            ok_c = sum(1 for r in sr if r["ok"])
            ref_fail = sum(1 for r in sr if r.get("reason") == "ref:javac_fail")
            denom = len(sr) - ref_fail
            print(f"  {suite:18s}: {ok_c:3d}/{denom:3d} passed" + (f" ({ref_fail} ref-skip)" if ref_fail else ""))
            report["spec"][suite] = {"passed": ok_c, "total": denom, "ref_skip": ref_fail}
        tot_ok = sum(1 for r in results if r["ok"])
        tot_ref_skip = sum(1 for r in results if r.get("reason") == "ref:javac_fail")
        tot_denom = len(results) - tot_ref_skip
        print(f"Spec total: {tot_ok}/{tot_denom} passed ({100.0 * tot_ok / max(1, tot_denom):.1f}%)")
        if reasons:
            print("Top failure categories:")
            for k, v in reasons.most_common(12):
                if k == "ref:javac_fail":
                    continue
                print(f"  {v:4d}  {k}")
        report["spec"]["_total"] = {"passed": tot_ok, "total": tot_denom}
        report["spec"]["_reasons"] = dict(reasons)
        report["spec"]["_failures"] = [
            {"name": r["name"], "reason": r["reason"], "detail": r["detail"].splitlines()[0] if r["detail"] else ""}
            for r in results
            if not r["ok"] and r.get("reason") != "ref:javac_fail"
        ]
        if args.verbose:
            for r in results:
                if not r["ok"] and r.get("reason") != "ref:javac_fail":
                    first = r["detail"].splitlines()[0] if r["detail"] else ""
                    print(f"  FAIL {r['name']:42s} [{r['reason']}] {first[:80]}")

    if args.bench or args.bench_only:
        print("\n=== Benchmarks (median of 5 runs after warmup) ===")
        with tempfile.TemporaryDirectory(prefix="mcj-bsrc-") as td:
            b200 = generate_bench_200(Path(td) / "bench")
            workloads = [
                (
                    "core+oop (2 files)",
                    [
                        ROOT_DIR / "tests" / "fixtures" / "CoreTest.java",
                        ROOT_DIR / "tests" / "fixtures" / "OopAndLambdaTest.java",
                    ],
                    ["--no-android"],
                    [],
                ),
                ("synth-200 (200 files)", b200, ["--no-android"], []),
            ]
            # Optional SDL2 Android Java from sibling classicmac
            sdl_dir = (
                Path(os.environ["CLASSICMAC_DIR"])
                if os.environ.get("CLASSICMAC_DIR")
                else Path(__file__).resolve().parents[3] / "classicmac"
            )
            if sdl_dir.is_dir():
                sdl_files = sorted(sdl_dir.glob("**/org/libsdl/app/*.java"))
                if not sdl_files:
                    sdl_files = sorted(sdl_dir.rglob("SDLActivity.java"))
                    if sdl_files:
                        sdl_files = sorted(sdl_files[0].parent.glob("*.java"))
                if sdl_files:
                    android_home = os.environ.get("ANDROID_HOME") or str(
                        Path.home() / ".cache" / "classicmaclauncher-sdk"
                    )
                    jars = sorted((Path(android_home) / "platforms").glob("android-*/android.jar"))
                    if jars:
                        workloads.append(
                            (
                                f"sdl2-android ({len(sdl_files)} files)",
                                sdl_files,
                                ["--android-sdk", android_home],
                                ["-cp", str(jars[-1])],
                            )
                        )
            for label, files, em, ej in workloads:
                br = bench_workload(label, files, mcj, javac, env, em, ej)
                report["bench"].append(br)
                if not br.get("ok"):
                    print(f"  {label:24s}: FAIL {br.get('error', '')[:120]}")
                else:
                    print(
                        f"  {label:24s}: fe={br['frontend_ms']:6.2f}ms "
                        f"(parse={br['parse_ms']:5.2f} sema={br['sema_ms']:5.2f} emit={br['emit_ms']:5.2f}) "
                        f"dex={br['dex_ms']:5.2f}ms total={br['total_ms']:6.2f}ms "
                        f"(javac={br['javac_ms']:7.1f}ms) | "
                        f".class={br['mcj_bytes']:7d}B (ref {br['ref_bytes']:7d}B) "
                        f"Code={br['mcj_code_bytes']:6d}B (ref {br['ref_code_bytes']:6d}B)"
                    )

    if args.json_out:
        Path(args.json_out).parent.mkdir(parents=True, exist_ok=True)
        Path(args.json_out).write_text(json.dumps(report, indent=2), encoding="utf-8")

    if args.compare:
        base = json.loads(Path(args.compare).read_text(encoding="utf-8"))
        print(f"\n=== Diff vs {args.compare} ===")
        base_b = {b["label"]: b for b in base.get("bench", []) if b.get("ok")}
        for b in report.get("bench", []):
            if not b.get("ok") or b["label"] not in base_b:
                continue
            ob = base_b[b["label"]]
            def pct(new: float, old: float) -> str:
                if old == 0:
                    return "n/a"
                return f"{(new - old) / old * 100.0:+.1f}%"
            print(
                f"  {b['label']:24s}: "
                f"fe {ob['frontend_ms']:.2f}->{b['frontend_ms']:.2f}ms ({pct(b['frontend_ms'], ob['frontend_ms'])}) | "
                f".class {ob['mcj_bytes']}->{b['mcj_bytes']}B ({pct(b['mcj_bytes'], ob['mcj_bytes'])}) | "
                f"Code {ob['mcj_code_bytes']}->{b['mcj_code_bytes']}B ({pct(b['mcj_code_bytes'], ob['mcj_code_bytes'])})"
            )
        bs = base.get("spec", {}).get("_total")
        cs = report.get("spec", {}).get("_total")
        if bs and cs:
            print(f"  spec total              : {bs['passed']}/{bs['total']} -> {cs['passed']}/{cs['total']} ({cs['passed'] - bs['passed']:+d})")

    return 0 if overall_ok else 1


if __name__ == "__main__":
    sys.exit(main())
