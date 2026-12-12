#!/usr/bin/env python3
"""Run the Dou Dizhu table with server side autoplay and look for client PNGs.

The question this answers is narrow and factual: with `sv_ddz_test_auto` and
`sv_ddz_test_gameover` enabled, does a client on this desktop write any
screenshot file?  `CGraphics_Threaded::ScreenshotDirect` returns before
capturing unless `WindowActive()` reports input focus
(src/engine/client/graphics_threaded.cpp:706), and it logs
"Failed to create screenshot" when focus passed but the pixel read failed
(:725).  Both outcomes are recorded, so "no file" is never guessed about.
"""

from __future__ import annotations

import glob
import os
import re
import subprocess
import sys
import time

ROOT = r"D:\test\ddnet_edge_aim\ddnet_doudizhu"
M1 = os.path.join(ROOT, "bohrium", "doudizhu_m1")
SERVER_EXE = os.path.join(ROOT, "build", "DDNet-Server.exe")
CLIENT_EXE = os.path.join(ROOT, "build-client", "DDNet.exe")
SERVER_CFG = os.path.join(M1, "server_ddz.cfg")
SERVER_LOG = os.path.join(M1, "server.log")
OUT = os.path.join(M1, "autoplay.log")


def log(message: str) -> None:
    line = f"{time.strftime('%H:%M:%S')} {message}"
    print(line, flush=True)
    with open(OUT, "a", encoding="utf-8") as handle:
        handle.write(line + "\n")


def read(path: str) -> str:
    try:
        with open(path, encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def wait_log(marker: str, timeout: float, label: str) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if marker in read(SERVER_LOG):
            log(f"{label}: saw {marker!r}")
            return True
        time.sleep(0.5)
    log(f"{label}: TIMEOUT {marker!r}")
    return False


def main() -> int:
    open(OUT, "w", encoding="utf-8").close()
    log("=== autoplay + screenshot probe ===")

    subprocess.run(["taskkill", "/F", "/IM", "DDNet.exe"], capture_output=True)
    subprocess.run(["taskkill", "/F", "/IM", "DDNet-Server.exe"], capture_output=True)
    time.sleep(2)

    if os.path.exists(SERVER_LOG):
        os.remove(SERVER_LOG)
    for label in ("a", "b", "c"):
        for path in glob.glob(os.path.join(M1, f"run-{label}", "user", "screenshots", "**", "*.png"), recursive=True):
            os.remove(path)

    server = subprocess.Popen([SERVER_EXE, "-f", SERVER_CFG], cwd=ROOT,
                              stdout=open(os.path.join(M1, "autoplay-server.txt"), "wb"),
                              stderr=subprocess.STDOUT)
    log(f"server pid={server.pid}")
    if not wait_log("controller initialized", 25, "server"):
        return 1

    clients = {}
    logs = {}
    for label in ("a", "b", "c"):
        wd = os.path.join(M1, f"run-{label}")
        client_log = os.path.join(wd, f"client-{label}-autoplay.txt")
        logs[label] = client_log
        clients[label] = subprocess.Popen([CLIENT_EXE], cwd=wd,
                                          stdout=open(client_log, "wb"),
                                          stderr=subprocess.STDOUT)
        log(f"client {label} pid={clients[label].pid}")
        time.sleep(8)

    # The controller only starts a hand when all three seats are connected, so
    # wait for the third seat assignment before expecting any action.
    wait_log("seat assigned; client_id=2", 40, "seats")
    log("waiting for automatic play")
    time.sleep(25)

    text = read(SERVER_LOG)
    actions = re.findall(r"doudizhu-test.*", text)
    log(f"autoplay log lines: {len(actions)}")
    for line in actions[:30]:
        log(f"  {line.strip()}")
    states = re.findall(r"auto action=(\w+) state=(\w+)", text)
    log(f"actions by state: {states[:40]}")

    log("waiting for game over pulses and screenshots")
    time.sleep(30)

    lines = [ln for ln in read(SERVER_LOG).splitlines() if "doudizhu-test" in ln]
    log(f"total doudizhu-test lines at end: {len(lines)}")

    any_png = False
    for label in ("a", "b", "c"):
        shots = glob.glob(os.path.join(M1, f"run-{label}", "user", "screenshots", "**", "*.png"), recursive=True)
        log(f"client {label} screenshots: {len(shots)}")
        for path in shots:
            log(f"  {os.path.relpath(path, os.path.join(M1, f'run-{label}'))} {os.path.getsize(path)} bytes")
            any_png = True
        client_text = read(logs[label])
        if "Failed to create screenshot" in client_text:
            log(f"client {label}: LOG SAYS 'Failed to create screenshot' (focus passed, pixel read failed)")
        elif "Saved screenshot" in client_text:
            log(f"client {label}: LOG SAYS 'Saved screenshot'")
        else:
            log(f"client {label}: no screenshot log line at all (blocked before the pixel read)")

    log("=== verdict ===")
    log("PNG produced" if any_png else "no PNG produced")

    log(f"server alive={server.poll() is None}")
    for label, proc in clients.items():
        log(f"client {label} alive={proc.poll() is None}")

    # The projection verdict runs only after the server has stopped writing its log,
    # otherwise the checker can read a half written log and pair a snapshot with a
    # sweep from a different phase.
    log("running the projection verdict")
    verdict = subprocess.run(
        [sys.executable, os.path.join(ROOT, "tools", "doudizhu", "check_projection.py")],
        cwd=ROOT,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    for line in (verdict.stdout or "").splitlines():
        log(f"  {line}")
    for line in (verdict.stderr or "").splitlines():
        log(f"  stderr: {line}")
    log(f"projection verdict exit code: {verdict.returncode}")
    return verdict.returncode


if __name__ == "__main__":
    sys.exit(main())
