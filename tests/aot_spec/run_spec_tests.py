#!/usr/bin/env python3
"""Differential Android ART & OpenJDK conformance test runner for `mcj aot`.

For each curated spec test:
  1. Compiles Java/Kotlin sources into an executable `.jar` with `META-INF/MANIFEST.MF`
     (`Main-Class` + optional `Class-Path` & embedded resources).
  2. Executes on reference OpenJDK `java`, capturing exact stdout, stderr, and exit code.
  3. Compiles the JAR(s) with `mcj aot` into a native binary and executes it.
  4. Diffs stdout & exit code byte-for-byte and classifies results into:
       PASS | AOT_COMPILE_FAIL | CXX_COMPILE_FAIL | RUNTIME_CRASH |
       OUTPUT_MISMATCH | TIMEOUT | SKIP | REF_JVM_FAIL
"""

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile
from collections import Counter, defaultdict
from dataclasses import asdict, dataclass, field
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
MANIFEST_DIR = SCRIPT_DIR / "manifests"
DEFAULT_CACHE_DIR = Path.home() / ".cache" / "mcj" / "spec-tests"

ALL_SUITES = [
    "art-core",
    "art-opcodes",
    "openjdk-hotspot",
    "openjdk-lang",
    "openjdk-util",
    "real-jars",
]

STATUS_ORDER = [
    "PASS",
    "AOT_COMPILE_FAIL",
    "CXX_COMPILE_FAIL",
    "RUNTIME_CRASH",
    "OUTPUT_MISMATCH",
    "TIMEOUT",
    "SKIP",
    "REF_JVM_FAIL",
]


@dataclass
class TestResult:
    test_id: str
    suite: str
    status: str
    detail: str = ""
    root_cause: str = ""
    ref_rc: int | None = None
    aot_rc: int | None = None
    compile_ms: float = 0.0
    ref_run_ms: float = 0.0
    aot_run_ms: float = 0.0
    tags: list[str] = field(default_factory=list)


def strip_java_opts_noise(text: str) -> str:
    lines = [
        ln for ln in text.splitlines()
        if not ln.startswith("Picked up _JAVA_OPTIONS:")
        and not ln.startswith("Picked up JAVA_TOOL_OPTIONS:")
    ]
    return "\n".join(lines).strip()


def find_maven_jar(group: str, artifact: str) -> str | None:
    home = Path.home()
    candidates = []
    gradle_base = home / ".gradle" / "caches" / "modules-2" / "files-2.1" / group / artifact
    if gradle_base.is_dir():
        for jar in gradle_base.rglob("*.jar"):
            name = jar.name
            if any(bad in name for bad in ("-sources.", "-javadoc.", "-tests.", "-test-")):
                continue
            if name.startswith(artifact + "-"):
                candidates.append(str(jar))
    group_path = Path(*group.split("."))
    for repo_root in (home / ".cache" / "mcj" / "maven", home / ".m2" / "repository"):
        base = repo_root / group_path / artifact
        if base.is_dir():
            for jar in base.rglob("*.jar"):
                name = jar.name
                if any(bad in name for bad in ("-sources.", "-javadoc.", "-tests.", "-test-")):
                    continue
                if name.startswith(artifact + "-"):
                    candidates.append(str(jar))
    if not candidates:
        return None
    candidates.sort()
    return candidates[-1]


def find_kotlin_stdlib() -> Path | None:
    """Locate kotlin-stdlib (preferring 2.0.21, else latest 2.*.jar), matching tests/run_tests.sh Test 7."""
    mcj_cache = Path(os.environ.get("MCJ_CACHE_DIR", str(Path.home() / ".cache" / "mcj")))
    roots = [
        mcj_cache / "maven",
        Path.home() / ".gradle" / "caches",
        Path.home() / ".m2" / "repository",
    ]
    for root in roots:
        if not root.is_dir():
            continue
        for jar in root.rglob("kotlin-stdlib-2.0.21.jar"):
            if jar.is_file():
                return jar
    def ver_key(p: Path) -> tuple:
        m = re.search(r"kotlin-stdlib-([0-9]+(?:\.[0-9]+)*)\.jar$", p.name)
        if not m:
            return ()
        return tuple(int(x) for x in m.group(1).split("."))
    for root in roots:
        if not root.is_dir():
            continue
        cands = [
            j for j in root.rglob("kotlin-stdlib-2.*.jar")
            if j.is_file() and "-sources." not in j.name and "-javadoc." not in j.name
        ]
        if cands:
            cands.sort(key=ver_key)
            return cands[-1]
    return None


