#!/usr/bin/env python3
"""Generate light and dark SVG benchmark charts for README.md.

Stdlib-only Python 3. All numbers are exact measured values from matched
Linux x86_64 benchmark runs (SDK 35 & 36.1 D8/CustomD8/R8, memories Android
app, pure Android Java, CoreTest cold startup, and mcj-nos pool javac fan-out).

CPU time bars strictly measure `user + sys` CPU-seconds from `/usr/bin/time`
(a proxy for CPU compute energy; hardware RAPL joules are not sampled).
"""

from __future__ import annotations

import html
import os
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
OUT_DIR = ROOT / "docs" / "charts"

SANS = "system-ui, -apple-system, 'Segoe UI', Roboto, Helvetica, Arial, sans-serif"
MONO = "ui-monospace, SFMono-Regular, 'SF Mono', Menlo, Consolas, monospace"

THEMES: dict[str, dict[str, str]] = {
    "light": {
        "bg": "#ffffff",
        "border": "#d0d7de",
        "text": "#1f2328",
        "sub": "#57606a",
        "muted": "#656d76",
        "grid": "#eaeef2",
        "ref_line": "#8c959f",
        "base_bar": "#b6bfc8",
        "track": "#f0f3f6",
        "track_border": "#d8dee4",
        # Chart 1 (blue)
        "c1_bar": "#0969da",
        "c1_pill_bg": "#ddf4ff",
        "c1_pill_fg": "#0550ae",
        "c1_pill_bd": "#b6e3ff",
        # Chart 2 (teal / emerald)
        "c2_bar": "#0d9488",
        "c2_bar_note": "#2563eb",
        "c2_pill_bg": "#dafbe1",
        "c2_pill_fg": "#116329",
        "c2_pill_bd": "#aceebb",
        # Chart 3 (indigo)
        "c3_bar": "#4f46e5",
        "c3_pill_bg": "#eef2ff",
        "c3_pill_fg": "#3730a3",
        "c3_pill_bd": "#c7d2fe",
    },
    "dark": {
        "bg": "#0d1117",
        "border": "#30363d",
        "text": "#e6edf3",
        "sub": "#8b949e",
        "muted": "#7d8590",
        "grid": "#21262d",
        "ref_line": "#6e7681",
        "base_bar": "#484f58",
        "track": "#161b22",
        "track_border": "#30363d",
        # Chart 1 (blue)
        "c1_bar": "#58a6ff",
        "c1_pill_bg": "#121d2f",
        "c1_pill_fg": "#79c0ff",
        "c1_pill_bd": "#1f6feb",
        # Chart 2 (teal / emerald)
        "c2_bar": "#2dd4bf",
        "c2_bar_note": "#60a5fa",
        "c2_pill_bg": "#0f291e",
        "c2_pill_fg": "#56d364",
        "c2_pill_bd": "#238636",
        # Chart 3 (indigo)
        "c3_bar": "#818cf8",
        "c3_pill_bg": "#1e1b38",
        "c3_pill_fg": "#a5b4fc",
        "c3_pill_bd": "#4f46e5",
    },
}


def esc(s: str) -> str:
    return html.escape(s, quote=True)


def svg_open(w: int, h: int, title: str, t: dict[str, str]) -> list[str]:
    return [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" '
        f'width="{w}" height="{h}" role="img" aria-label="{esc(title)}">',
        f"  <title>{esc(title)}</title>",
        f'  <rect x="0.5" y="0.5" width="{w - 1}" height="{h - 1}" rx="12" '
        f'fill="{t["bg"]}" stroke="{t["border"]}"/>',
    ]


def text_el(
    x: float,
    y: float,
    content: str,
    *,
    fill: str,
    size: int = 12,
    weight: str = "400",
    anchor: str = "start",
    family: str = SANS,
) -> str:
    return (
        f'  <text x="{x:.1f}" y="{y:.1f}" fill="{fill}" font-family="{family}" '
        f'font-size="{size}" font-weight="{weight}" text-anchor="{anchor}">'
        f"{esc(content)}</text>"
    )


