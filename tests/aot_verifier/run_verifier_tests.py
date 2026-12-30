#!/usr/bin/env python3
"""Comprehensive verification runner for mcj's JVMS §4.10 Pass 3 AOT verifier.

Covers:
  1. Unit & malformed-bytecode negative tests (--unit, optional --asan)
  2. All cached tests/aot_spec/ suites (276 tests incl. 15 real-jars)
  3. SDK JARs (apksigner.jar, d8.jar D8/R8/ALL) and JDK java.base.jmod
  4. mcj-javac outputs (tests/fixtures/*, tests/javac/fixtures/*, and spec Java sources)
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SPEC_CACHE = Path.home() / ".cache" / "mcj" / "spec-tests"
MANIFEST_DIR = REPO / "tests" / "aot_spec" / "manifests"
SUITES = ["art-core", "art-opcodes", "openjdk-hotspot", "openjdk-lang", "openjdk-util", "real-jars"]

SRCS = [
    "tests/aot_verifier/test_aot_verifier.cpp",
    "src/native/aot_verifier.cpp",
    "src/native/aot_loader.cpp",
    "src/classpath/class_reader.cpp",
    "src/classpath/classpath.cpp",
    "src/classpath/zip_reader.cpp",
    "src/common/util.cpp",
    "src/common/sha1.cpp",
]


def detect_java_home() -> str:
    jh = os.environ.get("JAVA_HOME", "")
    if jh and (Path(jh) / "jmods" / "java.base.jmod").is_file():
        return jh
    jc = shutil.which("javac") or shutil.which("java")
    if jc:
        cand = Path(jc).resolve().parent.parent
        if (cand / "jmods" / "java.base.jmod").is_file():
            return str(cand)
    return jh


def detect_sdk() -> Path | None:
    for env in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        v = os.environ.get(env)
        if v and Path(v).is_dir():
            return Path(v)
    for cand in (
        Path.home() / ".cache" / "classicmaclauncher-sdk",
        Path.home() / "Android" / "Sdk",
    ):
        if cand.is_dir():
            return cand
    return None


def build_binary(out_bin: Path, obj_dir: Path, asan: bool = False) -> None:
    obj_dir.mkdir(parents=True, exist_ok=True)
    cxx = shutil.which("g++") or shutil.which("clang++") or "g++"
    flags = [
        cxx, "-std=c++20",
        "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-missing-field-initializers",
        f"-I{REPO / 'src'}",
    ]
    if asan:
        flags += ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    else:
        flags += ["-O3", "-march=native", "-DNDEBUG"]

    objs: list[Path] = []
    to_compile: list[tuple[Path, Path]] = []
    for rel in SRCS:
        src = REPO / rel
        obj = obj_dir / (src.name + ".o")
        objs.append(obj)
        # Always rebuild verifier & test driver; cache support objects unless source is newer
        force = rel in ("src/native/aot_verifier.cpp", "tests/aot_verifier/test_aot_verifier.cpp")
        if force or not obj.exists() or obj.stat().st_mtime < src.stat().st_mtime:
            to_compile.append((src, obj))

    def compile_one(pair: tuple[Path, Path]) -> None:
        src, obj = pair
        cmd = flags + ["-c", str(src), "-o", str(obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"compile failed for {src}:\n{r.stderr}")

    if to_compile:
        with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
            list(ex.map(compile_one, to_compile))

    link_flags = [cxx]
    if asan:
        link_flags += ["-fsanitize=address,undefined"]
    else:
        link_flags += ["-O3"]
    link_cmd = link_flags + [str(o) for o in objs] + ["-lz", "-pthread", "-o", str(out_bin)]
    r = subprocess.run(link_cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"link failed:\n{r.stderr}")


def collect_spec_entries() -> list[tuple[str, str, str, str, str]]:
    """Return latest built_jar entry for each of the 276 manifest tests."""
    built = SPEC_CACHE / "built_jars"
    if not built.is_dir():
        return []
    # Index dirs by normalized prefix `<suite>_<name>_` picking newest app.jar
    by_prefix: dict[str, list[Path]] = {}
    for d in built.iterdir():
        if not d.is_dir():
            continue
        meta = d / "ref_meta.json"
        if not meta.is_file():
            continue
        parts = d.name.rsplit("_", 2)
        if len(parts) == 3:
            by_prefix.setdefault(parts[0], []).append(d)

    entries: list[tuple[str, str, str, str, str]] = []
    missing: list[str] = []
    for suite in SUITES:
        mf = MANIFEST_DIR / f"{suite}.json"
        if not mf.is_file():
            continue
        data = json.loads(mf.read_text())
        for t in data.get("tests", []):
            tid = t["id"]
            # Mirror run_spec_tests.py cache key sanitization
            safe = "".join(c if (c.isalnum() or c in "-_") else "_" for c in tid)
            cands = by_prefix.get(safe, [])
            if not cands:
                # Some keys use suite_lastseg
                alt = tid.replace("/", "_").replace(".", "_")
                cands = by_prefix.get(alt, [])
            if not cands:
                missing.append(tid)
                continue
            best = max(cands, key=lambda p: (p / "ref_meta.json").stat().st_mtime)
            meta = json.loads((best / "ref_meta.json").read_text())
            app_jar = meta.get("app_jar", str(best / "app.jar"))
            if not Path(app_jar).is_file():
                missing.append(tid)
                continue
            deps = [str(p) for p in meta.get("dep_jars", []) if Path(p).is_file()]
            main_cls = meta.get("main_class", "")
            # Also add lib.jar if present alongside app.jar
            lib_jar = best / "lib.jar"
            if lib_jar.is_file() and str(lib_jar) not in deps:
                deps.append(str(lib_jar))
            entries.append((tid, app_jar, ";".join(deps), main_cls, "0"))
    if missing:
        print(f"  (note: {len(missing)} manifest tests not in built_jars cache: {missing[:5]})")
    return entries


def collect_javac_spec_sources() -> list[tuple[str, list[Path]]]:
    """Return single/multi-file Java sources for the 261 mcj-javac spec tests."""
    out: list[tuple[str, list[Path]]] = []
    for suite in ("art-core", "art-opcodes", "openjdk-hotspot", "openjdk-lang", "openjdk-util"):
        mf = MANIFEST_DIR / f"{suite}.json"
        if not mf.is_file():
            continue
        data = json.loads(mf.read_text())
        for t in data.get("tests", []):
            tid = t["id"]
            if "art_test" in t:
                src_dir = SPEC_CACHE / "art" / "test" / t["art_test"] / "src"
                if src_dir.is_dir():
                    files = sorted(src_dir.rglob("*.java"))
                    if files:
                        out.append((tid, files))
            elif "path" in t:
                f = SPEC_CACHE / "openjdk" / t["path"]
                files = [f] if f.is_file() else []
                for ex in t.get("extra_sources", []):
                    ef = SPEC_CACHE / "openjdk" / ex
                    if ef.is_file():
                        files.append(ef)
                if files:
                    out.append((tid, files))
    return out


def run_cmd(cmd: list[str], env: dict[str, str] | None = None, check: bool = False) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, env=env, capture_output=True, text=True, check=check)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--asan", action="store_true", help="Also run unit tests under ASan+UBSan")
    ap.add_argument("--mcj", default=str(REPO / "build" / "mcj"), help="Path to mcj binary")
    ap.add_argument("--skip-javac-spec", action="store_true")
    ap.add_argument("--skip-sdk", action="store_true")
    args = ap.parse_args()

    tmp_root = Path(tempfile.mkdtemp(prefix="mcj_aot_verifier_"))
    bin_path = Path("/tmp/test_aot_verifier")
    obj_dir = Path("/tmp/aot_ver_obj")
    jh = detect_java_home()
    env = os.environ.copy()
    if jh:
        env["JAVA_HOME"] = jh

    failures = 0
    try:
        print("=== 1. Build test_aot_verifier (-O3 -Wall -Wextra -Werror) ===")
        t0 = time.monotonic()
        build_binary(bin_path, obj_dir, asan=False)
        print(f"Built OK (0 warnings) in {(time.monotonic() - t0)*1000:.1f} ms")

        print("\n=== 2. Unit & malformed-bytecode negative tests ===")
        r = run_cmd([str(bin_path), "--unit"], env=env)
        print(r.stdout.strip())
        if r.stderr.strip():
            print(r.stderr.strip())
        if r.returncode != 0:
            failures += 1

        if args.asan:
            print("\n=== 2b. Unit tests under ASan+UBSan ===")
            asan_bin = Path("/tmp/test_aot_verifier_asan")
            build_binary(asan_bin, Path("/tmp/aot_ver_obj_asan"), asan=True)
            aenv = env.copy()
            aenv["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
            aenv["ASAN_OPTIONS"] = "detect_leaks=0"
            r = run_cmd([str(asan_bin), "--unit"], env=aenv)
            print(r.stdout.strip())
            if r.stderr.strip():
                print(r.stderr.strip())
            if r.returncode != 0:
                failures += 1

        print("\n=== 3. tests/aot_spec/ cached suites (tree-shaken & --all on real-jars) ===")
        entries = collect_spec_entries()
        if entries:
            tsv = tmp_root / "spec.tsv"
            with tsv.open("w") as f:
                for row in entries:
                    f.write("\t".join(row) + "\n")
            r = run_cmd([str(bin_path), "--batch", str(tsv), "--quiet"], env=env)
            print(r.stdout.strip())
            if r.returncode != 0:
                failures += 1

            # Also verify every real-jar dependency JAR in full (--all)
            real_rows = []
            seen_deps: set[str] = set()
            for tid, app_jar, deps_s, main_cls, _ in entries:
                if tid.startswith("real-jars/"):
                    real_rows.append((tid + " [ALL]", app_jar, deps_s, main_cls, "1"))
                    for dj in (deps_s.split(";") if deps_s else []):
                        if dj not in seen_deps:
                            seen_deps.add(dj)
                            real_rows.append((f"dep:{Path(dj).name}", dj, "", "", "1"))
            rtsv = tmp_root / "real_all.tsv"
            with rtsv.open("w") as f:
                for row in real_rows:
                    f.write("\t".join(row) + "\n")
            r = run_cmd([str(bin_path), "--batch", str(rtsv), "--quiet"], env=env)
            print("real-jars (--all):", r.stdout.strip())
            if r.returncode != 0:
                failures += 1
        else:
            print("SKIP: no built_jars cache found")

        if not args.skip_sdk:
            print("\n=== 4. SDK JARs & JDK java.base.jmod ===")
            sdk = detect_sdk()
            if sdk:
                bt_dirs = sorted((sdk / "build-tools").glob("*"))
                if bt_dirs:
                    lib = bt_dirs[-1] / "lib"
                    for label, extra in [
                        ("apksigner.jar", ["--all", str(lib / "apksigner.jar")]),
                        ("d8.jar:D8", ["--main", "com.android.tools.r8.D8", str(lib / "d8.jar")]),
                        ("d8.jar:R8", ["--main", "com.android.tools.r8.R8", str(lib / "d8.jar")]),
                        ("d8.jar:ALL", ["--all", str(lib / "d8.jar")]),
                    ]:
                        if Path(extra[-1]).is_file():
                            r = run_cmd([str(bin_path), "--verify", "--label", label] + extra, env=env)
                            print(r.stdout.strip())
                            if r.returncode != 0:
                                failures += 1
            if jh and (Path(jh) / "jmods" / "java.base.jmod").is_file():
                r = run_cmd([str(bin_path), "--verify", "--raw-archive", "--label", "java.base.jmod",
                             str(Path(jh) / "jmods" / "java.base.jmod")], env=env)
                print(r.stdout.strip())
                if r.returncode != 0:
                    failures += 1

        mcj = Path(args.mcj)
        if mcj.is_file():
            print("\n=== 5. mcj-javac & Kotlin frontend outputs ===")
            jtsv = tmp_root / "mcj_javac.tsv"
            rows: list[tuple[str, str, str, str, str]] = []
            # tests/fixtures/CoreTest, OopAndLambdaTest, KotlinCoreTest, SampleAndroidActivity
            fixtures: list[tuple[str, list[Path], list[str]]] = [
                ("fixture/CoreTest", [REPO / "tests/fixtures/CoreTest.java"], ["--no-android"]),
                ("fixture/OopAndLambdaTest", [REPO / "tests/fixtures/OopAndLambdaTest.java"], ["--no-android"]),
                ("fixture/KotlinCoreTest", [REPO / "tests/fixtures/KotlinCoreTest.kt"], ["--no-android"]),
            ]
            sdk = detect_sdk()
            if sdk:
                ajars = sorted((sdk / "platforms").glob("android-*/android.jar"))
                if ajars:
                    fixtures.append(("fixture/SampleAndroidActivity",
                                     [REPO / "tests/fixtures/SampleAndroidActivity.java"],
                                     ["--no-android", "-cp", str(ajars[-1])]))
            for jf in sorted((REPO / "tests/javac/fixtures").glob("*.java")):
                fixtures.append((f"javac/{jf.stem}", [jf], ["--no-android"]))

            comp_fail = 0
            for idx, (label, files, extra) in enumerate(fixtures):
                od = tmp_root / f"fix_{idx}"
                od.mkdir()
                r = run_cmd([str(mcj)] + extra + ["-d", str(od)] + [str(p) for p in files], env=env)
                if r.returncode != 0:
                    print(f"COMPILE_FAIL {label}: {r.stderr.strip()[:200]}")
                    comp_fail += 1
                    continue
                rows.append((label, str(od), "", "", "1"))

            with jtsv.open("w") as f:
                for row in rows:
                    f.write("\t".join(row) + "\n")
            r = run_cmd([str(bin_path), "--batch", str(jtsv), "--quiet"], env=env)
            print(r.stdout.strip())
            if r.returncode != 0 or comp_fail:
                failures += 1

            if not args.skip_javac_spec:
                print("\n=== 6. mcj-javac compiled spec outputs ===")
                specs = collect_javac_spec_sources()
                spec_rows: list[tuple[str, str, str, str, str]] = []
                compiled_ok = 0

                def compile_spec(item: tuple[int, str, list[Path]]) -> tuple[str, str] | None:
                    idx, tid, files = item
                    od = tmp_root / f"jspec_{idx}"
                    od.mkdir()
                    r = run_cmd([str(mcj), "--no-android", "-d", str(od)] + [str(p) for p in files], env=env)
                    if r.returncode == 0 and any(od.rglob("*.class")):
                        return (tid, str(od))
                    return None

                with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
                    for res in ex.map(compile_spec, [(i, t, f) for i, (t, f) in enumerate(specs)]):
                        if res:
                            compiled_ok += 1
                            spec_rows.append((res[0], res[1], "", "", "1"))

                print(f"mcj-javac compiled {compiled_ok}/{len(specs)} spec tests")
                stsv = tmp_root / "mcj_jspec.tsv"
                with stsv.open("w") as f:
                    for row in spec_rows:
                        f.write("\t".join(row) + "\n")
                r = run_cmd([str(bin_path), "--batch", str(stsv), "--quiet"], env=env)
                print(r.stdout.strip())
                if r.returncode != 0:
                    failures += 1
        else:
            print(f"\nSKIP mcj-javac checks: {mcj} not built")

        print(f"\n=== OVERALL: {'PASS' if failures == 0 else f'FAIL ({failures} sections failed)'} ===")
        return 0 if failures == 0 else 1
    finally:
        shutil.rmtree(tmp_root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
