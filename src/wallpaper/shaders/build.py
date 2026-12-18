#!/usr/bin/env python3
"""Compile and validate the 26 Vulkan 1.4 SPIR-V wallpaper shader modules in parallel."""

import argparse
import hashlib
import os
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from tempfile import TemporaryDirectory

GLASS_ENTRIES = (
    "glassVertex",
    "effectsVertex",
    "tintMaskFragment",
    "wallpaperFragment",
    "sdfCacheFragment",
    "tintMaskCachedFragment",
)

LOCAL_ENTRIES = (
    "revealFragment",
    "regularFragment",
    "clearFragment",
    "faceFragment",
    "tintGradientFragment",
    "tintApplyMaskFragment",
    "tintCompositeFragment",
    "highlightFragment",
    "regularCachedFragment",
    "clearCachedFragment",
    "highlightCachedFragment",
)

CAPTURE_ENTRIES = (
    "captureVertex",
    "captureCopyFragment",
    "capture4Fragment",
    "capture6Fragment",
    "capture8Fragment",
)

SLANG_COMMON = (
    "-DLG_PORTABLE_BOX=0",
    "-target",
    "spirv",
    "-profile",
    "spirv_1_6",
    "-std",
    "2026",
    "-O2",
    "-capability",
    "vk_mem_model",
    "-capability",
    "spvDerivativeControl",
    "-emit-spirv-directly",
    "-fp-mode",
    "precise",
    "-fvk-use-c-layout",
    "-fvk-use-entrypoint-name",
    "-default-image-format-unknown",
)

BLUR_BINDINGS = (
    "-fvk-b-shift",
    "0",
    "0",
    "-fvk-t-shift",
    "16",
    "0",
    "-fvk-u-shift",
    "32",
    "0",
    "-fvk-s-shift",
    "48",
    "0",
)


def compile_one(job: tuple[Path, Path, Path, str, str, str, tuple[str, ...], str, str]) -> None:
    root, shared, output, out_stem, src_file, entry, extra_flags, slangc, validator = job
    src_path = (shared if src_file == "lg_metal_blur.slang" else root) / src_file
    stage = (
        "compute"
        if src_file in ("lg_metal_blur.slang", "wall_backdrop.slang")
        else ("vertex" if entry in ("glassVertex", "effectsVertex", "captureVertex") else "fragment")
    )
    with TemporaryDirectory(dir=output) as tmp:
        tmp_spv = Path(tmp) / f"{out_stem}.spv"
        subprocess.run(
            [
                slangc,
                str(src_path),
                "-I",
                str(root),
                "-I",
                str(shared),
                "-entry",
                entry,
                "-stage",
                stage,
                *SLANG_COMMON,
                *extra_flags,
                "-o",
                str(tmp_spv),
            ],
            check=True,
        )
        subprocess.run(
            [validator, "--target-env", "vulkan1.4", "--scalar-block-layout", str(tmp_spv)],
            check=True,
        )
        tmp_spv.replace(output / f"{out_stem}.spv")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--slangc", default="slangc")
    parser.add_argument("--validator", default="spirv-val")
    parser.add_argument("--shared", type=Path, default=None)
    args = parser.parse_args()

    root = Path(__file__).resolve().parent
    shared = (args.shared or (root.parent.parent / "material" / "shaders")).resolve()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)

    jobs = [
        (root, shared, output, "wallBackdrop", "wall_backdrop.slang", "wallBackdrop", (), args.slangc, args.validator),
        *[
            (root, shared, output, e, "wall_glass.slang", e, ("-DLG_M1_SF_EMULATION=1",), args.slangc, args.validator)
            for e in GLASS_ENTRIES
        ],
        *[
            (root, shared, output, f"{e}_local", "wall_glass_local.slang", e, ("-DLG_M1_SF_EMULATION=1",), args.slangc, args.validator)
            for e in LOCAL_ENTRIES
        ],
        *[
            (root, shared, output, e, "wall_capture.slang", e, ("-DLG_M1_SF_EMULATION=0",), args.slangc, args.validator)
            for e in CAPTURE_ENTRIES
        ],
        (
            root,
            shared,
            output,
            "lg_blur_copy_base_mip",
            "lg_metal_blur.slang",
            "lg_blur_copy_base_mip",
            ("-DLG_M1_SF_EMULATION=0", "-DLG_KERNEL=1", "-DLG_NATIVE_UNORM8_INPUT=0", *BLUR_BINDINGS),
            args.slangc,
            args.validator,
        ),
        (
            root,
            shared,
            output,
            "lg_blur_downsample_agx2",
            "lg_metal_blur.slang",
            "lg_blur_downsample_agx2",
            ("-DLG_M1_SF_EMULATION=0", "-DLG_KERNEL=4", "-DLG_NATIVE_UNORM8_INPUT=1", *BLUR_BINDINGS),
            args.slangc,
            args.validator,
        ),
        (
            root,
            shared,
            output,
            "lg_blur_fused_capture_base_mip",
            "lg_metal_blur.slang",
            "lg_blur_fused_capture_base_mip",
            ("-O0", "-DLG_M1_SF_EMULATION=0", "-DLG_KERNEL=5", "-DLG_NATIVE_UNORM8_INPUT=1", *BLUR_BINDINGS),
            args.slangc,
            args.validator,
        ),
    ]

    workers = max(1, int(os.environ.get("NIX_BUILD_CORES", os.cpu_count() or 4)))
    with ThreadPoolExecutor(max_workers=workers) as pool:
        list(pool.map(compile_one, jobs))

    digest = hashlib.sha256()
    for spv_path in sorted(output / f"{job[3]}.spv" for job in jobs):
        digest.update(spv_path.name.encode("utf-8"))
        digest.update(b"\0")
        digest.update(spv_path.read_bytes())
    with TemporaryDirectory(dir=output) as tmp:
        tmp_digest = Path(tmp) / "spirv_digest.bin"
        tmp_digest.write_bytes(digest.digest()[:8])
        tmp_digest.replace(output / "spirv_digest.bin")


if __name__ == "__main__":
    main()
