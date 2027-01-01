#!/usr/bin/env bash
# Smoke test: AOT-compile Android manifest-merger (com.android.manifmerger.Merger)
# via --jdk-home with Xerces DOM/SAX JAXP --keep roots, then verify against host JDK:
#   1. 3-manifest merge (main + 2 library manifests, uses-permission deduplication,
#      tools:node="remove", tools:replace, relative component expansion,
#      ${applicationId} via --property PACKAGE=..., custom --placeholder values,
#      --remove-tools-declarations) matches exit 0 and byte-exact merged XML.
#   2. Conflicting attribute merge matches non-zero exit code and exact diagnostic.
#   3. Missing --main manifest exits non-zero.
#
# Skips cleanly (exit 0) when JDK 23+ (with jmods/java.xml.jmod) or
# MANIFEST_MERGER_JAR is absent. Override paths via env vars:
#   JDK_HOME, JAVA_HOME, MANIFEST_MERGER_JAR, MANIFEST_MERGER_BIN,
#   MCJ, MCJ_JOBS, MCJ_CACHE_DIR.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}

jdk=""
major=""
for cand in "${JDK_HOME:-}" "${JAVA_HOME:-}" \
            "/usr/lib/jvm/java-23-openjdk-amd64" \
            "/usr/lib/jvm/java-24-openjdk-amd64" \
            "/usr/lib/jvm/java-25-openjdk-amd64"; do
    if [[ -n "$cand" && -f "$cand/jmods/java.xml.jmod" && -f "$cand/jmods/java.base.jmod" && -x "$cand/bin/java" ]]; then
        ver=$(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$cand/bin/java" -version 2>&1 || true)
        m=$(printf '%s\n' "$ver" | sed -nE 's/.*version "([0-9]+).*/\1/p' | head -n1)
        if [[ -n "$m" && "$m" -ge 23 ]]; then
            jdk="$cand"
            major="$m"
            break
        fi
    fi
done

if [[ -z "$jdk" ]]; then
    echo "SKIP: manifest_merger_smoke (requires JDK 23+ with jmods/java.xml.jmod; set JDK_HOME)"
    exit 0
fi

mm_jar="${MANIFEST_MERGER_JAR:-}"
if [[ -z "$mm_jar" || ! -f "$mm_jar" ]]; then
    echo "SKIP: manifest_merger_smoke (requires MANIFEST_MERGER_JAR pointing to manifest-merger.jar)"
    exit 0
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-mm-smoke.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"
mkdir -p "$t/fx"

cat >"$t/fx/main.xml" <<'XML'
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    xmlns:tools="http://schemas.android.com/tools"
    package="com.example.base">
    <uses-permission android:name="android.permission.INTERNET" />
    <uses-permission android:name="android.permission.ACCESS_FINE_LOCATION" tools:node="remove" />
    <application
        android:name=".App"
        android:label="${appLabel}"
        android:allowBackup="false"
        tools:replace="android:allowBackup">
        <activity
            android:name=".MainActivity"
            android:exported="true">
            <intent-filter>
                <action android:name="android.intent.action.MAIN" />
                <category android:name="android.intent.category.LAUNCHER" />
            </intent-filter>
        </activity>
        <meta-data android:name="com.example.API_HOST" android:value="${apiHost}" />
        <provider
            android:name="com.example.FileProvider"
            android:authorities="${applicationId}.provider"
            android:exported="false" />
    </application>
</manifest>
XML

cat >"$t/fx/lib1.xml" <<'XML'
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="com.example.lib1">
    <uses-permission android:name="android.permission.INTERNET" />
    <uses-permission android:name="android.permission.ACCESS_NETWORK_STATE" />
    <uses-permission android:name="android.permission.ACCESS_FINE_LOCATION" />
    <application android:allowBackup="true">
        <activity android:name=".LibActivity" android:exported="false" />
        <meta-data android:name="com.example.LIB1_VER" android:value="1" />
    </application>
</manifest>
XML

cat >"$t/fx/lib2.xml" <<'XML'
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="com.example.lib2">
    <uses-permission android:name="android.permission.VIBRATE" />
    <application>
        <service android:name=".SyncService" android:exported="false" />
        <meta-data android:name="com.example.LIB2_KEY" android:value="${applicationId}.sync" />
    </application>
</manifest>
XML

cat >"$t/fx/lib_conflict.xml" <<'XML'
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="com.example.conflict">
    <application android:label="ConflictingLabel" />
</manifest>
XML

bin="${MANIFEST_MERGER_BIN:-}"
if [[ -z "$bin" || ! -x "$bin" ]]; then
    bin="$t/manifest_merger_aot"
    nice -n19 "$mcj" aot --main com.android.manifmerger.Merger \
        --jdk-home "$jdk" --no-android --release-version "$major" \
        --gc=stw -O1 -j"${MCJ_JOBS:-4}" \
        --keep com.sun.org.apache.xerces.internal.jaxp.DocumentBuilderFactoryImpl \
        --keep com.sun.org.apache.xerces.internal.jaxp.SAXParserFactoryImpl \
        --keep com.sun.org.apache.xerces.internal.impl.dv.dtd.DTDDVFactoryImpl \
        --keep com.sun.org.apache.xerces.internal.parsers.XIncludeAwareParserConfiguration \
        "$mm_jar" -o "$bin"
fi

jv=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/java" -cp "$mm_jar" com.android.manifmerger.Merger)
common_args=(
    --main "$t/fx/main.xml"
    --libs "$t/fx/lib1.xml:$t/fx/lib2.xml"
    --property PACKAGE=com.example.app
    --property VERSION_CODE=42
    --property VERSION_NAME=1.2.3
    --property MIN_SDK_VERSION=26
    --property TARGET_SDK_VERSION=35
    --placeholder appLabel=DemoApp
    --placeholder apiHost=api.example.org
    --remove-tools-declarations
    --log ERROR
)

# 1. Positive 3-manifest merge: exit 0 + byte-exact XML
if ! "${jv[@]}" "${common_args[@]}" --out "$t/fx/jdk_merged.xml" >"$t/jdk_pos.out" 2>&1; then
    echo "FAIL: JDK manifest merge failed:" >&2; cat "$t/jdk_pos.out" >&2; exit 1
fi
if ! JAVA_HOME="$jdk" "$bin" "${common_args[@]}" --out "$t/fx/aot_merged.xml" >"$t/aot_pos.out" 2>&1; then
    echo "FAIL: AOT manifest merge failed:" >&2; cat "$t/aot_pos.out" >&2; exit 1
fi
if ! diff -u "$t/fx/jdk_merged.xml" "$t/fx/aot_merged.xml"; then
    echo "FAIL: merged XML mismatch" >&2
    exit 1
fi
if ! diff -u "$t/jdk_pos.out" "$t/aot_pos.out"; then
    echo "FAIL: positive merge stdout/stderr mismatch" >&2
    exit 1
fi
grep -q 'com.example.app.provider' "$t/fx/aot_merged.xml"
grep -q 'com.example.app.sync' "$t/fx/aot_merged.xml"
grep -q 'android:allowBackup="false"' "$t/fx/aot_merged.xml"
! grep -q 'ACCESS_FINE_LOCATION' "$t/fx/aot_merged.xml"
echo "PASS: 3-manifest merge byte-exact XML"

# 2. Conflicting attribute merge: matching non-zero exit + diagnostic
conflict_args=(
    --main "$t/fx/main.xml"
    --libs "$t/fx/lib_conflict.xml"
    --property PACKAGE=com.example.app
    --placeholder appLabel=DemoApp
    --placeholder apiHost=api.example.org
    --log ERROR
)
set +e
"${jv[@]}" "${conflict_args[@]}" --out "$t/fx/jdk_bad.xml" >"$t/jdk_bad.out" 2>&1
rc_jdk=$?
JAVA_HOME="$jdk" "$bin" "${conflict_args[@]}" --out "$t/fx/aot_bad.xml" >"$t/aot_bad.out" 2>&1
rc_aot=$?
set -e
if [[ "$rc_jdk" -eq 0 || "$rc_aot" -ne "$rc_jdk" ]]; then
    echo "FAIL: conflict merge exit mismatch (jdk=$rc_jdk, aot=$rc_aot)" >&2
    cat "$t/aot_bad.out" >&2
    exit 1
fi
if ! diff -u "$t/jdk_bad.out" "$t/aot_bad.out"; then
    echo "FAIL: conflict merge diagnostic mismatch" >&2
    exit 1
fi
echo "PASS: conflict merge exit code ($rc_aot) + exact diagnostic"

# 3. Missing main manifest: non-zero exit
set +e
JAVA_HOME="$jdk" "$bin" --main "$t/fx/missing.xml" --out "$t/fx/aot_miss.xml" >"$t/aot_miss.out" 2>&1
rc_miss=$?
set -e
if [[ "$rc_miss" -eq 0 ]]; then
    echo "FAIL: missing main manifest unexpectedly succeeded" >&2
    exit 1
fi
echo "PASS: missing manifest rejected (rc=$rc_miss)"
echo "PASS: manifest_merger_smoke"