def get_javac_version() -> str:
    try:
        r = subprocess.run(["javac", "-version"], capture_output=True, text=True, timeout=10)
        return (r.stdout + r.stderr).strip().splitlines()[-1]
    except Exception:
        return "unknown"


def create_jar(jar_path: Path, classes_dir: Path, main_class: str | None = None,
               class_path: str | None = None, resources_dir: Path | None = None):
    """Create a standard JAR with RFC-compliant META-INF/MANIFEST.MF."""
    manifest_lines = ["Manifest-Version: 1.0"]
    if main_class:
        manifest_lines.append(f"Main-Class: {main_class}")
    if class_path:
        manifest_lines.append(f"Class-Path: {class_path}")
    manifest_bytes = ("\r\n".join(manifest_lines) + "\r\n\r\n").encode("utf-8")

    jar_path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(jar_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("META-INF/MANIFEST.MF", manifest_bytes)
        seen = {"META-INF/MANIFEST.MF"}
        if classes_dir.is_dir():
            for p in sorted(classes_dir.rglob("*")):
                if p.is_file():
                    arc = p.relative_to(classes_dir).as_posix()
                    if arc not in seen:
                        seen.add(arc)
                        zf.write(p, arc)
        if resources_dir and resources_dir.is_dir():
            for p in sorted(resources_dir.rglob("*")):
                if p.is_file():
                    arc = p.relative_to(resources_dir).as_posix()
                    if arc not in seen:
                        seen.add(arc)
                        zf.write(p, arc)


def hash_files(paths: list[Path], extra_str: str = "") -> str:
    h = hashlib.sha256()
    h.update(extra_str.encode("utf-8"))
    for p in sorted(paths):
        h.update(str(p).encode("utf-8"))
        if p.is_file():
            h.update(p.read_bytes())
        elif p.is_dir():
            for sub in sorted(p.rglob("*")):
                if sub.is_file():
                    h.update(sub.relative_to(p).as_posix().encode("utf-8"))
                    h.update(sub.read_bytes())
    return h.hexdigest()[:16]


def classify_compile_failure(output: str, rc: int) -> tuple[str, str]:
    """Distinguish backend (clang/LLVM/C++) compile failures from AOT_COMPILE_FAIL."""
    clean = strip_java_opts_noise(output)
    is_cxx = (
        "Native backend compilation failed" in clean
        or "LLVM" in clean and "error:" in clean
        or ": error:" in clean
        or "undefined reference to" in clean
        or "undefined symbol:" in clean
        or "ld.lld:" in clean
        or "ld returned" in clean
        or "collect2: error" in clean
    )
    bucket = "CXX_COMPILE_FAIL" if is_cxx else "AOT_COMPILE_FAIL"

    # Extract sharpest single-line root cause
    if is_cxx:
        for line in clean.splitlines():
            m = re.search(r"error:\s*(.+)$", line)
            if m:
                msg = m.group(1).strip()
                msg = re.sub(r"‘[^’]{1,80}’|'[^']{1,80}'", lambda mm: mm.group(0), msg)
                return bucket, f"cxx: {msg[:140]}"
            m2 = re.search(r"undefined (?:reference to|symbol:)\s*(.+)$", line)
            if m2:
                return bucket, f"link: undefined symbol {m2.group(1).strip()[:120]}"
        return bucket, f"cxx: exit {rc}"
    else:
        if rc < 0:
            return bucket, f"mcj-aot-signal:{-rc}"
        for line in clean.splitlines():
            if "mcj aot:" in line or "error" in line.lower() or "failed" in line.lower():
                return bucket, f"aot: {line.strip()[:140]}"
        return bucket, f"aot: exit {rc}"


def classify_runtime_failure(ref_rc: int, ref_out: str, aot_rc: int, aot_out: str, aot_err: str) -> tuple[str, str]:
    clean_err = strip_java_opts_noise(aot_err)
    # Signal crash or C++ uncaught exception abort when reference exited cleanly
    if aot_rc < 0 or aot_rc >= 128 or "terminate called" in clean_err or "Segmentation fault" in clean_err:
        sig = -aot_rc if aot_rc < 0 else (aot_rc - 128 if aot_rc >= 128 else 0)
        first_err = ""
        for line in clean_err.splitlines():
            if any(k in line for k in ("what()", "terminate called", "Exception", "Error", "abort", "Assertion")):
                first_err = line.strip()[:120]
                break
        if sig:
            cause = f"signal-{sig}" + (f": {first_err}" if first_err else "")
        else:
            cause = first_err or f"crash rc={aot_rc}"
        return "RUNTIME_CRASH", cause

    if ref_rc != aot_rc:
        first_err = clean_err.splitlines()[0][:120] if clean_err else ""
        # Uncaught exception in native when JVM exited 0
        if ref_rc == 0 and ("Exception" in first_err or "Error" in first_err or "uncaught" in first_err.lower()):
            return "RUNTIME_CRASH", f"uncaught: {first_err}"
        return "OUTPUT_MISMATCH", f"exit_code ref={ref_rc} aot={aot_rc}" + (f" ({first_err})" if first_err else "")

    # Exact stdout diff
    ref_lines = ref_out.splitlines()
    aot_lines = aot_out.splitlines()
    for i in range(max(len(ref_lines), len(aot_lines))):
        rl = ref_lines[i] if i < len(ref_lines) else "<EOF>"
        al = aot_lines[i] if i < len(aot_lines) else "<EOF>"
        if rl != al:
            return "OUTPUT_MISMATCH", f"line {i+1}: ref={rl[:60]!r} vs aot={al[:60]!r}"
    return "OUTPUT_MISMATCH", f"stdout bytes ref={len(ref_out)} vs aot={len(aot_out)}"


class SpecRunner:
    def __init__(self, args):
        self.args = args
        self.mcj_bin = Path(args.mcj).resolve()
        self.cache_dir = Path(args.cache_dir).resolve()
        self.art_root = self.cache_dir / "art" / "test"
        self.openjdk_root = self.cache_dir / "openjdk"
        self.jar_cache_dir = self.cache_dir / "built_jars"
        self.javac_ver = get_javac_version()
        self.keep_ir_flag = None
        if args.keep_artifacts:
            try:
                hr = subprocess.run([str(self.mcj_bin), "aot", "--help"], capture_output=True, text=True, timeout=10)
                htxt = hr.stdout + "\n" + hr.stderr
                if re.search(r"(?<!\w)--keep-ir\b", htxt):
                    self.keep_ir_flag = "--keep-ir"
                elif re.search(r"(?<!\w)--keep-cpp\b", htxt):
                    self.keep_ir_flag = "--keep-cpp"
            except Exception:
                self.keep_ir_flag = None
        if not args.no_jar_cache:
            self.jar_cache_dir.mkdir(parents=True, exist_ok=True)
        if args.keep_artifacts:
            Path(args.keep_artifacts).mkdir(parents=True, exist_ok=True)

    def prepare_test_bundle(self, suite: str, spec: dict, workdir: Path) -> tuple[dict | None, str | None, str | None]:
        """Build `.jar`(s) + reference OpenJDK output (with optional disk caching).
        Returns (bundle_dict, skip_reason, ref_fail_reason).
        """
        test_id = spec["id"]
        kind = spec.get("kind")
        run_args = spec.get("args", [])

        # Determine source files and dependencies
        src_files: list[Path] = []
        dep_jars: list[Path] = []
        resources_dir: Path | None = None
        main_class: str = spec.get("main_class", "Main")
        mode = "single_jar"  # single_jar | multi_jar_cp | multi_jar_pos

        if "art_test" in spec:
            tdir = self.art_root / spec["art_test"]
            sdir = tdir / "src"
            if not sdir.is_dir():
                return None, f"ART test missing in cache ({sdir}); run setup_suites.py", None
            src_files = sorted(sdir.rglob("*.java"))
            for extra in spec.get("extra_sources", []):
                src_files.append(SCRIPT_DIR / extra)
        elif "path" in spec:
            p = self.openjdk_root / spec["path"]
            if not p.is_file():
                return None, f"OpenJDK test missing in cache ({p}); run setup_suites.py", None
            src_files = [p]
        elif kind == "java_jar":
            src_files = [SCRIPT_DIR / s for s in spec["sources"]]
            if spec.get("resources_dir"):
                resources_dir = SCRIPT_DIR / spec["resources_dir"]
        elif kind == "kotlin_jar":
            mode = "multi_jar_cp_explicit"
            src_files = [SCRIPT_DIR / s for s in spec["sources"]]
            stdlib = find_kotlin_stdlib()
            if not stdlib:
                return None, "missing kotlin-stdlib-2.*.jar in maven/gradle caches", None
            dep_jars.append(stdlib)
        elif kind == "multi_jar_cp":
            mode = "multi_jar_cp"
            src_files = [SCRIPT_DIR / s for s in spec["lib_sources"] + spec["app_sources"]]
        elif kind == "maven_jar":
            mode = "multi_jar_pos"
            src_files = [SCRIPT_DIR / s for s in spec["sources"]]
            for dep in spec.get("maven_deps", []):
                jpath = find_maven_jar(dep["group"], dep["artifact"])
                if not jpath:
                    return None, f"missing cached JAR {dep['group']}:{dep['artifact']}", None
                dep_jars.append(Path(jpath))
        else:
            return None, f"unknown test spec kind: {kind}", None

        # Check disk cache for built JAR + reference JVM result
        cache_inputs = list(src_files) + ([resources_dir] if resources_dir else [])
        extra_key = f"{test_id}|{self.javac_ver}|{self.args.javac_release or ''}|{main_class}|{'|'.join(str(d) for d in dep_jars)}|{run_args}"
        ckey = hashlib.sha256(extra_key.encode()).hexdigest()[:12] + "_" + hash_files(cache_inputs)
        safe_id = re.sub(r"[^A-Za-z0-9_.-]+", "_", test_id)
        cache_entry = self.jar_cache_dir / f"{safe_id}_{ckey}"
        meta_path = cache_entry / "ref_meta.json"

        if not self.args.no_jar_cache and meta_path.is_file():
            try:
                meta = json.loads(meta_path.read_text(encoding="utf-8"))
                app_jar = Path(meta["app_jar"])
                if app_jar.is_file() and all(Path(p).is_file() for p in meta.get("dep_jars", [])):
                    return meta, None, None
            except Exception:
                pass

        # Build JAR(s) fresh
        build_dir = cache_entry if not self.args.no_jar_cache else workdir / "jar_build"
        tmp_build = workdir / "jar_stage"
        cls_dir = tmp_build / "classes"
        cls_dir.mkdir(parents=True, exist_ok=True)
        build_dir.mkdir(parents=True, exist_ok=True)

        app_jar = build_dir / "app.jar"
        extra_dep_jars = [str(d) for d in dep_jars]

        if kind == "kotlin_jar":
            # Compile Kotlin via mcj (K2 runner) -> .class -> .jar.
            # Leave JAVA_HOME unset/as-is so mcj auto-selects a K2-compatible JDK (17-21).
            cmd = [str(self.mcj_bin), "--no-android", "-d", str(cls_dir)] + [str(s) for s in src_files]
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
            if r.returncode != 0:
                return None, None, f"mcj kotlin compile failed: {r.stderr.strip()[:200]}"
            create_jar(app_jar, cls_dir, main_class=main_class)
        elif kind == "multi_jar_cp":
            lib_cls = tmp_build / "lib_classes"
            app_cls = tmp_build / "app_classes"
            lib_cls.mkdir(parents=True, exist_ok=True)
            app_cls.mkdir(parents=True, exist_ok=True)
            lib_jar = build_dir / "lib.jar"
            lib_srcs = [str(SCRIPT_DIR / s) for s in spec["lib_sources"]]
            app_srcs = [str(SCRIPT_DIR / s) for s in spec["app_sources"]]
            jc_base = ["javac", "-encoding", "UTF-8"]
            if self.args.javac_release:
                jc_base += ["--release", str(self.args.javac_release)]
            r1 = subprocess.run(jc_base + ["-d", str(lib_cls)] + lib_srcs, capture_output=True, text=True, timeout=30)
            if r1.returncode != 0:
                return None, None, f"javac lib failed: {strip_java_opts_noise(r1.stderr)[:200]}"
            create_jar(lib_jar, lib_cls)
            r2 = subprocess.run(jc_base + ["-cp", str(lib_jar), "-d", str(app_cls)] + app_srcs,
                                capture_output=True, text=True, timeout=30)
            if r2.returncode != 0:
                return None, None, f"javac app failed: {strip_java_opts_noise(r2.stderr)[:200]}"
            create_jar(app_jar, app_cls, main_class=main_class, class_path="lib.jar")
            extra_dep_jars = [str(lib_jar)]
        else:
            jc = ["javac", "-encoding", "UTF-8", "-d", str(cls_dir)]
            if self.args.javac_release:
                jc += ["--release", str(self.args.javac_release)]
            if dep_jars:
                jc += ["-cp", os.pathsep.join(str(d) for d in dep_jars)]
            jc += [str(s) for s in src_files]
            r = subprocess.run(jc, capture_output=True, text=True, timeout=30)
            if r.returncode != 0:
                return None, None, f"javac failed: {strip_java_opts_noise(r.stderr)[:240]}"
            create_jar(app_jar, cls_dir, main_class=main_class, resources_dir=resources_dir)

        # Execute on reference OpenJDK `java`
        if mode == "single_jar":
            jcmd = ["java", "-jar", str(app_jar)] + run_args
        elif mode == "multi_jar_cp":
            jcmd = ["java", "-jar", str(app_jar)] + run_args
        else:
            cp = os.pathsep.join([str(app_jar)] + extra_dep_jars)
            jcmd = ["java", "-cp", cp, main_class] + run_args

        ref_cwd = workdir / "ref_cwd"
        ref_cwd.mkdir(parents=True, exist_ok=True)
        t0 = time.perf_counter()
        try:
            jr = subprocess.run(jcmd, cwd=ref_cwd, capture_output=True, text=True, timeout=spec.get("timeout_sec", self.args.run_timeout))
        except subprocess.TimeoutExpired:
            return None, None, "reference OpenJDK timed out"
        ref_ms = (time.perf_counter() - t0) * 1000.0

        if jr.returncode != 0:
            err = strip_java_opts_noise(jr.stderr)[:240]
            return None, None, f"reference OpenJDK exited {jr.returncode}: {err}"

        meta = {
            "app_jar": str(app_jar),
            "dep_jars": extra_dep_jars,
            "mode": mode,
            "main_class": main_class,
            "ref_rc": jr.returncode,
            "ref_stdout": jr.stdout,
            "ref_run_ms": round(ref_ms, 2),
        }
        if not self.args.no_jar_cache:
            tmp_meta = cache_entry / f"ref_meta.{os.getpid()}.tmp"
            tmp_meta.write_text(json.dumps(meta), encoding="utf-8")
            os.replace(tmp_meta, meta_path)
        return meta, None, None

    def run_one(self, suite: str, spec: dict) -> TestResult:
        test_id = spec["id"]
        tags = spec.get("tags", [])
        run_args = spec.get("args", [])
        run_timeout = spec.get("timeout_sec", self.args.run_timeout)
        compile_timeout = spec.get("compile_timeout_sec", self.args.compile_timeout)
        workdir = Path(tempfile.mkdtemp(prefix="mcj_spec_"))
        try:
            meta, skip_reason, ref_fail = self.prepare_test_bundle(suite, spec, workdir)
            if skip_reason:
                return TestResult(test_id=test_id, suite=suite, status="SKIP", detail=skip_reason, tags=tags)
            if ref_fail:
                return TestResult(test_id=test_id, suite=suite, status="REF_JVM_FAIL", detail=ref_fail, root_cause=ref_fail, tags=tags)

            app_jar = meta["app_jar"]
            dep_jars = meta["dep_jars"]
            mode = meta["mode"]
            main_class = meta["main_class"]
            ref_rc = meta["ref_rc"]
            ref_out = meta["ref_stdout"]
            ref_ms = meta["ref_run_ms"]

            native_bin = workdir / "aot_bin"
            cmd = [str(self.mcj_bin), "aot", f"-O{self.args.opt}"]
            if self.args.gc:
                cmd += [f"--gc={self.args.gc}"]
            for extra_flag in (self.args.aot_flag or []):
                cmd.append(extra_flag)
            cmd.append(app_jar)
            if mode in ("multi_jar_cp", "multi_jar_cp_explicit"):
                cmd += ["-cp", os.pathsep.join(dep_jars)]
            elif mode == "multi_jar_pos":
                cmd += dep_jars
            # Omit --main when explicitly testing MANIFEST.MF auto-detection or standard single-main JARs
            # Pass --main for multi-JAR third-party bundles or explicit multi-main tests (e.g. OmnibusPureMain)
            explicit_main = (
                self.args.always_pass_main
                or mode in ("multi_jar_pos", "multi_jar_cp_explicit")
                or bool(spec.get("extra_sources"))
            ) and not spec.get("test_manifest_auto_main", False)
            if explicit_main:
                cmd += ["--main", main_class]
            if self.args.keep_artifacts and self.keep_ir_flag:
                cmd += [self.keep_ir_flag]
            cmd += ["-o", str(native_bin)]

            t0 = time.perf_counter()
            try:
                cr = subprocess.run(cmd, capture_output=True, text=True, timeout=compile_timeout)
            except subprocess.TimeoutExpired:
                return TestResult(
                    test_id=test_id, suite=suite, status="TIMEOUT",
                    detail=f"mcj aot timed out after {compile_timeout}s",
                    root_cause=f"timeout: aot_compile (>{compile_timeout}s)",
                    ref_rc=ref_rc, compile_ms=compile_timeout * 1000.0, ref_run_ms=ref_ms, tags=tags,
                )
            compile_ms = (time.perf_counter() - t0) * 1000.0

            if cr.returncode != 0 or not native_bin.is_file():
                combined = (cr.stderr + "\n" + cr.stdout).strip()
                bucket, cause = classify_compile_failure(combined, cr.returncode)
                self._maybe_save_artifacts(test_id, workdir, combined, ref_out, "")
                return TestResult(
                    test_id=test_id, suite=suite, status=bucket,
                    detail=strip_java_opts_noise(combined)[:500],
                    root_cause=cause, ref_rc=ref_rc, compile_ms=round(compile_ms, 2),
                    ref_run_ms=ref_ms, tags=tags,
                )

            # Execute compiled native binary in an isolated temp cwd
            aot_cwd = workdir / "aot_cwd"
            aot_cwd.mkdir(parents=True, exist_ok=True)
            t1 = time.perf_counter()
            try:
                nr = subprocess.run([str(native_bin)] + run_args, cwd=aot_cwd, capture_output=True, text=True, timeout=run_timeout)
            except subprocess.TimeoutExpired:
                return TestResult(
                    test_id=test_id, suite=suite, status="TIMEOUT",
                    detail=f"native binary timed out after {run_timeout}s",
                    root_cause=f"timeout: native_run (>{run_timeout}s)",
                    ref_rc=ref_rc, compile_ms=round(compile_ms, 2),
                    ref_run_ms=ref_ms, aot_run_ms=run_timeout * 1000.0, tags=tags,
                )
            aot_ms = (time.perf_counter() - t1) * 1000.0

            cmp_ref_out = ref_out
            cmp_aot_out = nr.stdout
            for pattern, repl in spec.get("normalize_patterns", []):
                cmp_ref_out = re.sub(pattern, repl, cmp_ref_out)
                cmp_aot_out = re.sub(pattern, repl, cmp_aot_out)

            if nr.returncode == ref_rc and cmp_aot_out == cmp_ref_out:
                return TestResult(
                    test_id=test_id, suite=suite, status="PASS",
                    ref_rc=ref_rc, aot_rc=nr.returncode,
                    compile_ms=round(compile_ms, 2), ref_run_ms=ref_ms,
                    aot_run_ms=round(aot_ms, 2), tags=tags,
                )

            bucket, cause = classify_runtime_failure(ref_rc, cmp_ref_out, nr.returncode, cmp_aot_out, nr.stderr)
            detail = f"{cause}\nstderr: {strip_java_opts_noise(nr.stderr)[:300]}" if nr.stderr.strip() else cause
            self._maybe_save_artifacts(test_id, workdir, nr.stderr, ref_out, nr.stdout)
            return TestResult(
                test_id=test_id, suite=suite, status=bucket,
                detail=detail[:500], root_cause=cause,
                ref_rc=ref_rc, aot_rc=nr.returncode,
                compile_ms=round(compile_ms, 2), ref_run_ms=ref_ms,
                aot_run_ms=round(aot_ms, 2), tags=tags,
            )
        finally:
            shutil.rmtree(workdir, ignore_errors=True)

    def _maybe_save_artifacts(self, test_id: str, workdir: Path, err_log: str, ref_out: str, aot_out: str):
        if not self.args.keep_artifacts:
            return
        safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", test_id)
        dst = Path(self.args.keep_artifacts) / safe
        dst.mkdir(parents=True, exist_ok=True)
        (dst / "error.log").write_text(err_log, encoding="utf-8", errors="replace")
        (dst / "ref.stdout").write_text(ref_out, encoding="utf-8", errors="replace")
        (dst / "aot.stdout").write_text(aot_out, encoding="utf-8", errors="replace")
        for f in ("aot_bin.ll", "aot_bin.cpp", "aot_bin"):
            src = workdir / f
            if src.is_file():
                shutil.copy2(src, dst / f)


def parse_suites(args) -> list[str]:
    if args.all:
        return list(ALL_SUITES)
    selected = []
    for item in (args.suite or []):
        for s in item.split(","):
            s = s.strip()
            if s:
                if s not in ALL_SUITES:
                    print(f"Unknown suite '{s}'. Valid suites: {', '.join(ALL_SUITES)}", file=sys.stderr)
                    sys.exit(2)
                if s not in selected:
                    selected.append(s)
    if not selected:
        selected = ["art-core", "art-opcodes"]
    return selected


def print_summary(results: list[TestResult], suites: list[str], wall_s: float, show_causes: bool, verbose: bool):
    if verbose:
        print("\n=== Detailed Non-Passing Results ===")
        for r in results:
            if r.status != "PASS":
                print(f"  [{r.status:16s}] {r.test_id:50s} {r.root_cause or r.detail[:100]}")

    print("\n=== Conformance Pass/Fail Matrix ===")
    hdr = f"{'Suite':18s} {'Total':>5s} {'PASS':>5s} {'AOT_F':>5s} {'CXX_F':>5s} {'CRASH':>5s} {'DIFF':>5s} {'TIME':>5s} {'SKIP':>5s} {'Pass%':>7s}"
    print(hdr)
    print("-" * len(hdr))

    by_suite = defaultdict(list)
    for r in results:
        by_suite[r.suite].append(r)

    tot = Counter()
    for s in suites:
        sres = by_suite.get(s, [])
        c = Counter(r.status for r in sres)
        tot.update(c)
        eff = len(sres) - c["SKIP"]
        pct = (100.0 * c["PASS"] / eff) if eff > 0 else 0.0
        print(
            f"{s:18s} {len(sres):5d} {c['PASS']:5d} {c['AOT_COMPILE_FAIL']:5d} "
            f"{c['CXX_COMPILE_FAIL']:5d} {c['RUNTIME_CRASH']:5d} {c['OUTPUT_MISMATCH']:5d} "
            f"{c['TIMEOUT']:5d} {c['SKIP']:5d} {pct:6.1f}%"
        )

    print("-" * len(hdr))
    eff_all = len(results) - tot["SKIP"]
    pct_all = (100.0 * tot["PASS"] / eff_all) if eff_all > 0 else 0.0
    print(
        f"{'TOTAL':18s} {len(results):5d} {tot['PASS']:5d} {tot['AOT_COMPILE_FAIL']:5d} "
        f"{tot['CXX_COMPILE_FAIL']:5d} {tot['RUNTIME_CRASH']:5d} {tot['OUTPUT_MISMATCH']:5d} "
        f"{tot['TIMEOUT']:5d} {tot['SKIP']:5d} {pct_all:6.1f}%"
    )
    if tot["REF_JVM_FAIL"]:
        print(f"WARNING: {tot['REF_JVM_FAIL']} test(s) failed on reference OpenJDK!")
    print(f"Wall time: {wall_s:.2f}s ({len(results)} tests)")

    passing = [r.test_id for r in results if r.status == "PASS"]
    if passing:
        print(f"\nPassing tests ({len(passing)}): {', '.join(passing[:25])}" + (f" ... (+{len(passing)-25} more)" if len(passing) > 25 else ""))

    if show_causes:
        print("\n=== Top Failure Root Causes (by bucket) ===")
        for bucket in ("AOT_COMPILE_FAIL", "CXX_COMPILE_FAIL", "RUNTIME_CRASH", "OUTPUT_MISMATCH", "TIMEOUT"):
            items = [r for r in results if r.status == bucket]
            if not items:
                continue
            print(f"\n[{bucket}] ({len(items)} tests)")
            causes = Counter()
            examples = {}
            for r in items:
                # Normalize identifiers/addresses/line quotes for grouping while keeping readable bucket label
                raw = r.root_cause or "unknown"
                norm = re.sub(r"0x[0-9a-fA-F]+", "0xADDR", raw)
                norm = re.sub(r"‘[^’]+’", "‘SYM’", norm)
                if raw.startswith("line "):
                    norm = re.sub(r"^line \d+:.*$", "stdout line mismatch", raw)
                else:
                    norm = re.sub(r"'[^']+'", "'SYM'", norm)
                causes[norm] += 1
                examples.setdefault(norm, []).append((r.test_id, raw))
            for norm, cnt in causes.most_common(12):
                ex_list = ", ".join(x[0] for x in examples[norm][:3])
                label = norm if cnt > 1 and norm == "stdout line mismatch" else examples[norm][0][1]
                extra = f" (sample: {examples[norm][0][1][:85]})" if label == "stdout line mismatch" else ""
                print(f"  {cnt:4d}x  {label[:115]}{extra}")
                print(f"         e.g. {ex_list}")


def main():
    ap = argparse.ArgumentParser(description="Differential Android ART & OpenJDK conformance runner for mcj aot.")
    ap.add_argument("--suite", action="append", help=f"Suite(s) to run: {', '.join(ALL_SUITES)}")
    ap.add_argument("--all", action="store_true", help="Run all 6 conformance suites")
    ap.add_argument("--filter", help="Regex filter on test id (or #tag to filter by tag)")
    ap.add_argument("-j", "--jobs", type=int, default=min(16, os.cpu_count() or 4), help="Parallel workers")
    ap.add_argument("--mcj", default=str(REPO_ROOT / "build" / "mcj"), help="Path to mcj binary")
    ap.add_argument("--cache-dir", default=str(DEFAULT_CACHE_DIR), help="External suite & JAR cache dir")
    ap.add_argument("--fetch", action="store_true", help="Auto-fetch/verify cached suites via setup_suites.py first")
    ap.add_argument("--opt", type=int, choices=[0, 1, 2, 3], default=1, help="mcj aot -O<n> level (default: 1)")
    ap.add_argument("--gc", choices=["stw", "none"], default=None, help="Forward --gc=<mode> to mcj aot")
    ap.add_argument("--aot-flag", action="append", default=[], help="Extra flag to forward to mcj aot (repeatable)")
    ap.add_argument("--javac-release", type=int, default=None, help="Optional javac --release N")
    ap.add_argument("--compile-timeout", type=int, default=30, help="Seconds per mcj aot compile")
    ap.add_argument("--run-timeout", type=int, default=10, help="Seconds per test execution")
    ap.add_argument("--no-jar-cache", action="store_true", help="Rebuild JARs and re-run reference OpenJDK without disk cache")
    ap.add_argument("--always-pass-main", action="store_true", help="Always pass --main to mcj aot (except manifest test)")
    ap.add_argument("--keep-artifacts", help="Directory to keep failing test logs/.cpp/binaries")
    ap.add_argument("--json", help="Write full machine-readable JSON report to path")
    ap.add_argument("-v", "--verbose", action="store_true", help="Print every non-passing test result")
    ap.add_argument("--no-root-causes", action="store_true", help="Skip grouped root-cause breakdown")
    ap.add_argument("--report-only", action="store_true", help="Exit 0 even when tests fail")
    args = ap.parse_args()

    suites = parse_suites(args)

    if args.fetch:
        subprocess.check_call([sys.executable, str(SCRIPT_DIR / "setup_suites.py"), "--cache-dir", args.cache_dir])

    if not Path(args.mcj).is_file():
        print(f"ERROR: mcj binary not found at {args.mcj}. Build with `make build` or pass --mcj.", file=sys.stderr)
        sys.exit(2)

    # Load test specs from selected manifests
    work_items: list[tuple[str, dict]] = []
    for s in suites:
        mpath = MANIFEST_DIR / f"{s}.json"
        data = json.loads(mpath.read_text(encoding="utf-8"))
        for spec in data.get("tests", []):
            if args.filter:
                if args.filter.startswith("#"):
                    tag = args.filter[1:]
                    if tag not in spec.get("tags", []):
                        continue
                elif not re.search(args.filter, spec["id"], re.IGNORECASE):
                    continue
            work_items.append((s, spec))

    if not work_items:
        print("No tests matched selection.", file=sys.stderr)
        sys.exit(2)

    runner = SpecRunner(args)
    print(f"Running {len(work_items)} tests across {', '.join(suites)} (jobs={args.jobs}, mcj={args.mcj}, -O{args.opt})...")

    t_wall = time.perf_counter()
    results: list[TestResult] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        futs = [ex.submit(runner.run_one, s, spec) for s, spec in work_items]
        for fut in futs:
            results.append(fut.result())
    wall_s = time.perf_counter() - t_wall

    print_summary(results, suites, wall_s, show_causes=not args.no_root_causes, verbose=args.verbose)

    if args.json:
        out_p = Path(args.json)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        payload = {
            "mcj": str(Path(args.mcj).resolve()),
            "javac": runner.javac_ver,
            "opt": args.opt,
            "gc": args.gc,
            "aot_flags": list(args.aot_flag or []),
            "suites": suites,
            "wall_seconds": round(wall_s, 3),
            "counts": dict(Counter(r.status for r in results)),
            "results": [asdict(r) for r in results],
        }
        out_p.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"\nWrote JSON report -> {out_p}")

    failed = any(r.status not in ("PASS", "SKIP") for r in results)
    sys.exit(0 if (args.report_only or not failed) else 1)


if __name__ == "__main__":
    main()
