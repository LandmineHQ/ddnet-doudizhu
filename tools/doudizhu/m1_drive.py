#!/usr/bin/env python3
"""One shot milestone 1 driver.

Why one process: each shell command here runs on an isolated window station
desktop, and a process can only enumerate and drive windows on its own desktop.
The three clients therefore have to be spawned by the same process that later
focuses them, injects input and captures pixels.  Everything this script does is
recorded in a log file so the acceptance report cites observed values only.

Stages
  0  kill stale DDNet/DDNet-Server, clear the run directories
  1  start the server, wait for "controller initialized"
  2  start clients A, B, C, wait for "connected, sending info" in each log
  3  focus each client and press space (Ready in the lobby), read the server log
  4  capture observer-a/b/c
  5  aim A at B, capture A and B
  6  click one hand card on A, confirm with space, capture the result
  7  dump the server log tail
"""

from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import os
import subprocess
import sys
import time

ROOT = r"D:\test\ddnet_edge_aim\ddnet_doudizhu"
M1 = os.path.join(ROOT, "bohrium", "doudizhu_m1")
SERVER_EXE = os.path.join(ROOT, "build", "DDNet-Server.exe")
CLIENT_EXE = os.path.join(ROOT, "build-client", "DDNet.exe")
SERVER_CFG = os.path.join(M1, "server_ddz.cfg")
SERVER_LOG = os.path.join(M1, "server.log")
DRIVER_LOG = os.path.join(M1, "driver.log")

user32 = ctypes.WinDLL("user32", use_last_error=True)
gdi32 = ctypes.WinDLL("gdi32", use_last_error=True)

SW_RESTORE = 9
VK_SPACE = 0x20
VK_F10 = 0x79
KEYEVENTF_KEYUP = 0x0002
KEYEVENTF_SCANCODE = 0x0008
INPUT_MOUSE = 0
INPUT_KEYBOARD = 1
MOUSEEVENTF_MOVE = 0x0001
MOUSEEVENTF_LEFTDOWN = 0x0002
MOUSEEVENTF_LEFTUP = 0x0004
SRCCOPY = 0x00CC0020
PW_RENDERFULLCONTENT = 0x00000002


class MOUSEINPUT(ctypes.Structure):
    _fields_ = [("dx", wt.LONG), ("dy", wt.LONG), ("mouseData", wt.DWORD),
                ("dwFlags", wt.DWORD), ("time", wt.DWORD), ("dwExtraInfo", ctypes.POINTER(wt.ULONG))]


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [("wVk", wt.WORD), ("wScan", wt.WORD), ("dwFlags", wt.DWORD),
                ("time", wt.DWORD), ("dwExtraInfo", ctypes.POINTER(wt.ULONG))]


class HARDWAREINPUT(ctypes.Structure):
    _fields_ = [("uMsg", wt.DWORD), ("wParamL", wt.WORD), ("wParamH", wt.WORD)]


class _UNION(ctypes.Union):
    _fields_ = [("mi", MOUSEINPUT), ("ki", KEYBDINPUT), ("hi", HARDWAREINPUT)]


class INPUT(ctypes.Structure):
    _anonymous_ = ("u",)
    _fields_ = [("type", wt.DWORD), ("u", _UNION)]


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG),
                ("biPlanes", wt.WORD), ("biBitCount", wt.WORD), ("biCompression", wt.DWORD),
                ("biSizeImage", wt.DWORD), ("biXPelsPerMeter", wt.LONG),
                ("biYPelsPerMeter", wt.LONG), ("biClrUsed", wt.DWORD), ("biClrImportant", wt.DWORD)]


class BITMAPINFO(ctypes.Structure):
    _fields_ = [("bmiHeader", BITMAPINFOHEADER), ("bmiColors", wt.DWORD * 3)]


class RECT(ctypes.Structure):
    _fields_ = [("left", wt.LONG), ("top", wt.LONG), ("right", wt.LONG), ("bottom", wt.LONG)]


WNDENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)


