import contextlib
import os
import re
import select
import struct
import subprocess as sp
import tempfile
import time
from pathlib import Path

here = Path(os.environ["GB_BENCH_HELPERS"])
weston = os.environ["GB_BENCH_WESTON"]
niri = os.environ["GB_BENCH_NIRI"]
native = os.environ["GB_BENCH_CANDIDATE"]
baseline = os.environ["GB_BENCH_BASELINE"]
taskset = os.environ["GB_BENCH_TASKSET"]
BAR_CPU, NIRI_CPU, WESTON_CPU, DRIVER_CPU = map(
    int, os.environ["GB_BENCH_CPUS"].split(",")
)


def wait_for(cond, timeout=12):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        result = cond()
        if result:
            return result
        time.sleep(0.0005)
    raise TimeoutError("waiting for " + repr(cond))


def stop(p):
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=4)
        except sp.TimeoutExpired:
            p.kill()
            p.wait()


def read_events(path):
    try:
        s = Path(path).read_bytes()
    except FileNotFoundError:
        return []
    assert len(s) % 32 == 0
    return list(struct.iter_unpack("=QQQQ", s))


def presented(path):
    return [e for e in read_events(path) if e[0] == 2]


def wire(path):
    s = path.read_text()
    keys = {
        "effects": "get_background_effect",
        "regions": "set_blur_region",
        "adds": "add",
        "commits": "commit",
        "attach": "attach",
        "feedback": "feedback",
    }
    counts = {k: 0 for k in keys}
    total = 0
    for l in s.splitlines():
        if " -> " not in l:
            continue
        total += 1
        m = re.search(r" -> (\w+)[#@]\d+\.(\w+)\(", l)
        if not m:
            continue
        iface, op = m.groups()
        for k, v in keys.items():
            if (
                v == op
                and (k != "adds" or iface == "wl_region")
                and (k not in ("attach", "commits") or iface == "wl_surface")
            ):
                counts[k] += 1
    return counts | {"requests": total}


def tree(pid):
    answer = set()

    def visit(p):
        if p in answer or not Path("/proc", str(p)).exists():
            return
        answer.add(p)
        for t in Path("/proc", str(p), "task").glob("*/children"):
            try:
                for c in t.read_text().split():
                    visit(int(c))
            except FileNotFoundError:
                pass

    visit(pid)
    return sorted(answer)


def usage(pid, details=False):
    ids = tree(pid)
    cpu = 0
    rss = pss = fds = 0
    for p in ids:
        try:
            cpu += sum(
                int(t.read_text().split()[0])
                for t in Path("/proc", str(p), "task").glob("*/schedstat")
            )
            if details:
                m = Path("/proc", str(p), "smaps_rollup").read_text()
                pss += int(re.search(r"^Pss:\s+(\d+)", m, re.M)[1])
                rss += int(re.search(r"^Rss:\s+(\d+)", m, re.M)[1])
                fds += len(list(Path("/proc", str(p), "fd").iterdir()))
        except (FileNotFoundError, ProcessLookupError):
            pass
    return dict(cpu=cpu, pss_kib=pss, rss_kib=rss, fd=fds, live_processes=len(ids))


class Stack:
    def __init__(self, out):
        self.scope = contextlib.ExitStack()
        try:
            self._start(out)
        except BaseException:
            self.scope.close()
            raise

    def _start(self, out):
        self.out = Path(out)
        self.out.mkdir(parents=True, exist_ok=False)
        temp = self.scope.enter_context(
            tempfile.TemporaryDirectory(prefix="gb-natbench-")
        )
        self.d = Path(temp)
        self.env = {
            k: v
            for k, v in os.environ.items()
            if not k.startswith(("GAYBAR_", "GB_WALL_", "GB_BENCH_"))
            and k
            not in (
                "DISPLAY",
                "WAYLAND_DISPLAY",
                "WAYLAND_SOCKET",
                "NIRI_SOCKET",
                "LD_PRELOAD",
                "GB_BENCH_EVENTS",
                "GB_BENCH_NO_BLUR",
                "WAYLAND_DEBUG",
            )
        }
        self.env.update(
            XDG_RUNTIME_DIR=temp,
            XDG_CONFIG_HOME=str(self.out / "config"),
            XDG_DATA_HOME=str(self.out / "data"),
            XDG_CACHE_HOME=str(self.out / "cache"),
            XDG_STATE_HOME=str(self.out / "state"),
            DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(self.d / "no-bus"),
            NO_AT_BRIDGE="1",
            PYTHONDONTWRITEBYTECODE="1",
        )
        (self.out / "cache/fontconfig").mkdir(parents=True, exist_ok=True)
        self.w = self.launch(
            "weston",
            [
                weston,
                "--backend=headless",
                "--renderer=gl",
                "--socket=parent",
                "--width=1280",
                "--height=800",
                "--no-config",
                "--idle-time=0",
                "--log=" + str(self.out / "weston-server.log"),
            ],
            core=WESTON_CPU,
        )
        self.scope.callback(stop, self.w)
        wait_for(lambda: (self.d / "parent").is_socket())
        cfg = self.out / "niri.kdl"
        cfg.write_text(
            'output "winit" { scale 1.25; }\nprefer-no-csd\nhotkey-overlay { skip-at-startup; }\nanimations { off; }\nlayer-rule { background-effect { xray false; }; }\n'
        )
        self.n = self.launch(
            "niri",
            [niri, "-c", str(cfg)],
            core=NIRI_CPU,
            opts={"WAYLAND_DISPLAY": "parent"},
        )
        self.scope.callback(stop, self.n)
        sock = wait_for(
            lambda: next((p for p in self.d.glob("wayland-*") if p.is_socket()), None)
        )
        self.env["WAYLAND_DISPLAY"] = sock.name

    def launch(self, name, args, core, opts=None, stdin=sp.DEVNULL, stdout=None):
        out = open(self.out / (name + ".log"), "wb")
        try:
            # The Python runner already has an affinity constraint. taskset performs one exec then disappears.
            return sp.Popen(
                [taskset, "-c", str(core)] + args,
                env=self.env | (opts or {}),
                stdin=stdin,
                stdout=out if stdout is None else stdout,
                stderr=out,
            )
        finally:
            out.close()

    def close(self):
        self.scope.close()


