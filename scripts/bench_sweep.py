#!/usr/bin/env python3
"""Lesson 03 时延曲线实验：扫描 D=0 / D=2 / D=4 在 0..200ms 单程延迟下的有效帧率，
输出 CSV (bench/lesson03_lockstep_delay.csv) 并生成可直接放进 README 的矢量折线图 SVG。"""
import csv
import pathlib
import re
import signal
import subprocess
import sys
import time

DELAYS_MS = [0, 20, 40, 60, 80, 100, 150, 200]
DELAY_FRAMES_LIST = [0, 2, 4]
OUT_CSV = pathlib.Path("bench/lesson03_lockstep_delay.csv")
OUT_SVG = pathlib.Path("bench/lesson03_lockstep_delay.svg")

LINE_RE = re.compile(
    r"\[headless P1\] frames=(\d+) delay=(\d+) eff_fps=([0-9.]+) "
    r"stalls=(\d+) resends=(\d+) hash_ok=(\d+) desync=(\d+)"
)


def run_case(port: int, delay_frames: int, delay_ms: int, frames: int):
    srv = subprocess.Popen(
        [
            "./build/relay_server",
            "--port", str(port),
            "--delay-ms", str(delay_ms),
            "--loss-pct", "0",
        ],
        stdout=subprocess.DEVNULL,
    )
    time.sleep(0.1)
    try:
        cmd = [
            "./build/nes_rollback",
            "--game", "tank",
            "--server", f"127.0.0.1:{port}",
            "--room", "1001",
            "--delay-frames", str(delay_frames),
            "--headless-frames", str(frames),
        ]
        p1 = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        time.sleep(0.05)
        p2 = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        out1, _ = p1.communicate(timeout=60)
        rc2 = p2.wait(timeout=60)
        if p1.returncode != 0 or rc2 != 0:
            print(f"[FAIL] D={delay_frames} delay={delay_ms}ms: rc1={p1.returncode} rc2={rc2}\n{out1}")
            sys.exit(1)
        m = LINE_RE.search(out1)
        if not m:
            print(f"[FAIL] parse error:\n{out1}")
            sys.exit(1)
        return {
            "eff_fps": float(m.group(3)),
            "stalls": int(m.group(4)),
            "resends": int(m.group(5)),
            "desync": int(m.group(7)),
        }
    finally:
        srv.send_signal(signal.SIGTERM)
        srv.wait()


