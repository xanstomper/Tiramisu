#!/usr/bin/env python3
"""Serve the genuine Steam Big Picture window on a private Linux X server."""

import argparse
import ctypes as c
import hmac
import ipaddress
import os
from pathlib import Path
import secrets
import signal
import socketserver
import ssl
import struct
import subprocess
import sys
import threading
import time

MAGIC = b"TIRAMISU-STEAM/1 "
MAX_EVENTS = 96
MAX_FRAME = 1024 * 1024
WIDTH, HEIGHT = 1280, 720
KEYS = {
    8: "BackSpace", 9: "Tab", 13: "Return", 16: "Shift_L",
    17: "Control_L", 18: "Alt_L", 27: "Escape", 32: "space",
    33: "Page_Up", 34: "Page_Down", 35: "End", 36: "Home",
    37: "Left", 38: "Up", 39: "Right", 40: "Down", 45: "Insert", 46: "Delete",
    186: "semicolon", 187: "equal", 188: "comma", 189: "minus", 190: "period",
    191: "slash", 192: "grave", 219: "bracketleft", 220: "backslash",
    221: "bracketright", 222: "apostrophe",
    **{code: chr(code).lower() for code in (*range(48, 58), *range(65, 91))},
}


class XInput:
    def __init__(self):
        self.x11 = c.CDLL("libX11.so.6")
        self.xt = c.CDLL("libXtst.so.6")
        self.x11.XOpenDisplay.argtypes = [c.c_char_p]
        self.x11.XOpenDisplay.restype = c.c_void_p
        self.x11.XCloseDisplay.argtypes = [c.c_void_p]
        self.x11.XStringToKeysym.argtypes = [c.c_char_p]
        self.x11.XStringToKeysym.restype = c.c_ulong
        self.x11.XKeysymToKeycode.argtypes = [c.c_void_p, c.c_ulong]
        self.x11.XKeysymToKeycode.restype = c.c_uint8
        self.x11.XFlush.argtypes = [c.c_void_p]
        for name in ("XTestFakeKeyEvent", "XTestFakeButtonEvent"):
            getattr(self.xt, name).argtypes = [c.c_void_p, c.c_uint, c.c_int, c.c_ulong]
        self.xt.XTestFakeMotionEvent.argtypes = [c.c_void_p, c.c_int, c.c_int, c.c_int, c.c_ulong]
        self.display = self.x11.XOpenDisplay(None)
        if not self.display:
            raise RuntimeError("could not connect to the private X server")
        self.keys = set()
        self.buttons = set()
        self.keycodes = {key: self.x11.XKeysymToKeycode(
            self.display, self.x11.XStringToKeysym(name.encode("ascii"))) for key, name in KEYS.items()}

    def event(self, kind, code, x, y):
        if kind in (1, 2) and (key := self.keycodes.get(code)):
            self.xt.XTestFakeKeyEvent(self.display, key, kind == 1, 0)
            (self.keys.add if kind == 1 else self.keys.discard)(key)
        elif kind == 3:
            self.xt.XTestFakeMotionEvent(
                self.display, 0, x * (WIDTH - 1) // 65535, y * (HEIGHT - 1) // 65535, 0)
        elif kind in (4, 5) and code in (1, 2, 3):
            self.xt.XTestFakeButtonEvent(self.display, code, kind == 4, 0)
            (self.buttons.add if kind == 4 else self.buttons.discard)(code)
        elif kind == 6 and code in (4, 5):
            self.xt.XTestFakeButtonEvent(self.display, code, True, 0)
            self.xt.XTestFakeButtonEvent(self.display, code, False, 0)

    def close(self):
        for code in self.keys:
            self.xt.XTestFakeKeyEvent(self.display, code, False, 0)
        for code in self.buttons:
            self.xt.XTestFakeButtonEvent(self.display, code, False, 0)
        self.x11.XFlush(self.display)
        self.x11.XCloseDisplay(self.display)


class Capture:
    def __init__(self, env):
        self.frame = b""
        self.serial = 0
        self.ready = threading.Condition()
        self.process = subprocess.Popen([
            "ffmpeg", "-nostdin", "-loglevel", "warning", "-f", "x11grab",
            "-framerate", "24", "-video_size", f"{WIDTH}x{HEIGHT}", "-draw_mouse", "0",
            "-i", env["DISPLAY"], "-an", "-c:v", "mjpeg", "-threads", "2",
            "-q:v", "5", "-f", "image2pipe", "pipe:1",
        ], env=env, stdout=subprocess.PIPE)
        threading.Thread(target=self.read_frames, daemon=True).start()

    def read_frames(self):
        pending = bytearray()
        while chunk := self.process.stdout.read1(65536):
            pending.extend(chunk)
            while True:
                start = pending.find(b"\xff\xd8")
                if start < 0:
                    del pending[:-1]
                    break
                end = pending.find(b"\xff\xd9", start + 2)
                if end < 0:
                    del pending[:start]
                    if len(pending) > MAX_FRAME:
                        pending.clear()
                    break
                if end + 2 - start <= MAX_FRAME:
                    with self.ready:
                        self.frame = bytes(pending[start:end + 2])
                        self.serial += 1
                        self.ready.notify()
                del pending[:end + 2]

    def next_frame(self, previous):
        with self.ready:
            if not self.ready.wait_for(lambda: self.serial != previous, timeout=0.2):
                return previous, b""
            return self.serial, self.frame


def read_exact(stream, count):
    data = stream.read(count)
    if len(data) != count:
        raise EOFError
    return data


class SteamSession(socketserver.StreamRequestHandler):
    def handle(self):
        self.connection.settimeout(5)
        try:
            expected = MAGIC + self.server.token + b"\n"
            received = read_exact(self.rfile, len(expected))
            if not hmac.compare_digest(received, expected):
                self.wfile.write(b"\x00")
                return
            with self.server.active:
                self.wfile.write(b"\x01")
                self.stream()
        except (EOFError, OSError):
            pass

    def stream(self):
        xinput = XInput()
        serial = 0
        try:
            while True:
                count = read_exact(self.rfile, 1)[0]
                if count > MAX_EVENTS:
                    return
                for event in struct.iter_unpack("!BBHH", read_exact(self.rfile, count * 6)):
                    xinput.event(*event)
                xinput.x11.XFlush(xinput.display)
                serial, image = self.server.capture.next_frame(serial)
                self.wfile.write(struct.pack("!I", len(image)) + image)
        finally:
            xinput.close()


class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

    def get_request(self):
        conn, address = super().get_request()
        conn.settimeout(3)
        try:
            return self.tls.wrap_socket(conn, server_side=True), address
        except OSError:
            conn.close()
            raise


def start_x11(state):
    for display_number in range(220, 250):
        if Path(f"/tmp/.X11-unix/X{display_number}").exists() or Path(f"/tmp/.X{display_number}-lock").exists():
            continue
        auth = state / "xauthority"
        auth.touch(mode=0o600, exist_ok=True)
        env = {**os.environ, "DISPLAY": f":{display_number}", "XAUTHORITY": str(auth)}
        subprocess.run(["xauth", "-f", str(auth), "add", env["DISPLAY"],
                        "MIT-MAGIC-COOKIE-1", secrets.token_hex(16)], check=True)
        xvfb = subprocess.Popen([
            "Xvfb", env["DISPLAY"], "-screen", "0", f"{WIDTH}x{HEIGHT}x24", "-nolisten", "tcp",
            "-auth", str(auth), "-noreset",
        ])
        for _ in range(30):
            if xvfb.poll() is not None:
                break
            if subprocess.run(["xdpyinfo"], env=env, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL).returncode == 0:
                return xvfb, env
            time.sleep(0.1)
        xvfb.terminate()
        xvfb.wait()
    raise RuntimeError("could not start a private X display")


def make_pairing(state, listen, port):
    cert = state / "steam-desktop.crt"
    key = state / "steam-desktop.key"
    token = state / "pairing.token"
    if not cert.exists() or not key.exists():
        subprocess.run([
            "openssl", "req", "-new", "-newkey", "rsa:2048", "-nodes", "-x509", "-days", "365",
            "-subj", "/CN=Tiramisu Steam Desktop", "-addext", f"subjectAltName=IP:{listen}",
            "-keyout", str(key), "-out", str(cert),
        ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if not token.exists():
        token.write_text(secrets.token_hex(32), encoding="ascii")
    credential = token.read_bytes().strip()
    fingerprint = subprocess.check_output(
        ["openssl", "x509", "-in", str(cert), "-noout", "-fingerprint", "-sha256"], text=True
    ).strip().split("=", 1)[1].replace(":", "").lower()
    (state / "steam-desktop.ini").write_text(
        f"host={listen}\nport={port}\nsha256={fingerprint}\ntoken={credential.decode('ascii')}\n",
        encoding="ascii")
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.minimum_version = ssl.TLSVersion.TLSv1_2
    tls.load_cert_chain(cert, key)
    return tls, credential


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--listen", type=ipaddress.IPv4Address, default=ipaddress.IPv4Address("127.0.0.1"))
    parser.add_argument("--port", type=int, default=47992)
    parser.add_argument("--state", type=Path, default=Path.home() / ".local/state/tiramisu-steam-desktop")
    args = parser.parse_args()
    if args.listen.is_unspecified or not 1 <= args.port <= 65535:
        parser.error("specify a PC IP address and a valid port")
    if subprocess.run(["pgrep", "-u", str(os.getuid()), "-x", "steam"],
                      stdout=subprocess.DEVNULL).returncode == 0:
        parser.error("Steam is already running on the PC. Close it before starting the dedicated session.")
    os.umask(0o077)
    args.state.mkdir(mode=0o700, parents=True, exist_ok=True)
    os.chmod(args.state, 0o700)
    tls, token = make_pairing(args.state, args.listen, args.port)
    with Server((str(args.listen), args.port), SteamSession) as server:
        xvfb, env = start_x11(args.state)
        managed = [xvfb]
        try:
            os.environ.update(DISPLAY=env["DISPLAY"], XAUTHORITY=env["XAUTHORITY"])
            managed.append(subprocess.Popen(["openbox"], env=env))
            managed.append(subprocess.Popen(["steam", "-bigpicture"], env=env, start_new_session=True))
            server.capture = Capture(env)
            managed.append(server.capture.process)
            server.tls, server.token, server.active = tls, token, threading.Lock()
            print(f"Steam Desktop listening on {args.listen}:{args.port}", flush=True)
            print(f"Xbox pairing file: {args.state / 'steam-desktop.ini'}", flush=True)
            server.serve_forever()
        finally:
            for process in reversed(managed):
                if process.poll() is None:
                    process.terminate()
            for process in reversed(managed):
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    try:
        main()
    except KeyboardInterrupt:
        pass
