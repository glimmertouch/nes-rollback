#!/usr/bin/env python3
"""Lesson 03 自动化对比测试：同一局 90 坦克（240 帧），对比理想网与弱网下不同 Input Delay 的锁步表现。"""
import signal
import subprocess
import sys
import time

CASES = [
    ("Ideal 0ms / 0% loss (D=2)", 19101, 0, 0, 2),
    ("Weak 40ms / 5% loss (D=0)", 19102, 40, 5, 0),
    ("Weak 40ms / 5% loss (D=4)", 19103, 40, 5, 4),
]

for name, port, delay, loss, df in CASES:
    print(f"\n=== {name} ===", flush=True)
    srv = subprocess.Popen(
        [
            "./build/relay_server",
            "--port", str(port),
            "--delay-ms", str(delay),
            "--loss-pct", str(loss),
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
            "--delay-frames", str(df),
            "--headless-frames", "240",
        ]
        p1 = subprocess.Popen(cmd)
        time.sleep(0.05)
        p2 = subprocess.Popen(cmd)
        rc1, rc2 = p1.wait(), p2.wait()
        if rc1 != 0 or rc2 != 0:
            print(f"[FAIL] {name}: rc1={rc1}, rc2={rc2}")
            sys.exit(1)
    finally:
        srv.send_signal(signal.SIGTERM)
        srv.wait()

print("\nALL LESSON 03 LOCKSTEP TESTS PASSED (0 DESYNC)")
