"""Helpers for SonoBus's tests: private sound systems, a connection server
and SonoBus instances driven through their control sockets.

Everything here must run inside tests/private.sh (no network but loopback,
no sound cards, a /tmp of its own). Each SonoBus gets a PipeWire of its
own: its own XDG_RUNTIME_DIR, a made-up microphone ("mic", fed through the
null sink "mic_in") and made-up speakers ("speakers", a null sink whose
monitor is recorded). Nothing reaches a real sound card or a real server.
"""

import json
import math
import os
import shutil
import socket
import struct
import subprocess
import threading
import time

RATE = 48000
started = []          # every process a test started, stopped at the end
failures = []


def check(ok, what):
    print(("ok    " if ok else "FAIL  ") + what, flush=True)
    if not ok:
        failures.append(what)
    return ok


def wait_for(fn, seconds=10.0, step=0.1):
    end = time.monotonic() + seconds
    while True:
        got = fn()
        if got or time.monotonic() > end:
            return got
        time.sleep(step)


def background(cmd, env, log):
    p = subprocess.Popen(cmd, env=env, stdout=log, stderr=subprocess.STDOUT,
                         stdin=subprocess.DEVNULL)
    started.append(p)
    return p


def stop(p, wait=5):
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(wait)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()


def stop_all():
    for p in reversed(started):
        stop(p)
        if p.stdin:
            try:
                p.stdin.close()
            except OSError:
                pass
    started.clear()


def proved_private():
    """Stop at once unless this really is the private world."""
    if os.path.isdir("/dev/snd") and os.listdir("/dev/snd"):
        raise SystemExit("Sound cards can be seen here; run this inside tests/private.sh.")
    for k in ("WAYLAND_DISPLAY", "PIPEWIRE_REMOTE", "PULSE_SERVER"):
        if k in os.environ:
            raise SystemExit(f"{k} is set; run this inside tests/private.sh.")
    if os.environ.get("XDG_RUNTIME_DIR", "").startswith("/run/user"):
        raise SystemExit("XDG_RUNTIME_DIR is the person's own; run this inside tests/private.sh.")
    # no network but loopback (asked of this network namespace, not of /sys)
    ifaces = [name for _i, name in socket.if_nameindex()]
    if ifaces != ["lo"]:
        raise SystemExit(f"Network interfaces other than lo can be seen ({ifaces}); "
                         "run this inside tests/private.sh.")


# ---------- one private sound system ----------