def panel(shape, variant=0):
    rows = {
        "three": [(32, 4, 112, 40), (80, 4, 112, 40), (248, 4, 88, 40)],
        "dense": [(4 + 8 * x, 4 + 8 * y, 6, 6) for y in range(8) for x in range(116)],
    }
    height = 96 if shape == "dense" else 48
    g = "glass style=regular appearance=dark radius=15 backdrop=auto"
    if shape in rows:
        r = rows[shape]
        g += (
            " { elements { "
            + "".join(
                "- " + " ".join(map(str, (x + variant, y, w, h))) + "; "
                for x, y, w, h in r
            )
            + "} }"
        )
    if shape == "plain":
        g = ""
    return (
        'schema 1\nruntime renderer=skia-software-sdr\ntheme background="#00000000"\nview main layout=row { text "" { style width=12 height=12 background="#abcdef" } }\noutput view=main height='
        + str(height)
        + " exclusive_zone=0 layer=top edge=top input_region=none color_policy=compositor-default {\n"
        + g
        + "\n}\n"
    )


def envpanel(st, name, hide=False, trace=False):
    ev = st.out / (name + ".ev")
    ev.touch(exist_ok=False)
    sock = st.d / (name + ".sock")
    env = {
        "LD_PRELOAD": str(here / "observe.so"),
        "GB_BENCH_EVENTS": str(ev),
        "GAYBAR_CONTROL_SOCKET": str(sock),
    }
    if hide:
        env["GB_BENCH_NO_BLUR"] = "1"
    if trace:
        env["WAYLAND_DEBUG"] = "client"
    return ev, sock, env


def gpu(pid):
    counters = {}
    drivers = set()
    try:
        fds = list(Path("/proc", str(pid), "fdinfo").iterdir())
    except OSError:
        return {}, []
    for fd in fds:
        try:
            t = fd.read_text()
        except OSError:
            continue
        d = re.search(r"^drm-client-id:\s+(\d+)", t, re.M)
        b = re.search(r"^drm-pdev:\s+(\S+)", t, re.M)
        if not (d and b):
            continue
        drivers.add(b[1])
        client = (b[1], d[1])
        if client in counters:
            continue
        vals = {}
        for engine, val, unit in re.findall(
            r"^drm-engine-([^:]+):\s*(\d+)\s*(\S+)", t, re.M
        ):
            if unit == "ns":
                vals[engine] = int(val)
        counters[client] = vals
    return {
        engine: sum(metrics.get(engine, 0) for metrics in counters.values())
        for engine in sorted({k for v in counters.values() for k in v})
    }, sorted(drivers)


def backdrop(st):
    p = st.launch(
        "pulse", [here / "pulse"], core=DRIVER_CPU, stdin=sp.PIPE, stdout=sp.PIPE
    )
    st.scope.callback(stop, p)

    def sample():
        if not select.select([p.stdout], [], [], 8)[0]:
            raise RuntimeError("pulse timeout")
        a = p.stdout.readline()
        assert a and len(a.split()) == 2, a
        submitted, shown = map(int, a.split())
        assert submitted <= shown < 2**64 - 1
        return (shown - submitted) / 1e6

    sample()

    def pulse():
        p.stdin.write(b"x")
        p.stdin.flush()
        return sample()

    return pulse
