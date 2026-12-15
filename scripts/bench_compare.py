#!/usr/bin/env python3
"""Lesson 04 对比实验：在相同 90 坦克 0..200ms 延迟下运行 GGPO Rollback (D=2, max_rb=12)，
叠加 Lesson 03 锁步基线生成 4 曲线对比图 bench/lockstep_vs_rollback.svg，并附加 80ms/5% 丢包 0-DESYNC 压测。"""
import csv
import pathlib
import re
import signal
import subprocess
import sys
import time

DELAYS_MS = [0, 20, 40, 60, 80, 100, 150, 200]
LOCKSTEP_CSV = pathlib.Path("bench/lesson03_lockstep_delay.csv")
ROLLBACK_CSV = pathlib.Path("bench/lesson04_rollback_delay.csv")
OUT_SVG = pathlib.Path("bench/lockstep_vs_rollback.svg")

LINE_RE = re.compile(
    r"\[headless P(\d)\] frames=(\d+) delay=(\d+) eff_fps=([0-9.]+) "
    r"stalls=(\d+) resends=(\d+) rollbacks=(\d+) max_rb=(\d+) p99_rb=(\d+) "
    r"hit=([0-9.]+)% hash_ok=(\d+) desync=(\d+) final_hash=(0x[0-9A-F]+)"
)


def run_rollback_case(port: int, delay_ms: int, loss_pct: int, frames: int, delay_frames: int = 2):
    srv = subprocess.Popen(
        [
            "./build/relay_server",
            "--port", str(port),
            "--delay-ms", str(delay_ms),
            "--loss-pct", str(loss_pct),
        ],
        stdout=subprocess.DEVNULL,
    )
    time.sleep(0.1)
    try:
        cmd = [
            "./build/nes_rollback",
            "--game", "tank",
            "--sync", "rollback",
            "--server", f"127.0.0.1:{port}",
            "--room", "1001",
            "--delay-frames", str(delay_frames),
            "--max-rollback", "12",
            "--headless-frames", str(frames),
        ]
        p1 = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        time.sleep(0.05)
        p2 = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        out1, _ = p1.communicate(timeout=45)
        out2, _ = p2.communicate(timeout=45)
        if p1.returncode != 0 or p2.returncode != 0:
            print(f"[FAIL] delay={delay_ms}ms loss={loss_pct}%: rc1={p1.returncode} rc2={p2.returncode}\nP1:\n{out1}\nP2:\n{out2}")
            sys.exit(1)
        m1 = LINE_RE.search(out1)
        m2 = LINE_RE.search(out2)
        if not m1 or not m2:
            print(f"[FAIL] parse error:\nP1:\n{out1}\nP2:\n{out2}")
            sys.exit(1)
        h1, h2 = m1.group(13), m2.group(13)
        if h1 != h2:
            print(f"[FAIL] FINAL HASH MISMATCH at delay={delay_ms}ms loss={loss_pct}%: P1={h1} vs P2={h2}")
            sys.exit(1)
        return {
            "eff_fps": float(m1.group(4)),
            "stalls": int(m1.group(5)),
            "resends": int(m1.group(6)),
            "rollbacks": int(m1.group(7)),
            "max_rb": int(m1.group(8)),
            "p99_rb": int(m1.group(9)),
            "hit_pct": float(m1.group(10)),
            "hash_ok": int(m1.group(11)),
            "desync": int(m1.group(12)),
            "final_hash": h1,
        }
    finally:
        srv.send_signal(signal.SIGTERM)
        srv.wait()