def pill(
    cx_right: float,
    cy: float,
    label: str,
    *,
    w: float,
    bg: str,
    fg: str,
    bd: str,
    h: float = 22,
    size: int = 11,
) -> list[str]:
    x = cx_right - w
    y = cy - h / 2
    return [
        f'  <rect x="{x:.1f}" y="{y:.1f}" width="{w:.1f}" height="{h:.1f}" '
        f'rx="{h / 2:.1f}" fill="{bg}" stroke="{bd}" stroke-width="1"/>',
        text_el(x + w / 2, cy + 4, label, fill=fg, size=size, weight="700", anchor="middle", family=MONO),
    ]


def render_aot_wall_time(theme_name: str) -> str:
    t = THEMES[theme_name]
    w = 880
    rows: list[dict[str, Any]] = [
        {"label": "D8 gson", "sub": "SDK 35 · 4G arena · vs OpenJDK 17", "mcj": 0.34, "base": 1.53},
        {"label": "R8 Hello", "sub": "SDK 35 · 4G arena · vs OpenJDK 17", "mcj": 0.81, "base": 1.93},
        {"label": "R8 gson", "sub": "SDK 35 · 4G arena · vs OpenJDK 17", "mcj": 2.06, "base": 5.14},
        {"label": "D8 byte-buddy", "sub": "SDK 36.1 · 1 run · vs OpenJDK 23", "mcj": 2.75, "base": 3.04},
        {"label": "CustomD8 chrome_java", "sub": "SDK 36.1 · 3,708 DEX · 1G · vs OpenJDK 23 C1", "mcj": 3.21, "base": 3.50},
        {"label": "R8 mem20", "sub": "SDK 35 · 20 JARs · 4G arena · vs OpenJDK 17", "mcj": 6.30, "base": 10.11},
    ]

    pad_l = 28
    pad_r = 28
    plot_x = 264
    plot_w = 432
    max_s = 12.0
    pill_right = w - pad_r
    top_y = 92
    row_h = 54
    chart_h = len(rows) * row_h
    h = top_y + chart_h + 62

    out = svg_open(w, h, "Native AOT Wall-Clock Time vs. OpenJDK (lower is better)", t)
    # Header
    out.append(text_el(pad_l, 34, "Native AOT Wall-Clock Time vs. OpenJDK", fill=t["text"], size=16, weight="700"))
    out.append(text_el(pad_l, 53, "Lower is better · Median wall-clock seconds · All outputs bit-exact / dexdump verified", fill=t["sub"], size=12))

    # Legend (top-right)
    leg_y = 30
    out.append(f'  <rect x="598" y="{leg_y - 9}" width="12" height="12" rx="3" fill="{t["c1_bar"]}"/>')
    out.append(text_el(616, leg_y + 1, "mcj AOT (native ELF)", fill=t["sub"], size=11, weight="600"))
    out.append(f'  <rect x="752" y="{leg_y - 9}" width="12" height="12" rx="3" fill="{t["base_bar"]}"/>')
    out.append(text_el(770, leg_y + 1, "OpenJDK JVM", fill=t["sub"], size=11, weight="600"))

    # Gridlines & axis labels
    ticks = [0, 2, 4, 6, 8, 10, 12]
    for tk in ticks:
        gx = plot_x + (tk / max_s) * plot_w
        out.append(f'  <line x1="{gx:.1f}" y1="{top_y - 10}" x2="{gx:.1f}" y2="{top_y + chart_h - 4}" stroke="{t["grid"]}" stroke-width="1"/>')
        out.append(text_el(gx, top_y - 16, f"{tk}s", fill=t["muted"], size=10, anchor="middle", family=MONO))

    # Rows
    for i, r in enumerate(rows):
        ry = top_y + i * row_h
        cy = ry + row_h / 2 - 4
        if i > 0:
            out.append(f'  <line x1="{pad_l}" y1="{ry - 4}" x2="{w - pad_r}" y2="{ry - 4}" stroke="{t["grid"]}" stroke-width="1" stroke-opacity="0.7"/>')

        out.append(text_el(pad_l, cy - 3, r["label"], fill=t["text"], size=12, weight="600"))
        out.append(text_el(pad_l, cy + 12, r["sub"], fill=t["muted"], size=10))

        bar_h = 13
        gap = 4
        y_mcj = cy - bar_h - gap / 2
        y_base = cy + gap / 2

        w_mcj = max(4.0, (r["mcj"] / max_s) * plot_w)
        w_base = max(4.0, (r["base"] / max_s) * plot_w)

        out.append(f'  <rect x="{plot_x}" y="{y_mcj:.1f}" width="{w_mcj:.1f}" height="{bar_h}" rx="4" fill="{t["c1_bar"]}"/>')
        out.append(text_el(plot_x + w_mcj + 7, y_mcj + 10, f'{r["mcj"]:.2f}s', fill=t["text"], size=11, weight="700", family=MONO))

        out.append(f'  <rect x="{plot_x}" y="{y_base:.1f}" width="{w_base:.1f}" height="{bar_h}" rx="4" fill="{t["base_bar"]}"/>')
        out.append(text_el(plot_x + w_base + 7, y_base + 10, f'{r["base"]:.2f}s', fill=t["sub"], size=11, family=MONO))

        speedup = r["base"] / r["mcj"]
        badge = f"{speedup:.1f}× faster" if speedup >= 1.2 else f"{speedup:.2f}× faster"
        out.extend(pill(pill_right, cy, badge, w=100, bg=t["c1_pill_bg"], fg=t["c1_pill_fg"], bd=t["c1_pill_bd"]))

    # Footer
    fy = top_y + chart_h + 22
    out.append(text_el(pad_l, fy, "CoreTest cold startup (20-run avg): 2.18 ms vs 33.3 ms (15.3×) · SDK 35: --gc=stw --aot-opt=all; SDK 36.1: --gc=stw (CustomD8 with 1G arena).", fill=t["muted"], size=10))
    out.append(text_el(pad_l, fy + 15, "Omitted for scale: R8 mem154 (154 JARs) takes 154.4 s vs 70.1 s OpenJDK 17 wall time while using 24% less total CPU (25% less user CPU).", fill=t["muted"], size=10))
    out.append("</svg>\n")
    return "\n".join(out)