class Sound:
    """A PipeWire of its own, in folder/run, with a made-up microphone and
    made-up speakers."""

    def __init__(self, folder):
        self.folder = folder
        self.run = os.path.join(folder, "run")
        self.home = os.path.join(folder, "home")
        for d in (self.home, os.path.join(folder, "config"), os.path.join(folder, "state"),
                  os.path.join(folder, "data"), os.path.join(folder, "cache")):
            os.makedirs(d, exist_ok=True)
        os.makedirs(self.run, mode=0o700, exist_ok=True)
        pw = os.path.realpath(shutil.which("pipewire"))
        wp = os.path.realpath(shutil.which("wireplumber"))
        self.env = {
            "PATH": os.environ["PATH"], "LANG": "C.UTF-8",
            "HOME": self.home, "USER": os.environ.get("USER", "tester"),
            "XDG_RUNTIME_DIR": self.run, "PIPEWIRE_RUNTIME_DIR": self.run,
            "XDG_CONFIG_HOME": os.path.join(folder, "config"),
            "XDG_STATE_HOME": os.path.join(folder, "state"),
            "XDG_DATA_HOME": os.path.join(folder, "data"),
            "XDG_CACHE_HOME": os.path.join(folder, "cache"),
            "PULSE_SERVER": f"unix:{self.run}/pulse/native",
            "PULSE_RUNTIME_PATH": os.path.join(self.run, "pulse"),
            "DBUS_SYSTEM_BUS_ADDRESS": f"unix:path={self.run}/no-system-bus",
            "PIPEWIRE_CONFIG_DIR": os.path.join(os.path.dirname(os.path.dirname(pw)), "share", "pipewire"),
            "WIREPLUMBER_CONFIG_DIR": os.path.join(os.path.dirname(os.path.dirname(wp)), "share", "wireplumber"),
            "GIO_USE_VFS": "local", "NO_AT_BRIDGE": "1",
        }
        if os.environ.get("DBUS_SESSION_BUS_ADDRESS"):
            self.env["DBUS_SESSION_BUS_ADDRESS"] = os.environ["DBUS_SESSION_BUS_ADDRESS"]
        self.log = open(os.path.join(folder, "sound.log"), "a")
        self.tone_thread = None
        self.tone_proc = None

    def sh(self, *cmd, timeout=15):
        try:
            r = subprocess.run(list(cmd), env=self.env, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            return ""
        return r.stdout if r.returncode == 0 else ""

    def start(self):
        background(["pipewire"], self.env, self.log)
        if not wait_for(lambda: os.path.exists(os.path.join(self.run, "pipewire-0")), 10):
            raise SystemExit("A private PipeWire did not start.")
        background(["wireplumber", "-p", "policy"], self.env, self.log)
        background(["pipewire-pulse"], self.env, self.log)
        info = wait_for(lambda: self.sh("pactl", "info"), 15)
        if f"Server String: unix:{self.run}/pulse/native" not in info:
            raise SystemExit("pactl does not talk to the private sound system:\n" + info)
        self.sh("pactl", "load-module", "module-null-sink", "sink_name=speakers", f"rate={RATE}",
                "channels=2", "sink_properties=device.description=speakers")
        self.sh("pactl", "load-module", "module-null-sink", "sink_name=mic_in", f"rate={RATE}",
                "channels=2", "sink_properties=device.description=mic_in")
        self.sh("pactl", "load-module", "module-remap-source", "master=mic_in.monitor",
                "source_name=mic", "source_properties=device.description=mic")
        wait_for(lambda: "speakers" in self.sh("pactl", "list", "short", "sinks")
                 and "mic\t" in self.sh("pactl", "list", "short", "sources"))
        self.sh("pactl", "set-default-sink", "speakers")
        self.sh("pactl", "set-default-source", "mic")
        return wait_for(lambda: self.sh("pactl", "get-default-sink").strip() == "speakers"
                        and self.sh("pactl", "get-default-source").strip() == "mic")

    # a steady sine tone into the made-up microphone, until stopped
    def play_tone(self, freq=440.0, dbfs=-12.0):
        amp = int(32767 * 10 ** (dbfs / 20.0))
        self.tone_proc = subprocess.Popen(
            ["pacat", "--playback", "--device=mic_in", "--format=s16le", f"--rate={RATE}",
             "--channels=2", "--raw", "--latency-msec=50"],
            env=self.env, stdin=subprocess.PIPE, stdout=self.log, stderr=subprocess.STDOUT)
        started.append(self.tone_proc)
        n = RATE // 10
        chunk = bytearray()
        for i in range(n):
            v = int(amp * math.sin(2 * math.pi * freq * i / RATE))
            chunk += struct.pack("<hh", v, v)
        chunk = bytes(chunk)   # 0.1 s, a whole number of periods at 440 Hz

        def feed():
            try:
                while self.tone_proc.poll() is None:
                    self.tone_proc.stdin.write(chunk)
                    self.tone_proc.stdin.flush()
            except (BrokenPipeError, ValueError, OSError):
                pass
        self.tone_thread = threading.Thread(target=feed, daemon=True)
        self.tone_thread.start()

    def record(self, seconds=1.0):
        """What the made-up speakers play for that long: two lists of samples
        (left, right), from -1 to 1."""
        p = subprocess.Popen(
            ["parec", "--device=speakers.monitor", "--format=s16le", f"--rate={RATE}",
             "--channels=2", "--raw", "--latency-msec=20"],
            env=self.env, stdout=subprocess.PIPE, stderr=self.log)
        want = int(seconds * RATE) * 4
        skip = int(0.1 * RATE) * 4      # what was in the buffers before
        data = b""
        end = time.monotonic() + seconds + 5
        while len(data) < want + skip and time.monotonic() < end:
            got = p.stdout.read1(65536) if hasattr(p.stdout, "read1") else p.stdout.read(4096)
            if not got:
                break
            data += got
        stop(p)
        data = data[skip:skip + want]
        n = len(data) // 4
        vals = struct.unpack(f"<{n * 2}h", data[:n * 4])
        return [v / 32768.0 for v in vals[0::2]], [v / 32768.0 for v in vals[1::2]]


def rms_db(xs):
    if not xs:
        return -120.0
    r = math.sqrt(sum(x * x for x in xs) / len(xs))
    return 20 * math.log10(max(r, 1e-6))


def tone_db(xs, freq=440.0, rate=RATE):
    """How loud the tone at freq is in xs (dBFS of a sine), by a Goertzel
    filter: other sounds and noise hardly count."""
    if not xs:
        return -120.0
    k = 2 * math.cos(2 * math.pi * freq / rate)
    s1 = s2 = 0.0
    for x in xs:
        s1, s2 = x + k * s1 - s2, s1
    power = max(0.0, s1 * s1 + s2 * s2 - k * s1 * s2)
    amp = 2 * math.sqrt(power) / len(xs)      # the sine's peak
    return 20 * math.log10(max(amp / math.sqrt(2), 1e-6))


def heard(sound, seconds=1.0):
    """(tone in the left, tone in the right, both), in dBFS: the middle one of
    four measurements, so a moment's dropout does not count."""
    left, right = sound.record(seconds)
    n = max(1, len(left) // 4)

    def median(xs):
        vals = sorted(tone_db(xs[i:i + n]) for i in range(0, max(1, len(xs) - n + 1), n))
        return vals[len(vals) // 2]
    both = [(a + b) / 2 for a, b in zip(left, right)]
    return median(left), median(right), median(both)


# ---------- SonoBus and its control socket ----------

class SonoBus:
    def __init__(self, binary, sound, name):
        self.binary = binary
        self.sound = sound
        self.name = name
        self.path = os.path.join(sound.run, "sb.sock")
        self.proc = None
        self.sock = None
        self.buf = b""
        self.events = []
        self.next_id = 1
        self.lock = threading.Lock()

    def start(self, extra=()):
        log = open(os.path.join(self.sound.folder, "sonobus.log"), "a")
        self.proc = background([self.binary, "--headless", "--control-socket", self.path, *extra],
                               self.sound.env, log)
        self.sock = wait_for(self._connect, 20, 0.2)
        if not self.sock:
            raise SystemExit(f"SonoBus {self.name} did not answer on {self.path}")
        hello = self.wait_event("hello", 5)
        return hello

    def _connect(self):
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(self.path)
            s.settimeout(0.2)
            return s
        except OSError:
            return None

    def _read(self, timeout):
        end = time.monotonic() + timeout
        while b"\n" not in self.buf and time.monotonic() < end:
            try:
                got = self.sock.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                return None
            if not got:
                return None
            self.buf += got
        if b"\n" not in self.buf:
            return None
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def call(self, cmd, timeout=10, **args):
        rid = self.next_id
        self.next_id += 1
        self.sock.sendall((json.dumps(dict(args, cmd=cmd, id=rid)) + "\n").encode())
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            msg = self._read(end - time.monotonic())
            if msg is None:
                break
            if "event" in msg and "id" not in msg:
                self.events.append(msg)
            elif msg.get("id") == rid:
                return msg
        return {"ok": False, "error": f"no answer to {cmd}"}

    def wait_event(self, name, timeout=10, pred=None):
        end = time.monotonic() + timeout
        while True:
            for i, e in enumerate(self.events):
                if e.get("event") == name and (pred is None or pred(e)):
                    return self.events.pop(i)
            if time.monotonic() > end:
                return None
            msg = self._read(min(0.5, max(0.05, end - time.monotonic())))
            if msg is not None:
                self.events.append(msg)

    def open_audio(self, tries=10):
        """Open PipeWire's ALSA device. A PipeWire that has only just started
        may not take it yet (it happened on a loaded computer): try again."""
        r = {}
        for _ in range(tries):
            r = self.call("set_audio", type="ALSA", input="PipeWire Sound Server",
                          output="PipeWire Sound Server")
            if r.get("ok") and r.get("running"):
                return r
            time.sleep(1)
        print(f"      {self.name}: the sound device did not open: {r}", flush=True)
        return r

    def peer(self, who):
        r = self.call("peers")
        for p in r.get("peers", []):
            if p.get("name") == who:
                return p
        return None

    def quit(self):
        try:
            self.call("quit", timeout=3)
        except OSError:
            pass
        try:
            self.proc.wait(15)
        except subprocess.TimeoutExpired:
            stop(self.proc)
        if self.sock:
            self.sock.close()
            self.sock = None
        return self.proc.returncode


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port
