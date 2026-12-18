"""Compare complete GSP2 style copies, including validation, paint-item reads and release."""

import argparse
import csv
import itertools
import json
import os
import random
import shlex
import shutil
import statistics
import subprocess
from pathlib import Path

MEMBERS = [
    "opacity",
    "border_radius",
    "border_width",
    "gradient_angle_rad",
    "flags",
    "gradient_count",
    "shadow_count",
    "transition_easing",
    "pad0",
    "transition_mask",
    "marquee_speed",
    "transition_duration_ns",
    "transition_bezier",
    "background_linear",
    "foreground_linear",
    "decoration_linear",
    "border_color",
    "gradient_stops",
    "shadows",
]
CASES = {
    "single": (1, 1, 1, "sorted", 1, "sequential"),
    "dense-point": (256, 1, 1, "cluster", 4, "random"),
    "cluster": (1024, 1, 32, "cluster", 32, "random"),
    "scatter": (1024, 1, 32, "random", 32, "random"),
    "sparse": (128, 17, 8, "random", 16, "random"),
    "full": (256, 1, 256, "sorted", 256, "sequential"),
}


def copy_body(variant):
    if variant == "whole":
        return """struct gb_visual_style value;
    memcpy(&value, source, sizeof(value));
    memcpy(destination, &value, sizeof(value));"""
    if variant == "fields":
        return "\n    ".join(
            [
                "struct gb_visual_style *style = destination;",
                "const unsigned char *wire = source;",
            ]
            + [
                f"{{ typeof(style->{field}) v; memcpy(&v, wire + offsetof(struct gb_visual_style, {field}), sizeof(v)); memcpy(&style->{field}, &v, sizeof(v)); }}"
                for field in MEMBERS
            ]
        )
    body = """struct gb_visual_style value;
    unsigned char *bytes = destination, *typed = (unsigned char *)&value;
    const unsigned char *wire = source;
"""
    if variant in ("three", "six"):
        fields = ["gradient_stops", "shadows"]
        if variant == "six":
            fields = [
                "background_linear",
                "gradient_stops",
                "gradient_stops[GB_MAX_GRADIENT_STOPS/2]",
                "shadows",
                "shadows[GB_MAX_BOX_SHADOWS/2]",
            ]
        boundaries = [
            "0",
            *(f"offsetof(struct gb_visual_style, {x})" for x in fields),
            "sizeof(value)",
        ]
        for begin, end in itertools.pairwise(boundaries):
            body += f"    memcpy(typed + {begin}, wire + {begin}, {end} - {begin});\n"
            body += f"    memcpy(bytes + {begin}, typed + {begin}, {end} - {begin});\n"
        return body
    factor = {"word": 1, "pair": 2, "lane": 4, "line": 8}[variant]
    return (
        body
        + f"""    constexpr size_t unit = {factor} * alignof(struct gb_visual_style);
    size_t i = 0;
    for (; i + unit <= sizeof(value); i += unit) {{
        memcpy(typed + i, wire + i, unit);
        memcpy(bytes + i, typed + i, unit);
    }}
    if (sizeof(value) % unit) {{
        memcpy(typed + i, wire + i, sizeof(value) % unit);
        memcpy(bytes + i, typed + i, sizeof(value) % unit);
    }}"""
    )


def build(args, base, compilers):
    render = args.root / "src/render"
    header = (render / "patch_overlay_private.h").read_text()
    function = header.index("static inline void store_visual(")
    begin = header.index("\n{", function) + 2
    end = header.index("\n}", begin)
    pkg_config = os.environ.get("PKG_CONFIG", "pkg-config")
    links = shlex.split(
        subprocess.check_output([pkg_config, "--libs", "gaybar-simdutf"], text=True)
    )
    for name in args.variants:
        private = args.output / name
        private.mkdir()
        for file in ("service.c", "protocol.h"):
            shutil.copyfile(render / file, private / file)
        source = (
            header
            if name == "production"
            else header[:begin] + "\n    " + copy_body(name) + header[end:]
        )
        (private / "patch_overlay_private.h").write_text(source)
        for family, compiler in compilers.items():
            subprocess.run(
                [
                    compiler,
                    "-std=c23",
                    "-D_GNU_SOURCE",
                    "-UNDEBUG",
                    "-O3",
                    "-ffunction-sections",
                    "-fdata-sections",
                    "-DGSP_FRAME_ITEM",
                    f'-DGSP_SERVICE_FILE="{private / "service.c"}"',
                    f"-I{base}",
                    f"-I{args.root / 'src'}",
                    f"-I{render}",
                    "-isystem",
                    str(args.root / "vendor"),
                    base / "bench.c",
                    "-Wl,--gc-sections",
                    args.archive,
                    *links,
                    "-lm",
                    "-o",
                    args.output / f"{family}-{name}",
                ],
                check=True,
            )


