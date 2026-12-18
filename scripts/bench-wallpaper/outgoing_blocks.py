#!/usr/bin/env python3
"""Qualify the outgoing image's block storage: byte-identical frames against a control,
retained source memory, and buffer lifetimes under back-to-back submission."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent

# name, width, height, scale, A, B, style (1 clear), motion (1 lens), origin x, origin y,
# direction x, frames, tint, sequence (0 forward, 1 probe and restart, 2 shuffled,
# 3 turning back), shader-side blending
SCENARIOS = [
    ("sweep", 1366, 768, "1", "synth:1", "synth:2", 1, 0, .5, .5, 1, 120, "0", 0, 0),
    ("sweep-reversed", 2560, 1440, "1", "synth:3", "synth:4", 1, 0, .3, .75, -1, 120, "0", 0, 0),
    ("lens-regular-tint", 2560, 1440, "1.5", "synth:5", "synth:6", 0, 1, .3, .7, 1, 96, "29c78f80", 0, 0),
    ("probe-then-restart", 1920, 1080, "1", "synth:7", "synth:8", 1, 1, .5, .5, 1, 96, "0", 1, 0),
    ("shuffled", 1920, 1080, "2", "synth:9", "synth:10", 1, 0, .25, .5, 1, 96, "0", 2, 0),
    ("turning-back", 1600, 900, "1.25", "synth:11", "synth:12", 0, 0, .7, .5, -1, 96, "a0503cc0", 3, 0),
    ("shader-blending", 1600, 900, "1", "synth:13", "synth:14", 1, 1, .4, .6, 1, 72, "0", 0, 1),
    ("split-reveal", 3640, 1876, "1", "synth:17", "synth:18", 1, 1, .5, .5, 1, 48, "0", 0, 0),
    ("translucent-input", 1600, 900, "1", "synth:31", "synthA:32", 1, 0, .5, .5, 1, 48, "0", 0, 0),
]

# Drops the release guard so the oracle has something to find.
MUTATION = (
    "    for (unsigned s = 0; s < 2; ++s)\n"
    "        if (block->used_serial[s] && o->slots[s].pending &&\n"
    "            o->slots[s].serial == block->used_serial[s])\n"
    "            return false;\n"
    "    return true;\n",
    "    (void)o;\n    (void)block;\n    return true;\n",
)


def shaders(checkout, dest):
    subprocess.run([sys.executable, checkout / "src/wallpaper/shaders/build.py", dest], check=True,
                   stdout=subprocess.DEVNULL)
    return dest


def build(out, name, checkout, spv, compiler, defines=(), renderer_dir=None):
    work = out / name
    work.mkdir()
    flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "vulkan", "libdrm"], text=True)
    src = checkout / "src"
    cmd = [compiler, "-std=c23", "-O2", "-ffp-contract=off", "-DNDEBUG", "-D_GNU_SOURCE", *defines,
           f"--embed-dir={spv}", f"--embed-dir={src / 'wallpaper/shaders'}",
           *([f"-I{renderer_dir}"] if renderer_dir else []),
           f"-I{src / 'wallpaper'}", f"-I{src / 'material'}", f"-I{src}", "-isystem", str(checkout / "vendor"),
           str(HERE / "outgoing-blocks.c"), str(src / "wallpaper/transition.c"),
           *map(str, sorted((src / "material").glob("*.c"))), str(src / "gpu/feedback.c"),
           str(src / "gpu/records.c"), "-o", str(work / "outgoing-blocks"), *shlex.split(flags),
           "-lm", "-lpthread"]
    subprocess.run(cmd, check=True)
    return work / "outgoing-blocks"


def frames(binary, device, scenario, env, dest):
    name, w, h, scale, a, b, style, motion, ox, oy, dx, count, tint, seq, alt = scenario
    cmd = [str(binary), "frames", device, str(w), str(h), scale, a, b, str(style), str(motion),
           str(ox), str(oy), str(dx), str(count), tint, str(seq), str(alt)]
    run = subprocess.run(cmd, env=env, capture_output=True, text=True)
    dest.write_text(run.stdout)
    summary = next((json.loads(line) for line in reversed(run.stderr.splitlines())
                    if line.startswith("{")), {})
    summary.update(exit=run.returncode, command=shlex.join(cmd))
    return run.stdout.splitlines(), summary


def release(binary, device, args, env):
    cmd = [str(binary), "release", device, *map(str, args)]
    run = subprocess.run(cmd, env=env, capture_output=True, text=True)
    summary = next((json.loads(line) for line in run.stdout.splitlines() if line.startswith("{")), {})
    summary.update(exit=run.returncode, command=shlex.join(cmd))
    return summary


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--repo", type=Path, required=True, help="candidate checkout")
    p.add_argument("--baseline", type=Path, help="checkout of the previous revision, the reference "
                   "when given; otherwise the candidate built with GB_WALL_RETAIN_OUTGOING=1")
    p.add_argument("--output", type=Path, required=True, help="new directory")
    p.add_argument("--device", default="discrete")
    p.add_argument("--images", nargs=3, action="append", default=[], metavar=("WxH", "A.rgba", "B.rgba"),
                   help="add sweep and lens runs on decoded RGBA8 images")
    p.add_argument("--compiler", default="cc")
    p.add_argument("--validate", action="store_true", help="run under the Khronos validation layer")
    o = p.parse_args()
    out, repo = o.output.resolve(), o.repo.resolve()
    out.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which(o.compiler) or sys.exit(f"missing compiler {o.compiler}")
    mutant = out / "mutant-src"
    mutant.mkdir()
    text = (repo / "src/wallpaper/renderer.c").read_text()
    if text.count(MUTATION[0]) != 1:
        sys.exit("release guard not found; update MUTATION")
    (mutant / "renderer.c").write_text(text.replace(MUTATION[0], MUTATION[1]))
    jobs = {"candidate": (repo, ()), "retain": (repo, ("-DGB_WALL_RETAIN_OUTGOING=1",)),
            "texture": (repo, ("-DOUTGOING_TEXTURE",)), "no-descriptor": (repo, ("-DOUTGOING_NO_DESCRIPTOR",)),
            "mutant": (repo, ())}
    if o.baseline:
        jobs["baseline"] = (o.baseline.resolve(), ())
    spv = {repo: shaders(repo, out / "spv-candidate")}
    if o.baseline:
        spv[o.baseline.resolve()] = shaders(o.baseline.resolve(), out / "spv-baseline")
    with ThreadPoolExecutor(len(jobs)) as pool:
        futures = {name: pool.submit(build, out, name, src, spv[src], compiler, defs,
                                     mutant if name == "mutant" else None)
                   for name, (src, defs) in jobs.items()}
        bins = {name: f.result() for name, f in futures.items()}

    env = os.environ.copy()
    if o.validate:
        env.update(GAYBAR_WALLPAPER_VALIDATION="1")
    else:
        for key in ("GAYBAR_WALLPAPER_VALIDATION", "VK_LAYER_VALIDATE_SYNC", "VK_INSTANCE_LAYERS"):
            env.pop(key, None)
    scenarios = list(SCENARIOS)
    for size, a, b in o.images:
        w, h = map(int, size.split("x"))
        scenarios += [(f"images-{size}-sweep", w, h, "1", a, b, 1, 0, .5, .5, 1, 144, "0", 0, 0),
                      (f"images-{size}-lens", w, h, "1", a, b, 1, 1, .5, .5, 1, 144, "0", 0, 0)]
    reference = "baseline" if o.baseline else "retain"
    variants = [reference] + [v for v in ("candidate", "retain", "texture", "no-descriptor") if v != reference]
    result, failures = {"reference": reference, "frames": {}}, []
    for scenario in scenarios:
        name = scenario[0]
        hashes, rows = {}, {}
        for variant in variants:
            hashes[variant], rows[variant] = frames(bins[variant], o.device, scenario, env,
                                                    out / f"{name}.{variant}.hash")
            if rows[variant].get("exit") != 0 or not rows[variant].get("ok"):
                failures.append(f"{name}/{variant}: run failed")
            if o.validate and not rows[variant].get("validation_layer"):
                failures.append(f"{name}/{variant}: validation layer inactive")
        for variant in variants[1:]:
            rows[variant]["identical_to_reference"] = bool(hashes[variant]) and hashes[variant] == hashes[reference]
            if not rows[variant]["identical_to_reference"]:
                failures.append(f"{name}/{variant}: frames differ from {reference}")
        result["frames"][name] = rows
        ref, cand = rows[reference], rows["candidate"]
        print(f"{name:20} {len(hashes['candidate']):4} frames  identical: "
              + " ".join(f"{v}={rows[v]['identical_to_reference']}" for v in variants[1:])
              + "".join(f"  {label} {ref.get(key, 0) / scale:8.3f} -> {cand.get(key, 0) / scale:8.3f} MiB"
                        for label, key, scale in (("owned peak", "first_switch_owned_peak_bytes", 2**20),
                                                  ("VRAM peak", "first_switch_vram_peak_kib", 1024),
                                                  ("sources at reveal end", "first_switch_final_source_bytes", 2**20))),
              flush=True)

    checks = {"candidate-sweep": ("candidate", (2560, 1440, "synth:41", "synth:42", 0, 400)),
              "candidate-lens": ("candidate", (2560, 1440, "synth:43", "synth:44", 1, 400)),
              "mutant-sweep": ("mutant", (2560, 1440, "synth:41", "synth:42", 0, 400))}
    result["release"] = {}
    for key, (variant, args) in checks.items():
        row = release(bins[variant], o.device, args, env)
        result["release"][key] = row
        print(f"release {key:16} exit {row['exit']}: {json.dumps({k: v for k, v in row.items() if k != 'command'})}",
              flush=True)
        if variant == "candidate" and (row["exit"] != 0 or not row.get("frames_deferring_release")):
            failures.append(f"release {key}: failed, or no release ever had to wait")
        if variant == "mutant" and not row.get("oracle_violations"):
            failures.append(f"release {key}: the oracle missed an unguarded release")
    result["failures"] = failures
    (out / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
    print("PASS" if not failures else "FAIL\n  " + "\n  ".join(failures))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