def render_comparison_svg(lockstep_rows, rollback_rows, out_path: pathlib.Path):
    w, h = 780, 460
    pad_l, pad_r, pad_t, pad_b = 70, 36, 56, 66
    plot_w = w - pad_l - pad_r
    plot_h = h - pad_t - pad_b
    max_x, max_y = 200.0, 65.0

    def sx(x): return pad_l + (x / max_x) * plot_w
    def sy(y): return pad_t + (1.0 - y / max_y) * plot_h

    series = [
        ("Lockstep D=0 (0ms lag)",   "#ef4444", False, [r for r in lockstep_rows if int(r["delay_frames"]) == 0]),
        ("Lockstep D=2 (33ms lag)",  "#f59e0b", False, [r for r in lockstep_rows if int(r["delay_frames"]) == 2]),
        ("Lockstep D=4 (67ms lag)",  "#3b82f6", False, [r for r in lockstep_rows if int(r["delay_frames"]) == 4]),
        ("GGPO Rollback D=2 (33ms)", "#10b981", True,  rollback_rows),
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
        'Lockstep (Lesson 03) vs GGPO Rollback (Lesson 04): Effective FPS vs Delay</text>',
    ]

    for y_val in [0, 10, 20, 30, 40, 50, 60]:
        yy = sy(y_val)
        dash = ' stroke-dasharray="4 4" stroke="#334155"' if y_val == 60 else ''
        lines.append(f'  <line x1="{pad_l}" y1="{yy:.1f}" x2="{w-pad_r}" y2="{yy:.1f}" class="grid"{dash}/>')
        lines.append(f'  <text x="{pad_l-10}" y="{yy+4:.1f}" text-anchor="end" class="axis">{y_val}</text>')

    for x_val in DELAYS_MS:
        xx = sx(x_val)
        lines.append(f'  <line x1="{xx:.1f}" y1="{pad_t}" x2="{xx:.1f}" y2="{h-pad_b}" class="grid"/>')
        lines.append(f'  <text x="{xx:.1f}" y="{h-pad_b+20}" text-anchor="middle" class="axis">{x_val}ms</text>')

    lines.append(f'  <line x1="{pad_l}" y1="{pad_t}" x2="{pad_l}" y2="{h-pad_b}" stroke="#475569" stroke-width="1.5"/>')
    lines.append(f'  <line x1="{pad_l}" y1="{h-pad_b}" x2="{w-pad_r}" y2="{h-pad_b}" stroke="#475569" stroke-width="1.5"/>')
    lines.append(f'  <text x="{w/2:.0f}" y="{h-16}" text-anchor="middle" class="axis">One-Way Network Delay (ms)  [RTT = 2x]</text>')
    lines.append(f'  <text x="20" y="{h/2:.0f}" text-anchor="middle" class="axis" transform="rotate(-90 20 {h/2:.0f})">Effective FPS</text>')

    for _, color, bold, pts in series:
        pts_sorted = sorted(pts, key=lambda r: float(r["delay_ms"]))
        poly = " ".join(f"{sx(float(r['delay_ms'])):.1f},{sy(float(r['eff_fps'])):.1f}" for r in pts_sorted)
        sw = "3.5" if bold else "2.2"
        lines.append(f'  <polyline fill="none" stroke="{color}" stroke-width="{sw}" points="{poly}"/>')
        for r in pts_sorted:
            cx, cy = sx(float(r["delay_ms"])), sy(float(r["eff_fps"]))
            rad = "4.8" if bold else "3.6"
            lines.append(f'  <circle cx="{cx:.1f}" cy="{cy:.1f}" r="{rad}" fill="{color}"/>')

    # Legend (bottom-left inside plot where Lockstep drops away, leaving open space? No, top-right or bottom-left: at x=0..60 y=0..25 it's empty!)
    lx, ly = pad_l + 18, h - pad_b - 92
    lines.append(f'  <rect x="{lx-10}" y="{ly-14}" width="222" height="94" rx="6" fill="#1e293b" fill-opacity="0.92" stroke="#334155"/>')
    for idx, (label, color, bold, _) in enumerate(series):
        yy = ly + idx * 21
        sw = "3.5" if bold else "2.4"
        lines.append(f'  <line x1="{lx}" y1="{yy}" x2="{lx+20}" y2="{yy}" stroke="{color}" stroke-width="{sw}"/>')
        lines.append(f'  <circle cx="{lx+10}" cy="{yy}" r="3.5" fill="{color}"/>')
        lines.append(f'  <text x="{lx+28}" y="{yy+4}" class="label">{label}</text>')

    lines.append("</svg>")
    out_path.write_text("\n".join(lines) + "\n")


def main():
    rollback_rows = []
    port = 19500
    print("=== Rollback Delay Sweep (D=2, max_rollback=12, 0% loss) ===", flush=True)
    for delay_ms in DELAYS_MS:
        port += 1
        res = run_rollback_case(port, delay_ms, 0, frames=180, delay_frames=2)
        row = {
            "engine": "rollback",
            "delay_frames": 2,
            "delay_ms": delay_ms,
            "loss_pct": 0,
            **res,
        }
        rollback_rows.append(row)
        print(
            f"RB D=2 | delay={delay_ms:3d}ms | fps={res['eff_fps']:5.1f} "
            f"stalls={res['stalls']:3d} rb={res['rollbacks']:3d} "
            f"max_rb={res['max_rb']:2d} p99_rb={res['p99_rb']:2d} "
            f"hit={res['hit_pct']:5.1f}% desync={res['desync']} hash={res['final_hash']}",
            flush=True,
        )

    print("\n=== Weak-Network Torture Test (80ms delay + 5% loss, 300 frames, D=2) ===", flush=True)
    torture = run_rollback_case(19599, 80, 5, frames=300, delay_frames=2)
    print(
        f"RB D=2 | 80ms / 5% loss | fps={torture['eff_fps']:5.1f} "
        f"stalls={torture['stalls']} rb={torture['rollbacks']} "
        f"max_rb={torture['max_rb']} p99_rb={torture['p99_rb']} "
        f"hit={torture['hit_pct']:.1f}% hash_ok={torture['hash_ok']} "
        f"desync={torture['desync']} final_hash={torture['final_hash']} (P1==P2 EXACT MATCH)",
        flush=True,
    )

    with ROLLBACK_CSV.open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(rollback_rows[0].keys()))
        writer.writeheader()
        writer.writerows(rollback_rows)

    with LOCKSTEP_CSV.open() as f:
        lockstep_rows = list(csv.DictReader(f))
    render_comparison_svg(lockstep_rows, rollback_rows, OUT_SVG)
    print(f"\nSaved Rollback CSV -> {ROLLBACK_CSV}\nSaved Comparison SVG -> {OUT_SVG}")


if __name__ == "__main__":
    main()
