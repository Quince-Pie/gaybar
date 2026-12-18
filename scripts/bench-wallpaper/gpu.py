#!/usr/bin/env python3
"""Compare two Gaybar wallpaper renderer revisions with identical inputs and shaders."""
import argparse
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
from PIL import Image


def executable(name):
    found = shutil.which(name)
    if not found:
        raise SystemExit(f"Missing executable {name}")
    return found


def build(work, source, diagnostic, repo, shaders, candidate, compiler):
    work.mkdir()
    wall_dir = source / "src/wallpaper"
    mat_dir = source / "src/material"
    for name in ("transition.c", "transition.h", "renderer.c", "renderer.h"):
        shutil.copyfile(wall_dir / name, work / name)
    shutil.copytree(mat_dir, work / "material")
    shutil.copytree(wall_dir / "shaders", work / "shaders")
    shutil.copyfile(diagnostic, work / "bench.c")
    flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "vulkan", "libdrm"], text=True)
    cmd = [compiler, "-std=c23", "-O3", "-ffp-contract=off", "-DNDEBUG",
           f"--embed-dir={shaders}", "--embed-dir=shaders",
           "-I.", "-Imaterial", "-I" + str(repo / "src"),
           "bench.c", "transition.c", *sorted((work / "material").glob("*.c")),
           repo / "src/gpu/feedback.c", repo / "src/gpu/records.c"]
    if not candidate:
        cmd.append("-DGAYBAR_REFERENCE_WALLPAPER")
    subprocess.run([*cmd, "-o", "app", *shlex.split(flags), "-lm"], cwd=work, check=True)


def quantile(values, fraction):
    v = sorted(values)
    pos = fraction * (len(v) - 1)
    lo = int(pos)
    return v[lo] + (v[min(lo + 1, len(v) - 1)] - v[lo]) * (pos - lo)


def summarize(path):
    with path.open() as f:
        rows = [json.loads(line) for line in f]
    frames = [x for x in rows if x["type"] == "sample" and x["phase"] == "warm"]
    ends = [x for x in rows if x["type"] == "run_end"]
    if not frames or not ends or any(x["status"] != "PASS" for x in ends):
        raise RuntimeError(f"Renderer qualification failed in {path}")
    ns = ("gpu_frame_ns", "gpu_scene_ns", "gpu_capture_ns", "gpu_draw_ns", "gpu_tail_ns",
          "cpu_build_ns", "cpu_render_calls_ns", "cpu_completion_wait_ns", "cpu_total_ns")
    timing = {key: [quantile([x[key] for x in frames], q) / 1e6 for q in (.5, .95, .99)] for key in ns}
    return dict(warm_frames=len(frames), lifecycles=len(ends), percentile_units="milliseconds p50/p95/p99",
                timing=timing, peak_owned_bytes=max(x["peak_owned_bytes"] for x in ends),
                promoted_idle=[x for x in rows if x["type"] == "memory" and x["checkpoint"] == "promoted_idle"])


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--repo", type=Path, required=True)
    p.add_argument("--baseline", type=Path, default=None, help="optional baseline Gaybar checkout")
    p.add_argument("--shaders", type=Path, required=True, help="output of nix build .#wallpaper-shaders")
    p.add_argument("--baseline-shaders", type=Path, default=None, help="optional baseline shader dir")
    p.add_argument("--output", type=Path, required=True, help="new directory")
    p.add_argument("--cpu", default=None, help="optional taskset affinity")
    p.add_argument("--gpus", nargs="+", default=["discrete", "integrated"])
    p.add_argument("--compiler", default="gcc")
    p.add_argument("--validate", action="store_true")
    p.add_argument("--build-only", action="store_true")
    options = p.parse_args()
    out, repo, shaders = [path.resolve() for path in (options.output, options.repo, options.shaders)]
    original = options.baseline.resolve() if options.baseline else None
    base_shaders = options.baseline_shaders.resolve() if options.baseline_shaders else shaders
    out.mkdir(parents=True, exist_ok=False)
    if len(list(shaders.glob("*.spv"))) != 26:
        p.error("--shaders must contain all 26 qualified SPIR-V modules")
    targets = [("candidate", repo, shaders)]
    if original is not None:
        targets.insert(0, ("original", original, base_shaders))
    for name, source, sh in targets:
        build(out / name, source, repo / "scripts" / "bench-wallpaper" / "transition-benchmark.c", repo, sh,
              name == "candidate", executable(options.compiler))
    if options.build_only:
        return
    cases = [(2560, 2880, "1", "0", "0", "0"),
             (5120, 2880, "0", "1", "1", "29c78f80")]
    fixtures = Path(__file__).resolve().parent / "fixtures"
    for w, h, *_ in cases:
        for label in ("a", "b"):
            path = out / f"{label}-{w}x{h}.rgba"
            with Image.open(fixtures / f"{label}.png") as image:
                path.write_bytes(image.convert("RGBA").resize((w, h), Image.Resampling.LANCZOS).tobytes())
    env = os.environ.copy()
    if options.validate:
        env.update(GAYBAR_WALLPAPER_VALIDATION="1", VK_LAYER_VALIDATE_SYNC="1")
    else:
        for k in ("GAYBAR_WALLPAPER_VALIDATION", "VK_LAYER_VALIDATE_SYNC", "VK_INSTANCE_LAYERS"):
            env.pop(k, None)
    result = {}
    names = [name for name, _, _ in targets]
    for gpu in options.gpus:
        for index, (w, h, style, motion, dark, tint) in enumerate(cases):
            variants = names if index == 0 else list(reversed(names))
            for name in variants:
                key = f"{gpu}-{w}x{h}-{name}"
                cmd = (["taskset", "-c", options.cpu] if options.cpu else []) + [
                    str(out / name / "app"), gpu, str(w), str(h), str(out / f"a-{w}x{h}.rgba"),
                    str(out / f"b-{w}x{h}.rgba"), style, motion, dark, tint, "16.67"]
                print(shlex.join(cmd), flush=True)
                dest = out / (key + ".jsonl")
                with dest.open("w") as stdout, (out / (key + ".log")).open("w") as stderr:
                    subprocess.run(cmd, env=env, stdout=stdout, stderr=stderr, check=True)
                result[key] = dict(command=cmd, **summarize(dest))
                (out / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
                print(key, result[key]["timing"]["gpu_frame_ns"], flush=True)


if __name__ == "__main__":
    main()
