#!/usr/bin/env bash
# A large synthetic class hierarchy without a K2 dependency or native linking.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-table-caps.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$t/cache}
cd "$t"
python3 - <<'PY'
from pathlib import Path
import os, subprocess, zipfile

# Four implementations per signature. The sparse selector comes first to
# distinguish a density rejection from the total budget being exhausted.
methods = [f'm{i}' for i in range(1025)]
for i in (0, 1, 2, 8191, 9000):
    names = (methods if i != 9000 else []) + (['aSparse'] if i != 8191 else [])
    body = ''.join(f'public int {name}() {{return 1;}}\n' for name in names)
    Path(f'C{i:05d}.java').write_text(f'class C{i:05d} {{ {body} }}')
calls = ''.join(f'c.{name}();\n' for name in methods + ['aSparse'])
Path('Main.java').write_text('class Main { public static void main(String[] args) {'
                            'C00000 c = new C00000();' + calls + '} }')
Path('Blank0.java').write_text('interface Blank0 {}')
javac = Path(os.environ['JAVA_HOME']) / 'bin/javac' if 'JAVA_HOME' in os.environ else 'javac'
subprocess.run([javac, '--release', '8', *Path('.').glob('*.java')], check=True)
blank = Path('Blank0.class').read_bytes()
with zipfile.ZipFile('large.jar', 'w') as jar:
    for i in range(16384):
        name = f'C{i:05d}'
        if i in (0, 1, 2, 8191, 9000):
            jar.write(name + '.class')
        else:
            jar.writestr(name + '.class', blank.replace(b'Blank0', name.encode()))
    jar.write('Main.class')
PY
"$mcj" aot --stats --all-classes --aot-opt=-devirt --main Main --emit-llvm large.jar -o large.ll 2>stats
# 16,385 classes exceed the bitmap cap. 1,024 x 8,192 pointers fill exactly
# 64 MiB. One sparse table and one over-budget table must use switches.
grep -F 'subtype-bitmap: sites=0 bytes=0; flat-vtable: tables=1024 bytes=67108864 capped=2' stats
grep -q 'switch i32 %cid' large.ll
echo 'PASS: AOT dispatch table caps'
