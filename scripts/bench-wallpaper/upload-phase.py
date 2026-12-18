"""Exercise immediate/animated routing on an isolated compositor using only public CLI calls."""

import argparse
from contextlib import ExitStack
from hashlib import sha256
from io import BytesIO
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from PIL import Image

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from visual import private_session, stop
from session import kdl, playlist, wait, child_presenters

p = argparse.ArgumentParser(description=__doc__)
p.add_argument("binary", type=Path)
p.add_argument("out", type=Path)
p.add_argument("animated", type=int)
p.add_argument("--render-node", default="/dev/dri/renderD128")
a = p.parse_args()
a.binary = a.binary.resolve()
out = a.out.resolve()
out.mkdir()
for name, rgb in [("red", (255, 0, 0)), ("blue", (0, 0, 255)), ("green", (0, 255, 0))]:
    Image.new("RGB", (12, 9), rgb).save(out / f"{name}.png")
config = out / "wall.kdl"
config.write_text(
    kdl(playlist("*", ["red.png", "blue.png", "green.png"], transition=bool(a.animated)))
)
with ExitStack() as stack:
    env = private_session(out / "wayland", a.render_node, stack, shutil.which("labwc"))
    env.update(
        XDG_CACHE_HOME=str(out / "private-cache"),
        XDG_CONFIG_HOME=str(out / "private-config"),
        GAYBAR_WALLPAPER_VALIDATION="1",
        VK_LAYER_VALIDATE_SYNC="1",
    )
    for k in ("GAYBAR_CONTROL_SOCKET", "WAYLAND_DEBUG"):
        env.pop(k, None)
    log_path = out / "host.log"
    log = stack.enter_context(log_path.open("wb"))
    app = subprocess.Popen([a.binary, "run", config], env=env, stdout=log, stderr=log)
    stack.callback(stop, app)

    def capture():
        r = subprocess.run(
            [shutil.which("grim"), "-o", "HEADLESS-1", "-"], env=env, capture_output=True, timeout=3
        )
        if r.returncode:
            return None
        with Image.open(BytesIO(r.stdout)) as image:
            image = image.convert("RGB")
            px = image.getpixel((image.width // 2, image.height // 2))
            return px, sha256(image.tobytes()).hexdigest(), image.size

    def solid(rgb):
        c = capture()
        if c and c[0] == rgb:
            expected = sha256(bytes(rgb) * (c[2][0] * c[2][1])).hexdigest()
            return c if c[1] == expected else None
        return None

    wait(lambda: solid((255, 0, 0)), 15)
    old = solid((255, 0, 0))
    assert old
    workers = child_presenters(app.pid)
    assert len(workers) == 1, workers
    root = out / "private-cache" / "gaybar-wallpaper"
    live = set()
    for descriptor in Path(f"/proc/{workers[0]}/fd").iterdir():
        try:
            st = descriptor.stat()
        except FileNotFoundError:
            continue
        if st.st_size == old[2][0] * old[2][1] * 4:
            live.add((st.st_dev, st.st_ino))
    owned = []
    for candidate in root.iterdir():
        st = candidate.stat()
        if (st.st_dev, st.st_ino) in live:
            with candidate.open("rb") as stream:
                if stream.read(4) == bytes([255, 0, 0, 255]):
                    owned.append(candidate)
    assert len(owned) == 1, owned
    path = owned[0]
    cache_data = path.read_bytes()
    path.write_bytes(b"")

    def step():
        q = subprocess.run([a.binary, "wallpaper", "next"], env=env, capture_output=True, timeout=4)
        assert q.returncode == 0, (q.stdout, q.stderr)

    before = log_path.stat().st_size
    step()
    if a.animated:
        wait(lambda: "upload failed" in log_path.read_text()[before:], 12)
        assert solid((255, 0, 0)) == old
        path.write_bytes(cache_data)
        step()
        wait(lambda: solid((0, 255, 0)), 15)
    else:
        wait(lambda: solid((0, 0, 255)), 12)
        assert "upload failed" not in log_path.read_text()[before:]
    end = capture()
    assert app.poll() is None and "Validation Error:" not in log_path.read_text()
    assert workers == child_presenters(app.pid)
    print(
        json.dumps(
            {
                "animated": bool(a.animated),
                "old": old,
                "final": end,
                "worker_survives": workers == child_presenters(app.pid),
                "corrupt_size": len(cache_data),
                "old_cache_sha256": sha256(cache_data).hexdigest(),
            }
        )
    )
