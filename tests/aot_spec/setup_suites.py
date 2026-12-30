#!/usr/bin/env python3
"""Fetch and cache curated Android ART and OpenJDK conformance test suites.

Caches external upstream repositories under ~/.cache/mcj/spec-tests/ using
shallow, blobless sparse checkouts so only the curated test directories are
downloaded (a few MB total) and nothing third-party is ever committed to git.
"""

import argparse
import glob
import json
import os
import subprocess
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
MANIFEST_DIR = SCRIPT_DIR / "manifests"
DEFAULT_CACHE_DIR = Path.home() / ".cache" / "mcj" / "spec-tests"

ART_REPO_URL = "https://android.googlesource.com/platform/art"
OPENJDK_REPO_URL = "https://github.com/openjdk/jdk"


def run_cmd(cmd, cwd=None, check=True):
    return subprocess.run(cmd, cwd=cwd, check=check, text=True)


def load_manifest(name: str) -> dict:
    with open(MANIFEST_DIR / f"{name}.json", "r", encoding="utf-8") as fp:
        return json.load(fp)


def collect_art_paths() -> list[str]:
    paths = set()
    for mname in ("art-core", "art-opcodes"):
        data = load_manifest(mname)
        for t in data.get("tests", []):
            art_test = t.get("art_test")
            if art_test:
                paths.add(f"test/{art_test}")
    return sorted(paths)


def collect_openjdk_paths() -> list[str]:
    dirs = set()
    for mname in ("openjdk-hotspot", "openjdk-lang", "openjdk-util"):
        data = load_manifest(mname)
        for t in data.get("tests", []):
            rel = t.get("path")
            if rel:
                dirs.add(str(Path(rel).parent))
    return sorted(dirs)


def sparse_ensure(repo_dir: Path, url: str, paths: list[str], update: bool = False) -> bool:
    if not paths:
        return True
    missing = [p for p in paths if not (repo_dir / p).exists()]
    if repo_dir.is_dir() and (repo_dir / ".git").exists() and not missing and not update:
        print(f"[setup] {repo_dir.name}: all {len(paths)} curated paths already cached at {repo_dir}")
        return True

    repo_dir.parent.mkdir(parents=True, exist_ok=True)
    if not (repo_dir / ".git").exists():
        print(f"[setup] Cloning {url} (shallow blobless sparse) -> {repo_dir}")
        run_cmd([
            "git", "clone", "--depth=1", "--filter=blob:none",
            "--no-checkout", "--single-branch", url, str(repo_dir)
        ])
        run_cmd(["git", "-C", str(repo_dir), "sparse-checkout", "init", "--cone"])
    elif update:
        print(f"[setup] Updating {repo_dir.name} ...")
        run_cmd(["git", "-C", str(repo_dir), "fetch", "--depth=1", "origin"])
        run_cmd(["git", "-C", str(repo_dir), "reset", "--hard", "FETCH_HEAD"])

    print(f"[setup] Checking out {len(paths)} sparse paths in {repo_dir.name} ...")
    run_cmd(["git", "-C", str(repo_dir), "sparse-checkout", "set"] + paths)
    run_cmd(["git", "-C", str(repo_dir), "checkout", "HEAD"])
    still_missing = [p for p in paths if not (repo_dir / p).exists()]
    if still_missing:
        print(f"[setup] WARNING: {len(still_missing)} paths missing after checkout: {still_missing[:5]}", file=sys.stderr)
        return False
    return True


def find_maven_jar(group: str, artifact: str) -> str | None:
    """Locate a real third-party JAR in local Gradle/mcj/Maven caches."""
    home = Path.home()
    candidates = []

    # 1. Gradle module cache: ~/.gradle/caches/modules-2/files-2.1/<group>/<artifact>/<ver>/<hash>/<artifact>-<ver>.jar
    gradle_base = home / ".gradle" / "caches" / "modules-2" / "files-2.1" / group / artifact
    if gradle_base.is_dir():
        for jar in gradle_base.rglob("*.jar"):
            name = jar.name
            if any(bad in name for bad in ("-sources.", "-javadoc.", "-tests.", "-test-")):
                continue
            if name.startswith(artifact + "-"):
                candidates.append(str(jar))

    # 2. mcj Maven cache & ~/.m2/repository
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
    # Prefer highest version lexicographically (stable & deterministic)
    candidates.sort()
    return candidates[-1]


def report_real_jars():
    data = load_manifest("real-jars")
    found = 0
    missing = []
    for t in data.get("tests", []):
        if t.get("kind") != "maven_jar":
            continue
        deps = t.get("maven_deps", [])
        all_ok = True
        resolved = []
        for dep in deps:
            p = find_maven_jar(dep["group"], dep["artifact"])
            if p:
                resolved.append(os.path.basename(p))
            else:
                all_ok = False
                missing.append(f"{t['id']} ({dep['group']}:{dep['artifact']})")
        if all_ok:
            found += 1
            print(f"  [jar] {t['id']:28s} -> {', '.join(resolved)}")
    print(f"[setup] Local real-world Maven/Gradle JARs discovered: {found} ready, {len(missing)} missing")
    for m in missing:
        print(f"  [missing] {m}")


def main():
    ap = argparse.ArgumentParser(description="Fetch/verify cached ART & OpenJDK spec test suites.")
    ap.add_argument("--cache-dir", type=Path, default=DEFAULT_CACHE_DIR,
                    help=f"Cache directory (default: {DEFAULT_CACHE_DIR})")
    ap.add_argument("--update", action="store_true", help="Pull latest upstream HEAD")
    ap.add_argument("--only", choices=["art", "openjdk", "jars"], help="Only setup one source")
    args = ap.parse_args()

    ok = True
    if args.only in (None, "art"):
        ok &= sparse_ensure(args.cache_dir / "art", ART_REPO_URL, collect_art_paths(), update=args.update)
    if args.only in (None, "openjdk"):
        ok &= sparse_ensure(args.cache_dir / "openjdk", OPENJDK_REPO_URL, collect_openjdk_paths(), update=args.update)
    if args.only in (None, "jars"):
        report_real_jars()

    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