def render_svg(rows, out_path: pathlib.Path):
    w, h = 760, 440
    pad_l, pad_r, pad_t, pad_b = 70, 36, 56, 64
    plot_w = w - pad_l - pad_r
    plot_h = h - pad_t - pad_b
    max_x, max_y = 200.0, 65.0

    def sx(x): return pad_l + (x / max_x) * plot_w
    def sy(y): return pad_t + (1.0 - y / max_y) * plot_h

    series_meta = [
        (0, "#ef4444", "Lockstep D=0 (0ms input lag)"),
        (2, "#f59e0b", "Lockstep D=2 (33ms input lag)"),
        (4, "#3b82f6", "Lockstep D=4 (67ms input lag)"),
    ]

    lines = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}">',
        '  <rect width="100%" height="100%" fill="#0f172a" rx="10"/>',
        '  <style>',
        '    text { font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; fill: #e2e8f0; }',
        '    .title { font-size: 16px; font-weight: 600; }',
        '    .axis { font-size: 12px; fill: #94a3b8; }',
        '    .label { font-size: 11px; fill: #cbd5e1; }',
        '    .grid { stroke: #1e293b; stroke-width: 1; }',
        '  </style>',
        f'  <text x="{w/2:.0f}" y="30" text-anchor="middle" class="title">'
        'Lesson 03 Lockstep Baseline: Effective FPS vs One-Way Network Delay</text>',
    ]

    # Grid & Y axis ticks
    for y_val in [0, 10, 20, 30, 40, 50, 60]:
        yy = sy(y_val)
        dash = ' stroke-dasharray="4 4" stroke="#334155"' if y_val == 60 else ''
        lines.append(f'  <line x1="{pad_l}" y1="{yy:.1f}" x2="{w-pad_r}" y2="{yy:.1f}" class="grid"{dash}/>')
        lines.append(f'  <text x="{pad_l-10}" y="{yy+4:.1f}" text-anchor="end" class="axis">{y_val}</text>')

    # X axis ticks
    for x_val in DELAYS_MS:
        xx = sx(x_val)
        lines.append(f'  <line x1="{xx:.1f}" y1="{pad_t}" x2="{xx:.1f}" y2="{h-pad_b}" class="grid"/>')
        lines.append(f'  <text x="{xx:.1f}" y="{h-pad_b+20}" text-anchor="middle" class="axis">{x_val}ms</text>')

    # Axes border
    lines.append(f'  <line x1="{pad_l}" y1="{pad_t}" x2="{pad_l}" y2="{h-pad_b}" stroke="#475569" stroke-width="1.5"/>')
    lines.append(f'  <line x1="{pad_l}" y1="{h-pad_b}" x2="{w-pad_r}" y2="{h-pad_b}" stroke="#475569" stroke-width="1.5"/>')
    lines.append(f'  <text x="{w/2:.0f}" y="{h-16}" text-anchor="middle" class="axis">One-Way Delay (ms)  [RTT = 2x]</text>')
    lines.append(f'  <text x="20" y="{h/2:.0f}" text-anchor="middle" class="axis" transform="rotate(-90 20 {h/2:.0f})">Effective FPS</text>')

    # Series polylines & points
    for df, color, _ in series_meta:
        pts = sorted([r for r in rows if r["delay_frames"] == df], key=lambda r: r["delay_ms"])
        poly = " ".join(f"{sx(r['delay_ms']):.1f},{sy(r['eff_fps']):.1f}" for r in pts)
        lines.append(f'  <polyline fill="none" stroke="{color}" stroke-width="2.5" points="{poly}"/>')
        for r in pts:
            cx, cy = sx(r["delay_ms"]), sy(r["eff_fps"])
            lines.append(f'  <circle cx="{cx:.1f}" cy="{cy:.1f}" r="4" fill="{color}"/>')

    # Legend (top-right inside plot)
    lx, ly = w - pad_r - 235, pad_t + 16
    lines.append(f'  <rect x="{lx-10}" y="{ly-12}" width="236" height="72" rx="6" fill="#1e293b" fill-opacity="0.9" stroke="#334155"/>')
    for idx, (_, color, text) in enumerate(series_meta):
        yy = ly + idx * 22
        lines.append(f'  <line x1="{lx}" y1="{yy}" x2="{lx+20}" y2="{yy}" stroke="{color}" stroke-width="3"/>')
        lines.append(f'  <circle cx="{lx+10}" cy="{yy}" r="3.5" fill="{color}"/>')
        lines.append(f'  <text x="{lx+28}" y="{yy+4}" class="label">{text}</text>')

    lines.append("</svg>")
    out_path.write_text("\n".join(lines) + "\n")


def main():
    OUT_CSV.parent.mkdir(parents=True, exist_ok=True)
    rows = []
    port = 19400
    for df in DELAY_FRAMES_LIST:
        for delay_ms in DELAYS_MS:
            port += 1
            frames = 120 if delay_ms <= 100 else 60
            res = run_case(port, df, delay_ms, frames)
            row = {
                "engine": "lockstep",
                "delay_frames": df,
                "delay_ms": delay_ms,
                "loss_pct": 0,
                **res,
            }
            rows.append(row)
            print(
                f"D={df} | delay={delay_ms:3d}ms | fps={res['eff_fps']:5.1f} "
                f"stalls={res['stalls']:4d} resends={res['resends']:3d} desync={res['desync']}",
                flush=True,
            )

    with OUT_CSV.open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)
    render_svg(rows, OUT_SVG)
    print(f"\nSaved CSV -> {OUT_CSV}\nSaved SVG -> {OUT_SVG}")


if __name__ == "__main__":
    main()