def input_desktop_is_current() -> tuple[bool, str, str]:
    """Whether this thread runs on the session input desktop.

    Only the input desktop can be foregrounded, so SendInput and SetCursorPos are
    refused on any other desktop.  Reporting that up front keeps the driver from
    producing delusive evidence.
    """

    def name(handle: int) -> str:
        buffer = ctypes.create_unicode_buffer(256)
        needed = wt.DWORD()
        if not handle or not user32.GetUserObjectInformationW(handle, 2, buffer, 512, ctypes.byref(needed)):
            return "<unavailable>"
        return buffer.value

    thread_desktop = name(user32.GetThreadDesktop(ctypes.windll.kernel32.GetCurrentThreadId()))
    input_desktop = name(user32.OpenInputDesktop(0, False, 0x0100))
    return thread_desktop != "<unavailable>" and thread_desktop == input_desktop, thread_desktop, input_desktop


def log(message: str) -> None:
    stamp = time.strftime("%H:%M:%S")
    line = f"{stamp} {message}"
    print(line, flush=True)
    os.makedirs(M1, exist_ok=True)
    with open(DRIVER_LOG, "a", encoding="utf-8") as handle:
        handle.write(line + "\n")


def read_server_log() -> list[str]:
    try:
        with open(SERVER_LOG, encoding="utf-8", errors="replace") as handle:
            return handle.readlines()
    except OSError:
        return []


def wait_for_log(marker: str, timeout: float, label: str) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        for line in read_server_log():
            if marker in line:
                log(f"{label}: found {marker!r}")
                return True
        time.sleep(0.5)
    log(f"{label}: TIMEOUT waiting for {marker!r}")
    return False


def kill_all() -> None:
    for image in ("DDNet.exe", "DDNet-Server.exe"):
        subprocess.run(["taskkill", "/F", "/IM", image], capture_output=True)
        log(f"killed {image}")


