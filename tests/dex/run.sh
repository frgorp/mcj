#!/usr/bin/env bash
# Offline Android app DEX cache regression. Requires JDK 17+ and SDK 35.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-dex.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="$t/cache"
export MCJ_NATIVE_TOOLS=0
src="$t/app/src/main/java"
out="$t/app/build/mcj/debug"
cache="$out/dex-cache"
mkdir -p "$src" "$t/app/src/main/res"
cat > "$t/mcj.toml" <<'TOML'
[project]
name = "DexProbe"
application_id = "test.dexprobe"
namespace = "test.dexprobe"
compile_sdk = 35
min_sdk = 26
target_sdk = 35
version_code = 1
version_name = "1"
build_config = false
TOML
cat > "$t/app/src/main/AndroidManifest.xml" <<'XML'
<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="test.dexprobe">
  <application android:label="DexProbe"></application>
</manifest>
XML
cat > "$src/Stable.java" <<'JAVA'
package test.dexprobe;
class Stable { static String message() { return "unchanged"; } }
JAVA
edit() {
  echo "package test.dexprobe; class Hot { static int value(int n) { return n + $1; } }" > "$src/Hot.java"
}
verify() {
  "$mcj" build "$t" --offline "$@" > "$t/log"
  "$mcj" dex "$out/classes" "$out/java-classes" -o "$t/full.dex"
  cmp "$out/classes.dex" "$t/full.dex"
}
edit 21
verify
test -s "$cache/index.bin" && test -s "$cache/records.bin"
cp "$out/classes.dex" "$t/before.dex"
edit 22
verify
grep -q 'reused .* and DEX layout' "$t/log"
if cmp -s "$out/classes.dex" "$t/before.dex"; then echo 'stale DEX after edit'; exit 1; fi

# Add a real invokedynamic class. Its synthetic lambda belongs to its record,
# including after a cache hit that forces full pool reconstruction.
cat > "$t/Extra.java" <<'JAVA'
import java.util.function.IntUnaryOperator;
class Extra { static IntUnaryOperator plus(int y) { return x -> x + y; } }
JAVA
javac --release 17 -d "$out/classes" "$t/Extra.java"
edit 23
verify
grep -aFq 'LExtra$$McjDexLambda$' "$out/classes.dex"
echo 'package test.dexprobe; class Hot { static String value() { return "new pool"; } }' > "$src/Hot.java"
verify
grep -aFq 'LExtra$$McjDexLambda$' "$out/classes.dex"
rm "$out/classes/Extra.class"
edit 24
verify
if grep -aFq 'LExtra' "$out/classes.dex"; then echo 'stale deleted class'; exit 1; fi

# Missing, stale and corrupt caches may cost time but cannot change the result.
printf '\377' | dd of="$cache/index.bin" bs=1 seek=7 conv=notrunc status=none
edit 25
verify
truncate -s 5 "$cache/records.bin"
edit 26
verify
edit 27
"$mcj" build "$t" --offline --no-dex > "$t/log"
verify
touch "$cache/sentinel"
verify --clean
test ! -e "$cache/sentinel"
echo 'Incremental DEX cache PASS'