def measure(args, compilers):
    os.sched_setaffinity(0, {args.cpu})
    child_env = os.environ | {"GSP_FULL_STYLES": "1"}
    rng = random.Random(args.seed)
    records = {}
    with (args.output / "samples.jsonl").open("x", buffering=1) as out:
        for block in range(args.blocks):
            oracle = {}
            order = [
                (i, case, family, v)
                for i, case in enumerate(CASES)
                for family in compilers
                for v in args.variants
            ]
            rng.shuffle(order)
            for i, case, family, variant in order:
                keys, spacing, count, pattern, reads, scan = CASES[case]
                seed = args.seed + block * 290617 + i * 1009
                argv = [
                    keys,
                    spacing,
                    count,
                    8,
                    args.reps,
                    seed,
                    pattern,
                    reads,
                    1,
                    scan,
                ]
                p = subprocess.run(
                    [args.output / f"{family}-{variant}", *map(str, argv)],
                    check=True,
                    capture_output=True,
                    text=True,
                    env=child_env,
                )
                samples = [
                    list(map(int, row)) for row in csv.reader(p.stdout.splitlines())
                ]
                if len(samples) != args.reps:
                    raise ValueError(f"{case} returned {len(samples)} samples")
                semantic = [row[4:] for row in samples]
                if semantic != oracle.setdefault(case, semantic):
                    raise ValueError(
                        f"{case}/{family}/{variant} differs in accounting or paint"
                    )
                out.write(
                    json.dumps(
                        {
                            "block": block,
                            "case": case,
                            "compiler": family,
                            "variant": variant,
                            "seed": seed,
                            "samples": samples,
                        }
                    )
                    + "\n"
                )
                records.setdefault((family, case, variant), []).extend(
                    s[3] / 1000 for s in samples
                )
    print("compiler,case,variant,median_us,p99_us")
    for (family, case, variant), times in sorted(records.items()):
        tail = statistics.quantiles(times, n=100, method="inclusive")[98]
        print(f"{family},{case},{variant},{statistics.median(times):.3f},{tail:.3f}")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("root", type=Path)
    p.add_argument("archive", type=Path)
    p.add_argument("output", type=Path, help="new scratch directory")
    p.add_argument(
        "--compiler", action="append", help="repeat NAME=CC, default cc from PATH"
    )
    p.add_argument("--cpu", type=int, required=True)
    p.add_argument("--seed", type=int, required=True)
    p.add_argument("--blocks", type=int, default=7)
    p.add_argument("--reps", type=int, default=97)
    p.add_argument(
        "--variants",
        nargs="+",
        choices=(
            "production",
            "whole",
            "fields",
            "three",
            "six",
            "word",
            "pair",
            "lane",
            "line",
        ),
        default=["whole", "production"],
    )
    a = p.parse_args()
    a.root, a.archive, a.output = (
        path.resolve() for path in (a.root, a.archive, a.output)
    )
    compilers = dict(
        entry.split("=", 1)
        for entry in a.compiler or ["cc=" + os.environ.get("CC", "cc")]
    )
    a.output.mkdir(parents=True)
    if a.blocks * a.reps < 2:
        p.error("at least two observations are needed per cell")
    build(a, Path(__file__).resolve().parent, compilers)
    measure(a, compilers)


if __name__ == "__main__":
    main()