def render_cpu_savings(theme_name: str) -> str:
    t = THEMES[theme_name]
    w = 880
    # Strictly user + sys CPU-seconds from /usr/bin/time across every bar.
    rows: list[dict[str, Any]] = [
        {"label": "R8 gson", "sub": "SDK 35 · vs OpenJDK 17 (median)", "mcj": 4.94, "base": 61.95, "note": False},
        {"label": "D8 gson", "sub": "SDK 35 · vs OpenJDK 17 (median)", "mcj": 1.39, "base": 15.83, "note": False},
        {"label": "R8 mem20", "sub": "SDK 35 · 20 JARs · vs OpenJDK 17", "mcj": 16.03, "base": 136.145, "note": False},
        {"label": "memories hot edit (MainActivity)", "sub": "Clamped mcj-nos · vs unclamped JVM 17", "mcj": 2.29, "base": 9.14, "note": False},
        {"label": "memories hot edit (697L Compose)", "sub": "Clamped mcj-nos · vs unclamped JVM 17", "mcj": 4.67, "base": 17.52, "note": False},
        {"label": "mcj-nos pool · 240× javac", "sub": "W=8 · vs stateless mcj-nos JVM 17", "mcj": 23.144, "base": 59.647, "note": False},
        {"label": "CustomD8 chrome_java", "sub": "SDK 36.1 · 3,708 DEX · vs OpenJDK 23 C1", "mcj": 4.79, "base": 9.03, "note": False},
        {"label": "D8 byte-buddy", "sub": "SDK 36.1 · 1 run · vs OpenJDK 23", "mcj": 18.83, "base": 27.13, "note": False},
        {"label": "R8 mem154 *", "sub": "SDK 35 · 154 JARs · vs OpenJDK 17 (1 run)", "mcj": 500.35, "base": 661.72, "note": True},
    ]

    pad_l = 28
    pad_r = 28
    plot_x = 264
    plot_w = 320
    val_right = 744
    pill_right = w - pad_r
    top_y = 92
    row_h = 44
    chart_h = len(rows) * row_h
    h = top_y + chart_h + 84

    out = svg_open(w, h, "CPU Time Saved: mcj vs. Baseline (user + sys, lower is better)", t)
    out.append(text_el(pad_l, 34, "CPU Time Saved: mcj vs. Baseline", fill=t["text"], size=16, weight="700"))
    out.append(text_el(pad_l, 53, "Lower is better · CPU time (user + sys, /usr/bin/time) normalized to baseline = 100%", fill=t["sub"], size=12))

    # Legend
    leg_y = 30
    out.append(f'  <rect x="612" y="{leg_y - 9}" width="12" height="12" rx="3" fill="{t["c2_bar"]}"/>')
    out.append(text_el(630, leg_y + 1, "mcj (% of baseline)", fill=t["sub"], size=11, weight="600"))
    out.append(f'  <rect x="758" y="{leg_y - 9}" width="12" height="12" rx="3" fill="{t["track"]}" stroke="{t["track_border"]}"/>')
    out.append(text_el(776, leg_y + 1, "100% base", fill=t["sub"], size=11, weight="600"))

    # Column header for exact CPU-s
    out.append(text_el(val_right, top_y - 16, "mcj / base (CPU-s)", fill=t["muted"], size=10, anchor="end", family=MONO))

    # Gridlines
    for pct in (0, 25, 50, 75, 100):
        gx = plot_x + (pct / 100.0) * plot_w
        if pct == 100:
            out.append(
                f'  <line x1="{gx:.1f}" y1="{top_y - 10}" x2="{gx:.1f}" y2="{top_y + chart_h - 4}" '
                f'stroke="{t["ref_line"]}" stroke-width="1.2" stroke-dasharray="4 3"/>'
            )
        else:
            out.append(f'  <line x1="{gx:.1f}" y1="{top_y - 10}" x2="{gx:.1f}" y2="{top_y + chart_h - 4}" stroke="{t["grid"]}" stroke-width="1"/>')
        out.append(text_el(gx, top_y - 16, f"{pct}%", fill=t["muted"], size=10, anchor="middle", family=MONO))

    bar_h = 20
    for i, r in enumerate(rows):
        ry = top_y + i * row_h
        cy = ry + row_h / 2 - 3
        if i > 0:
            out.append(f'  <line x1="{pad_l}" y1="{ry - 3}" x2="{w - pad_r}" y2="{ry - 3}" stroke="{t["grid"]}" stroke-width="1" stroke-opacity="0.7"/>')

        out.append(text_el(pad_l, cy - 3, r["label"], fill=t["text"], size=12, weight="600"))
        out.append(text_el(pad_l, cy + 11, r["sub"], fill=t["muted"], size=10))

        # 100% baseline track
        out.append(
            f'  <rect x="{plot_x}" y="{cy - bar_h / 2:.1f}" width="{plot_w}" height="{bar_h}" '
            f'rx="5" fill="{t["track"]}" stroke="{t["track_border"]}" stroke-width="1"/>'
        )
        pct = (r["mcj"] / r["base"]) * 100.0
        bw = max(6.0, (pct / 100.0) * plot_w)
        bar_fill = t["c2_bar_note"] if r["note"] else t["c2_bar"]
        out.append(f'  <rect x="{plot_x}" y="{cy - bar_h / 2:.1f}" width="{bw:.1f}" height="{bar_h}" rx="5" fill="{bar_fill}"/>')

        # % annotation (uniform 1 decimal for small, integer for larger)
        if pct >= 22.0:
            out.append(text_el(plot_x + bw - 6, cy + 4, f"{pct:.0f}%", fill=t["bg"], size=10, weight="700", anchor="end", family=MONO))
        else:
            out.append(text_el(plot_x + bw + 6, cy + 4, f"{pct:.1f}%", fill=t["text"], size=10, weight="700", anchor="start", family=MONO))

        # Exact CPU-s column (uniform 1 decimal)
        val_str = f"{r['mcj']:.1f} / {r['base']:.1f} s"
        out.append(text_el(val_right, cy + 4, val_str, fill=t["sub"], size=11, anchor="end", family=MONO))

        saved = round(100.0 - pct)
        out.extend(pill(pill_right, cy, f"−{saved}% CPU", w=92, bg=t["c2_pill_bg"], fg=t["c2_pill_fg"], bd=t["c2_pill_bd"]))

    fy = top_y + chart_h + 18
    out.append(text_el(pad_l, fy, "CPU time (user + sys, /usr/bin/time) — lower CPU time reduces CPU energy/power draw; hardware RAPL joules not separately sampled.", fill=t["muted"], size=10))
    out.append(text_el(pad_l, fy + 15, "Clamped mcj-nos (gc=2, ci=2) also cuts memories cold-build CPU 292.3 → 127.7 s (−56% vs unclamped JVM 17), OS threads 121 → 17, and hot RSS by 334 MB.", fill=t["muted"], size=10))
    out.append(text_el(pad_l, fy + 30, "*R8 mem154: 479.1 vs 641.9 s user-only (−25%); wall 154.4 vs 70.1 s. chrome_java voluntary context switches: 61.8k → 21.4k (−65% vs OpenJDK 23 C1).", fill=t["muted"], size=10))
    out.append(text_el(pad_l, fy + 45, "External Chromium prototype pool harness (2,669 steps, clean Java+Kotlin+DEX+APK): 3.10× wall, 4.59× less CPU vs stock OpenJDK (not plotted above).", fill=t["muted"], size=10))
    out.append("</svg>\n")
    return "\n".join(out)