def start_process(exe: str, args: list[str], cwd: str, out: str, err: str):
    os.makedirs(os.path.dirname(out), exist_ok=True)
    out_handle = open(out, "wb")
    err_handle = open(err, "wb")
    proc = subprocess.Popen([exe, *args], cwd=cwd, stdout=out_handle, stderr=err_handle,
                            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
    log(f"started {os.path.basename(exe)} pid={proc.pid} cwd={cwd}")
    return proc


def enum_windows_for_pid(pid: int) -> list[int]:
    found: list[int] = []

    def callback(hwnd, _lparam):
        owner = wt.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid and user32.IsWindowVisible(hwnd):
            found.append(hwnd)
        return True

    user32.EnumWindows(WNDENUMPROC(callback), 0)
    return found


def window_title(hwnd: int) -> str:
    length = user32.GetWindowTextLengthW(hwnd)
    buffer = ctypes.create_unicode_buffer(length + 2)
    user32.GetWindowTextW(hwnd, buffer, length + 2)
    return buffer.value


def client_area(hwnd: int) -> tuple[int, int]:
    rect = RECT()
    user32.GetClientRect(hwnd, ctypes.byref(rect))
    return rect.right - rect.left, rect.bottom - rect.top


def pick_window(pid: int) -> int:
    windows = enum_windows_for_pid(pid)
    if not windows:
        raise RuntimeError(f"no visible window for pid {pid} on this desktop")
    return max(windows, key=lambda hwnd: client_area(hwnd)[0] * client_area(hwnd)[1])


def focus_window(hwnd: int, label: str) -> bool:
    user32.ShowWindow(hwnd, SW_RESTORE)
    user32.BringWindowToTop(hwnd)
    user32.SetForegroundWindow(hwnd)
    time.sleep(0.3)
    foreground = user32.GetForegroundWindow()
    ok = foreground == hwnd
    log(f"focus {label}: hwnd=0x{hwnd:X} title={window_title(hwnd)!r} is_foreground={ok}")
    return ok


def send_inputs(items: list[INPUT]) -> int:
    array = (INPUT * len(items))(*items)
    return user32.SendInput(len(items), array, ctypes.sizeof(INPUT))


def press_key(vk: int, scan: int, label: str) -> None:
    down = INPUT()
    down.type = INPUT_KEYBOARD
    down.ki = KEYBDINPUT(wVk=vk, wScan=scan, dwFlags=KEYEVENTF_SCANCODE, time=0)
    up = INPUT()
    up.type = INPUT_KEYBOARD
    up.ki = KEYBDINPUT(wVk=vk, wScan=scan, dwFlags=KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP, time=0)
    sent = send_inputs([down, up])
    log(f"key {label}: vk=0x{vk:X} SendInput={sent}")


def move_mouse(dx: int, dy: int, label: str, steps: int = 12) -> None:
    total = 0
    for index in range(steps):
        item = INPUT()
        item.type = INPUT_MOUSE
        # Integer division keeps the accumulated remainder: the last step takes
        # whatever is left so the total delta is exact.
        step_x = dx // steps + (dx - (dx // steps) * steps if index == steps - 1 else 0)
        step_y = dy // steps + (dy - (dy // steps) * steps if index == steps - 1 else 0)
        item.mi = MOUSEINPUT(dx=step_x, dy=step_y, mouseData=0, dwFlags=MOUSEEVENTF_MOVE)
        total += send_inputs([item])
        time.sleep(0.03)
    log(f"move {label}: dx={dx} dy={dy} steps={steps} SendInput={total}")


def click_mouse(label: str) -> None:
    down = INPUT()
    down.type = INPUT_MOUSE
    down.mi = MOUSEINPUT(dx=0, dy=0, mouseData=0, dwFlags=MOUSEEVENTF_LEFTDOWN)
    up = INPUT()
    up.type = INPUT_MOUSE
    up.mi = MOUSEINPUT(dx=0, dy=0, mouseData=0, dwFlags=MOUSEEVENTF_LEFTUP)
    sent = send_inputs([down, up])
    log(f"click {label}: SendInput={sent}")


def capture(hwnd: int, label: str, path: str) -> float:
    """Save real window pixels; returns the mean absolute deviation."""
    from PIL import Image, ImageStat

    width, height = client_area(hwnd)
    if width <= 0 or height <= 0:
        raise RuntimeError(f"empty client area {width}x{height}")
    window_dc = user32.GetWindowDC(hwnd)
    memory_dc = gdi32.CreateCompatibleDC(window_dc)
    bitmap = gdi32.CreateCompatibleBitmap(window_dc, width, height)
    gdi32.SelectObject(memory_dc, bitmap)
    blt = gdi32.BitBlt(memory_dc, 0, 0, width, height, window_dc, 0, 0, SRCCOPY)

    info = BITMAPINFO()
    info.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    info.bmiHeader.biWidth = width
    info.bmiHeader.biHeight = -height
    info.bmiHeader.biPlanes = 1
    info.bmiHeader.biBitCount = 32
    buffer = ctypes.create_string_buffer(width * height * 4)
    lines = gdi32.GetDIBits(memory_dc, bitmap, 0, height, buffer, ctypes.byref(info), 0)

    gdi32.DeleteObject(bitmap)
    gdi32.DeleteDC(memory_dc)
    user32.ReleaseDC(hwnd, window_dc)

    if not blt or lines != height:
        log(f"capture {label}: BitBlt={blt} GetDIBits={lines} FAILED")
        return -1.0

    image = Image.frombuffer("RGBA", (width, height), buffer, "raw", "BGRA", 0, 1).convert("RGB")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    image.save(path)
    # Pillow 13 has no mean_abs_deviation; the mean of the per-channel standard
    # deviation serves the same purpose: near zero means a blank surface.
    deviation = sum(ImageStat.Stat(image).stddev) / 3.0
    colors = len(image.getcolors(maxcolors=1 << 20) or [])
    log(f"capture {label}: {width}x{height} mad={deviation:.2f} distinct_colors={colors} -> {path}")
    return deviation


def main() -> int:
    open(DRIVER_LOG, "w", encoding="utf-8").close()
    log("=== driver start ===")
    log(f"desktop session check: pid={os.getpid()}")

    same, thread_desktop, input_desktop = input_desktop_is_current()
    log(f"thread desktop={thread_desktop} input desktop={input_desktop} same={same}")
    if not same:
        log(
            "ABORT: this process is not on the session input desktop. Focus, SendInput and "
            "window capture are refused there, so no visual acceptance is possible from this "
            "context. Run this script from an interactive terminal instead."
        )
        return 3

    # Stage 0
    kill_all()
    time.sleep(2)
    for label in ("a", "b", "c"):
        for suffix in ("stdout", "stderr"):
            path = os.path.join(M1, f"run-{label}", f"client-{label}-{suffix}.txt")
            if os.path.exists(path):
                os.remove(path)

    # Stage 1
    server_out = os.path.join(M1, "server-stdout.txt")
    server_err = os.path.join(M1, "server-stderr.txt")
    server = start_process(SERVER_EXE, ["-f", SERVER_CFG], ROOT, server_out, server_err)
    if not wait_for_log("controller initialized", 20, "stage1"):
        log("stage1: server did not initialize; dumping stdout")
        log(open(server_out, encoding="utf-8", errors="replace").read())
        return 1
    wait_for_log("econ: Bound", 5, "stage1")

    # Stage 2
    clients: dict[str, subprocess.Popen] = {}
    windows: dict[str, int] = {}
    for label in ("a", "b", "c"):
        wd = os.path.join(M1, f"run-{label}")
        out = os.path.join(wd, f"client-{label}-stdout.txt")
        err = os.path.join(wd, f"client-{label}-stderr.txt")
        clients[label] = start_process(CLIENT_EXE, [], wd, out, err)
        time.sleep(9)
        text = open(out, encoding="utf-8", errors="replace").read()
        connected = "connected, sending info" in text
        log(f"stage2: client {label.upper()} pid={clients[label].pid} connected={connected}")
        if not connected:
            log(text[-2000:])
        try:
            hwnd = pick_window(clients[label].pid)
            windows[label] = hwnd
            log(f"stage2: client {label.upper()} hwnd=0x{hwnd:X} area={client_area(hwnd)} title={window_title(hwnd)!r}")
        except RuntimeError as error:
            log(f"stage2: client {label.upper()} window lookup FAILED: {error}")

    time.sleep(3)
    seats = [line for line in read_server_log() if "seat assigned" in line]
    log(f"stage2: seat assignments so far = {len(seats)}")
    for line in seats:
        log(f"  {line.strip()}")

    # Stage 3: Ready in the lobby via a real space press.
    for label in ("a", "b", "c"):
        if label not in windows:
            continue
        focus_window(windows[label], label.upper())
        press_key(VK_SPACE, 0x39, f"space/{label.upper()}")
        time.sleep(1.5)

    time.sleep(4)
    for line in read_server_log()[-25:]:
        log(f"  server| {line.strip()}")

    # Stage 4: baseline captures.
    for label in ("a", "b", "c"):
        if label not in windows:
            continue
        focus_window(windows[label], label.upper())
        time.sleep(0.5)
        capture(windows[label], f"observer-{label}", os.path.join(M1, f"observer-{label}.png"))

    # Stage 5: A looks at B. Relative seat 1 (B in A's view) is to the right of
    # the screen centre, so a positive horizontal mouse delta aims there.
    if "a" in windows:
        focus_window(windows["a"], "A")
        move_mouse(0, 0, "reset")
        move_mouse(180, -80, "A-to-B")
        time.sleep(1.0)
        capture(windows["a"], "observer-a-when-a-looks-at-b",
                os.path.join(M1, "observer-a-when-a-looks-at-b.png"))
    if "b" in windows:
        focus_window(windows["b"], "B")
        time.sleep(0.8)
        capture(windows["b"], "observer-b-when-a-looks-at-b",
                os.path.join(M1, "observer-b-when-a-looks-at-b.png"))

    # Stage 6: select a hand card and confirm. The hand sits below the local tee
    # (CLayout::HAND_Y is positive Y, i.e. downwards on screen).
    if "a" in windows:
        focus_window(windows["a"], "A")
        move_mouse(-150, 60, "A-hand")
        time.sleep(0.6)
        click_mouse("A-select")
        time.sleep(1.2)
        capture(windows["a"], "observer-a-selected", os.path.join(M1, "observer-a-selected.png"))
        press_key(VK_SPACE, 0x39, "space/A-confirm")
        time.sleep(2.0)
        capture(windows["a"], "observer-a-after-confirm", os.path.join(M1, "observer-a-after-confirm.png"))
    if "b" in windows:
        focus_window(windows["b"], "B")
        time.sleep(0.8)
        capture(windows["b"], "observer-b-after-confirm", os.path.join(M1, "observer-b-after-confirm.png"))

    # Stage 7: server log tail.
    log("=== server log tail ===")
    for line in read_server_log()[-60:]:
        log(f"  server| {line.strip()}")

    log(f"=== driver done; server alive={server.poll() is None} ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
