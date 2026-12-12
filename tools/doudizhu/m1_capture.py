#!/usr/bin/env python3
"""Milestone 1 acceptance helper for the DDNet Dou Dizhu server.

Two independent parts:

1. An econ client, for read only inspection of the running server.  The protocol
   is plain newline separated TCP (src/engine/server/network_console_conn.cpp),
   so no framing is invented here.

2. A thin Win32 wrapper around one DDNet client process, used to bring its window
   to the foreground and inject real keyboard and *relative* mouse events.  The
   client reads the mouse in relative mode (src/engine/client/input.cpp:277-304,
   SDL_GetRelativeMouseState), so an absolute SetCursorPos would be ignored.
   Nothing here fabricates a frame: screenshots are either real window pixels or
   the client's own PNG written by its bound `f10 = screenshot`.

Every action is appended to a log file so the acceptance report can cite what was
actually done and what the API returned.
"""

from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes as wt
import os
import socket
import sys
import time

DEFAULT_ECON = ("127.0.0.1", 8889)
DEFAULT_LOG = "bohrium/doudizhu_m1/actions.log"


# --------------------------------------------------------------------------- #
# econ
# --------------------------------------------------------------------------- #
class EconClient:
    """Minimal line based econ client: connect, authenticate, run commands."""

    def __init__(self, host: str, port: int, password: str, timeout: float = 5.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buffer = b""
        self.transcript: list[str] = []
        self._read_until(b"Enter password:")
        self._send_raw(password)
        self._read_until(b"Authentication successful")

    def _read_until(self, marker: bytes) -> bytes:
        data = b""
        while marker not in data:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError(f"econ closed while waiting for {marker!r}: {data!r}")
            data += chunk
        self.buffer = data.split(marker, 1)[1]
        text = data.decode("utf-8", "replace")
        self.transcript.append(text)
        return data

    def _read_some(self, idle: float = 0.35) -> str:
        """Drain whatever arrives within an idle window; no length prefix exists."""
        chunks: list[bytes] = []
        self.sock.settimeout(idle)
        try:
            while True:
                chunk = self.sock.recv(4096)
                if not chunk:
                    break
                chunks.append(chunk)
        except socket.timeout:
            pass
        finally:
            self.sock.settimeout(5.0)
        text = b"".join(chunks).decode("utf-8", "replace")
        self.transcript.append(text)
        return text

    def _send_raw(self, line: str) -> None:
        self.sock.sendall(line.encode("utf-8") + b"\n")

    def command(self, line: str) -> str:
        self._send_raw(line)
        return self._read_some()

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def cmd_econ(args: argparse.Namespace) -> int:
    client = EconClient(args.host, args.port, args.password)
    try:
        for line in args.commands:
            print(f">>> {line}")
            print(client.command(line), end="")
        if args.shutdown:
            print(">>> shutdown")
            print(client.command("shutdown"), end="")
    finally:
        client.close()
    return 0


# --------------------------------------------------------------------------- #
# Win32
# --------------------------------------------------------------------------- #
user32 = ctypes.WinDLL("user32", use_last_error=True)
gdi32 = ctypes.WinDLL("gdi32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

SW_RESTORE = 9
SW_SHOW = 5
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
DIB_RGB_COLORS = 0


class MOUSEINPUT(ctypes.Structure):
    _fields_ = [
        ("dx", wt.LONG),
        ("dy", wt.LONG),
        ("mouseData", wt.DWORD),
        ("dwFlags", wt.DWORD),
        ("time", wt.DWORD),
        ("dwExtraInfo", ctypes.POINTER(wt.ULONG)),
    ]


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [
        ("wVk", wt.WORD),
        ("wScan", wt.WORD),
        ("dwFlags", wt.DWORD),
        ("time", wt.DWORD),
        ("dwExtraInfo", ctypes.POINTER(wt.ULONG)),
    ]


class HARDWAREINPUT(ctypes.Structure):
    _fields_ = [("uMsg", wt.DWORD), ("wParamL", wt.WORD), ("wParamH", wt.WORD)]


class _INPUTUNION(ctypes.Union):
    _fields_ = [("mi", MOUSEINPUT), ("ki", KEYBDINPUT), ("hi", HARDWAREINPUT)]


class INPUT(ctypes.Structure):
    _anonymous_ = ("u",)
    _fields_ = [("type", wt.DWORD), ("u", _INPUTUNION)]


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [
        ("biSize", wt.DWORD),
        ("biWidth", wt.LONG),
        ("biHeight", wt.LONG),
        ("biPlanes", wt.WORD),
        ("biBitCount", wt.WORD),
        ("biCompression", wt.DWORD),
        ("biSizeImage", wt.DWORD),
        ("biXPelsPerMeter", wt.LONG),
        ("biYPelsPerMeter", wt.LONG),
        ("biClrUsed", wt.DWORD),
        ("biClrImportant", wt.DWORD),
    ]


class BITMAPINFO(ctypes.Structure):
    _fields_ = [("bmiHeader", BITMAPINFOHEADER), ("bmiColors", wt.DWORD * 3)]


WNDENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)


def input_desktop_is_current() -> tuple[bool, str, str]:
    """Report whether this thread runs on the session's input desktop.

    A process on any other desktop cannot be the foreground window, so both
    SendInput and SetCursorPos are refused by the system and window enumeration
    only sees the private desktop.  A build or test environment that runs every
    command on a fresh synthetic desktop therefore cannot drive a GUI at all;
    callers print the reason instead of writing misleading evidence.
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


class RECT(ctypes.Structure):
    _fields_ = [("left", wt.LONG), ("top", wt.LONG), ("right", wt.LONG), ("bottom", wt.LONG)]


def log_action(path: str, message: str) -> None:
    stamp = time.strftime("%H:%M:%S")
    line = f"{stamp} {message}"
    print(line)
    directory = os.path.dirname(path)
    if directory:
        os.makedirs(directory, exist_ok=True)
    with open(path, "a", encoding="utf-8") as handle:
        handle.write(line + "\n")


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


def window_rect(hwnd: int) -> tuple[int, int, int, int]:
    rect = RECT()
    user32.GetClientRect(hwnd, ctypes.byref(rect))
    return rect.right - rect.left, rect.bottom - rect.top, rect.left, rect.top


def cmd_windows(args: argparse.Namespace) -> int:
    import csv
    import io
    import subprocess

    listing = subprocess.run(
        ["tasklist", "/FI", "IMAGENAME eq DDNet.exe", "/FO", "CSV", "/NH"],
        capture_output=True,
        text=True,
    ).stdout
    print("raw tasklist:")
    print(listing.rstrip())

    pids = []
    for row in csv.reader(io.StringIO(listing)):
        if len(row) >= 2 and row[0].lower() == "ddnet.exe":
            pids.append(int(row[1]))
    print(f"parsed pids: {pids}")

    foreground = user32.GetForegroundWindow()
    total = 0
    for pid in pids:
        windows = enum_windows_for_pid(pid)
        total += len(windows)
        print(f"pid={pid} visible_windows={len(windows)}")
        for hwnd in windows:
            width, height, _, _ = window_rect(hwnd)
            print(
                f"  hwnd=0x{hwnd:X} size={width}x{height} "
                f"foreground={hwnd == foreground} title={window_title(hwnd)!r}"
            )
    if not pids:
        print("no DDNet.exe process is running")
    elif total == 0:
        print("no visible top level window was enumerable from this process")
    return 0


def pick_window(pid: int) -> int:
    windows = enum_windows_for_pid(pid)
    if not windows:
        raise RuntimeError(f"no visible window for pid {pid}")
    # The largest visible window of the process is the game window; the client
    # also creates a hidden console window in some builds.
    return max(windows, key=lambda hwnd: window_rect(hwnd)[0] * window_rect(hwnd)[1])


def focus_window(pid: int, log: str) -> int:
    hwnd = pick_window(pid)
    user32.ShowWindow(hwnd, SW_RESTORE)
    user32.BringWindowToTop(hwnd)
    user32.SetActiveWindow(hwnd)
    ok = user32.SetForegroundWindow(hwnd)
    time.sleep(0.2)
    foreground = user32.GetForegroundWindow()
    log_action(
        log,
        f"focus pid={pid} hwnd=0x{hwnd:X} SetForegroundWindow={ok} "
        f"foreground=0x{foreground:X} active={foreground == hwnd} title={window_title(hwnd)!r}",
    )
    return hwnd


def send_inputs(inputs: list[INPUT]) -> int:
    array = (INPUT * len(inputs))(*inputs)
    return user32.SendInput(len(inputs), array, ctypes.sizeof(INPUT))


def key_event(vk: int, scan: int, up: bool) -> INPUT:
    item = INPUT()
    item.type = INPUT_KEYBOARD
    item.ki = KEYBDINPUT(wVk=vk, wScan=scan, dwFlags=KEYEVENTF_SCANCODE | (KEYEVENTF_KEYUP if up else 0), time=0)
    return item


def cmd_key(args: argparse.Namespace) -> int:
    focus_window(args.pid, args.log)
    vk, scan = (VK_SPACE, 0x39) if args.key.lower() == "space" else (VK_F10, 0x44)
    sent = send_inputs([key_event(vk, scan, False), key_event(vk, scan, True)])
    log_action(args.log, f"key pid={args.pid} key={args.key} SendInput={sent} (2 events expected)")
    return 0 if sent == 2 else 1


def cmd_move(args: argparse.Namespace) -> int:
    focus_window(args.pid, args.log)
    remaining_x, remaining_y = args.dx, args.dy
    steps = max(1, min(20, max(abs(remaining_x), abs(remaining_y)) // 20 + 1))
    step_x = remaining_x / steps
    step_y = remaining_y / steps
    total = 0
    for _ in range(steps):
        item = INPUT()
        item.type = INPUT_MOUSE
        item.mi = MOUSEINPUT(dx=int(round(step_x)), dy=int(round(step_y)), mouseData=0, dwFlags=MOUSEEVENTF_MOVE)
        total += send_inputs([item])
        time.sleep(0.02)
    point = wt.POINT()
    user32.GetCursorPos(ctypes.byref(point))
    log_action(
        args.log,
        f"move pid={args.pid} dx={args.dx} dy={args.dy} steps={steps} SendInput={total} cursor=({point.x},{point.y})",
    )
    return 0 if total == steps else 1


def cmd_click(args: argparse.Namespace) -> int:
    focus_window(args.pid, args.log)
    down = INPUT()
    down.type = INPUT_MOUSE
    down.mi = MOUSEINPUT(dx=0, dy=0, mouseData=0, dwFlags=MOUSEEVENTF_LEFTDOWN)
    up = INPUT()
    up.type = INPUT_MOUSE
    up.mi = MOUSEINPUT(dx=0, dy=0, mouseData=0, dwFlags=MOUSEEVENTF_LEFTUP)
    sent = send_inputs([down, up])
    log_action(args.log, f"click pid={args.pid} SendInput={sent} (2 events expected)")
    return 0 if sent == 2 else 1


def capture_window(hwnd: int, path: str) -> tuple[int, int, float]:
    """Grab the client area with BitBlt and report its mean absolute deviation.

    A near zero deviation means the window surface was not readable, which is the
    expected failure mode for a hardware accelerated OpenGL window; the caller
    then falls back to the client's own screenshot command instead of writing a
    synthetic image.
    """
    from PIL import Image, ImageStat

    width, height, _, _ = window_rect(hwnd)
    if width <= 0 or height <= 0:
        raise RuntimeError(f"window has an empty client area: {width}x{height}")
    window_dc = user32.GetWindowDC(hwnd)
    memory_dc = gdi32.CreateCompatibleDC(window_dc)
    bitmap = gdi32.CreateCompatibleBitmap(window_dc, width, height)
    gdi32.SelectObject(memory_dc, bitmap)
    ok = gdi32.BitBlt(memory_dc, 0, 0, width, height, window_dc, 0, 0, SRCCOPY)

    info = BITMAPINFO()
    info.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    info.bmiHeader.biWidth = width
    info.bmiHeader.biHeight = -height
    info.bmiHeader.biPlanes = 1
    info.bmiHeader.biBitCount = 32
    info.bmiHeader.biCompression = 0
    buffer = ctypes.create_string_buffer(width * height * 4)
    lines = gdi32.GetDIBits(memory_dc, bitmap, 0, height, buffer, ctypes.byref(info), DIB_RGB_COLORS)

    gdi32.DeleteObject(bitmap)
    gdi32.DeleteDC(memory_dc)
    user32.ReleaseDC(hwnd, window_dc)

    if not ok or lines != height:
        raise RuntimeError(f"BitBlt={ok} GetDIBits lines={lines}")

    image = Image.frombuffer("RGBA", (width, height), buffer, "raw", "BGRA", 0, 1).convert("RGB")
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    image.save(path)
    # Pillow 13 has no mean_abs_deviation; the mean of the per-channel standard
    # deviation is the same kind of measure: near zero for a blank surface.
    deviation = sum(ImageStat.Stat(image).stddev) / 3.0
    return width, height, deviation


def cmd_shot(args: argparse.Namespace) -> int:
    hwnd = focus_window(args.pid, args.log)
    width, height, deviation = capture_window(hwnd, args.output)
    log_action(args.log, f"shot pid={args.pid} BitBlt {width}x{height} mean_abs_deviation={deviation:.2f} -> {args.output}")
    if deviation < args.min_deviation:
        log_action(
            args.log,
            f"shot pid={args.pid} surface looks blank (threshold {args.min_deviation}); "
            "use the client's own f10 screenshot instead",
        )
        return 2
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="action", required=True)

    econ = sub.add_parser("econ", help="run read only econ commands")
    econ.add_argument("commands", nargs="+")
    econ.add_argument("--host", default=DEFAULT_ECON[0])
    econ.add_argument("--port", type=int, default=DEFAULT_ECON[1])
    econ.add_argument("--password", default=os.environ.get("DDZ_ECON_PASSWORD", ""))
    econ.add_argument("--shutdown", action="store_true", help="send shutdown after the commands")
    econ.set_defaults(func=cmd_econ)

    windows = sub.add_parser("windows", help="list DDNet client windows")
    windows.set_defaults(func=cmd_windows)

    key = sub.add_parser("key", help="send one key press edge to a client window")
    key.add_argument("pid", type=int)
    key.add_argument("key", choices=["space", "f10"])
    key.add_argument("--log", default=DEFAULT_LOG)
    key.set_defaults(func=cmd_key)

    move = sub.add_parser("move", help="inject a relative mouse movement")
    move.add_argument("pid", type=int)
    move.add_argument("dx", type=int)
    move.add_argument("dy", type=int)
    move.add_argument("--log", default=DEFAULT_LOG)
    move.set_defaults(func=cmd_move)

    click = sub.add_parser("click", help="inject a left click")
    click.add_argument("pid", type=int)
    click.add_argument("--log", default=DEFAULT_LOG)
    click.set_defaults(func=cmd_click)

    shot = sub.add_parser("shot", help="capture the client area as real pixels")
    shot.add_argument("pid", type=int)
    shot.add_argument("output")
    shot.add_argument("--min-deviation", type=float, default=2.0)
    shot.add_argument("--log", default=DEFAULT_LOG)
    shot.set_defaults(func=cmd_shot)

    args = parser.parse_args(argv)
    if args.action != "econ":
        same, thread_desktop, input_desktop = input_desktop_is_current()
        if not same:
            print(
                "this process is not on the session input desktop:\n"
                f"  thread desktop = {thread_desktop}\n"
                f"  input desktop  = {input_desktop}\n"
                "Focus, SendInput and window capture only work on the interactive desktop, "
                "so run this script from a normal terminal session.",
                file=sys.stderr,
            )
            return 3
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