def render_build_loop_speedup(theme_name: str) -> str:
    t = THEMES[theme_name]
    w = 880
    rows: list[dict[str, Any]] = [
        {"label": "Pure Android Java (11 files)", "sub": ".class + .dex · vs javac 17 + d8", "mcj": 44.8, "base": 2793.0, "txt": "2,793 ms → 44.8 ms"},
        {"label": "Cold startup (CoreTest)", "sub": "20-run avg · AOT vs OpenJDK JVM", "mcj": 2.18, "base": 33.32, "txt": "33.3 ms → 2.18 ms"},
        {"label": "memories 1-file .kt edit", "sub": "mcj-nos · vs OpenJDK 17 (one-shot K2)", "mcj": 0.92, "base": 9.19, "txt": "9.19 s → 0.92 s"},
        {"label": "CLI Kotlin (KotlinCoreTest)", "sub": "mcj-nos · vs OpenJDK 17 (one-shot K2)", "mcj": 1.01, "base": 4.31, "txt": "4.31 s → 1.01 s"},
        {"label": "javac 240-job fan-out", "sub": "mcj-nos pool W=8 · vs stateless JVM 17", "mcj": 1.161, "base": 3.499, "txt": "3.50 s → 1.16 s"},
        {"label": "memories clean build", "sub": "mcj-nos warm base · vs OpenJDK 17 K2", "mcj": 18.85, "base": 37.87, "txt": "37.9 s → 18.9 s"},
    ]

    pad_l = 28
    pad_r = 28
    plot_x = 252
    plot_w = 324
    val_right = 740
    pill_right = w - pad_r
    top_y = 92
    row_h = 49
    chart_h = len(rows) * row_h
    h = top_y + chart_h + 52

    out = svg_open(w, h, "Developer Build-Loop Latency (exact matched pairs, lower is better)", t)
    out.append(text_el(pad_l, 34, "Developer Build-Loop Latency", fill=t["text"], size=16, weight="700"))
    out.append(text_el(pad_l, 53, "Lower is better · Exact matched pairs normalized to baseline = 100% elapsed time", fill=t["sub"], size=12))

    # Legend
    leg_y = 30
    out.append(f'  <rect x="612" y="{leg_y - 9}" width="12" height="12" rx="3" fill="{t["c3_bar"]}"/>')
    out.append(text_el(630, leg_y + 1, "mcj (% of baseline)", fill=t["sub"], size=11, weight="600"))
    out.append(f'  <rect x="758" y="{leg_y - 9}" width="12" height="12" rx="3" fill="{t["track"]}" stroke="{t["track_border"]}"/>')
    out.append(text_el(776, leg_y + 1, "100% base", fill=t["sub"], size=11, weight="600"))

    out.append(text_el(val_right, top_y - 16, "baseline → mcj", fill=t["muted"], size=10, anchor="end", family=MONO))

    for pct in (0, 25, 50, 75, 100):
        gx = plot_x + (pct / 100.0) * plot_w
        if pct == 100:
            out.append(
                f'  <line x1="{gx:.1f}" y1="{top_y - 10}" x2="{gx:.1f}" y2="{top_y + chart_h - 4}" '
                f'stroke="{t["ref_line"]}" stroke-width="1.2" stroke-dasharray="4 3"/>'
            )
        else:
            out.append(f'  <line x1="{gx:.1f}" y1="{top_y - 10}" x2="{gx:.1f}" y2="{top_y + chart_h - 4}" stroke="{t["grid"]}" stroke-width="1"/>')
        out.append(text_el(gx, top_y - 16, f"{pct}%", fill=t["muted"], size=10, anchor="middle", family=MONO))

    bar_h = 20
    for i, r in enumerate(rows):
        ry = top_y + i * row_h
        cy = ry + row_h / 2 - 3
        if i > 0:
            out.append(f'  <line x1="{pad_l}" y1="{ry - 3}" x2="{w - pad_r}" y2="{ry - 3}" stroke="{t["grid"]}" stroke-width="1" stroke-opacity="0.7"/>')

        out.append(text_el(pad_l, cy - 3, r["label"], fill=t["text"], size=12, weight="600"))
        out.append(text_el(pad_l, cy + 11, r["sub"], fill=t["muted"], size=10))

        out.append(
            f'  <rect x="{plot_x}" y="{cy - bar_h / 2:.1f}" width="{plot_w}" height="{bar_h}" '
            f'rx="5" fill="{t["track"]}" stroke="{t["track_border"]}" stroke-width="1"/>'
        )
        pct = (r["mcj"] / r["base"]) * 100.0
        bw = max(6.0, (pct / 100.0) * plot_w)
        out.append(f'  <rect x="{plot_x}" y="{cy - bar_h / 2:.1f}" width="{bw:.1f}" height="{bar_h}" rx="5" fill="{t["c3_bar"]}"/>')

        if pct >= 24.0:
            out.append(text_el(plot_x + bw - 6, cy + 4, f"{pct:.1f}%", fill=t["bg"], size=10, weight="700", anchor="end", family=MONO))
        else:
            out.append(text_el(plot_x + bw + 6, cy + 4, f"{pct:.1f}%", fill=t["text"], size=10, weight="700", anchor="start", family=MONO))

        out.append(text_el(val_right, cy + 4, r["txt"], fill=t["sub"], size=11, anchor="end", family=MONO))

        sp = r["base"] / r["mcj"]
        badge = f"{sp:.0f}× faster" if sp >= 20 else f"{sp:.1f}× faster"
        out.extend(pill(pill_right, cy, badge, w=96, bg=t["c3_pill_bg"], fg=t["c3_pill_fg"], bd=t["c3_pill_bd"]))

    fy = top_y + chart_h + 20
    out.append(text_el(pad_l, fy, "memories is a 46k-LOC Jetpack Compose Android app (53 .kt + 1 .java, 1,703 classes). Every bar compares an exact matched invocation pair on Linux x86_64.", fill=t["muted"], size=10))
    out.append("</svg>\n")
    return "\n".join(out)


def main() -> None:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    specs = [
        ("aot-wall-time", render_aot_wall_time),
        ("cpu-savings", render_cpu_savings),
        ("build-loop-speedup", render_build_loop_speedup),
    ]
    for name, fn in specs:
        for theme in ("light", "dark"):
            path = OUT_DIR / f"{name}-{theme}.svg"
            content = fn(theme)
            path.write_text(content, encoding="utf-8")
            print(f"wrote {os.path.relpath(path, ROOT)} ({len(content.encode('utf-8'))} bytes)")


if __name__ == "__main__":
    main()
