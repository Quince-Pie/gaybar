"""Build and validate the Vulkan specializations of the extracted material."""

import argparse
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--slangc", default="slangc")
    parser.add_argument("--validator", default="spirv-val")
    parser.add_argument("--optimizer", default="spirv-opt")
    args = parser.parse_args()
    root = Path(__file__).resolve().parent
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    variants = [
        ("copy", "lg_metal_blur", "lg_blur_copy_base_mip", {"LG_KERNEL": 1}),
        ("down", "lg_metal_blur", "lg_blur_downsample_agx2", {"LG_KERNEL": 4}),
        *(
            (entry, "lg_metal_vert", entry, {})
            for entry in (
                "std_vert1",
                "sdf_filter_vert",
                "fixed_vert",
                "variable_blur_vert",
            )
        ),
        *(
            (
                f"capture{n}",
                "lg_metal_blur",
                "capture_frag",
                {"LG_KERNEL": 3, "LG_TAPS": n},
            )
            for n in (4, 6, 8)
        ),
        ("glass", "lg_metal_glass", "lg_glass_background_sdf", {"LG_SDF": 1}),
        (
            "glass_no_bleed",
            "lg_metal_glass",
            "lg_glass_background_sdf_no_bleed",
            {"LG_SDF": 1},
        ),
        (
            "copy_frag",
            "lg_metal_sdf",
            "sdf_frag",
            {"LG_SRC": 4, "LG_BLEND": 0, "LG_CAPTURE": 1},
        ),
        ("face", "lg_metal_sdf", "sdf_frag", {"LG_SRC": 0}),
        ("face_aa", "lg_metal_sdf", "sdf_frag", {"LG_SRC": 1}),
        (
            "key_corner",
            "lg_metal_sdf",
            "sdf_frag",
            {"LG_SRC": 2, "LG_SHAPE": 4, "LG_FX": 66},
        ),
        (
            "key_edge",
            "lg_metal_sdf",
            "sdf_frag",
            {"LG_SRC": 2, "LG_SHAPE": 0, "LG_FX": 66},
        ),
        ("glass_tex", "lg_metal_glass", "lg_glass_background", {"LG_SDF": 0}),
        (
            "glass_tex_no_bleed",
            "lg_metal_glass",
            "lg_glass_background_no_bleed",
            {"LG_SDF": 0},
        ),
        *(
            (
                name,
                "lg_metal_sdf",
                "sdf_frag",
                {"LG_SRC": 2, "LG_SHAPE": shape, "LG_BLEND": blend},
            )
            for name, shape, blend in (
                ("sdf_corner", 4, 0),
                ("sdf_edge", 0, 0),
                ("union_corner", 4, 57),
                ("union_edge", 0, 57),
            )
        ),
        (
            "key_from_map",
            "lg_metal_sdf",
            "sdf_frag",
            {"LG_SRC": 3, "LG_FX": 66, "LG_KEY_TEXTURE": 1},
        ),
    ]
    defaults = dict(
        LG_VERT=0,
        LG_HALF=1,
        LG_ATTS=1,
        LG_DEST=0,
        LG_FX=0,
        LG_BLEND=43,
        LG_UNBOUNDED=0,
        LG_IMGFN=0,
        LG_KEY_TEXTURE=0,
        LG_CAPTURE=0,
        LG_MEMLESS=0,
        LG_PORTABLE_BOX=1,
        LG_M1_SF_EMULATION=0,
    )
    with TemporaryDirectory(dir=output) as temp:
        raw, optimized = Path(temp) / "raw.spv", Path(temp) / "optimized.spv"
        for name, source, entry, defines in variants:
            # The extraction toolchain was built with the Metal backend. Use
            # SPIRV-Tools explicitly for both validation boundaries.
            subprocess.run(
                [
                    args.slangc,
                    root / f"{source}.slang",
                    "-I",
                    root,
                    "-target",
                    "spirv",
                    "-profile",
                    "spirv_1_6",
                    "-capability",
                    "spvDerivativeControl",
                    "-O0",
                    "-emit-spirv-directly",
                    "-skip-spirv-validation",
                    "-default-image-format-unknown",
                    "-fvk-use-scalar-layout",
                    "-entry",
                    entry,
                    *(f"-D{k}={v}" for k, v in (defaults | defines).items()),
                    "-o",
                    raw,
                ],
                check=True,
            )
            subprocess.run(
                [
                    args.validator,
                    "--target-env",
                    "vulkan1.4",
                    "--scalar-block-layout",
                    raw,
                ],
                check=True,
            )
            subprocess.run(
                [
                    args.optimizer,
                    "--target-env=vulkan1.4",
                    "--scalar-block-layout",
                    "-O",
                    raw,
                    "-o",
                    optimized,
                ],
                check=True,
            )
            subprocess.run(
                [
                    args.validator,
                    "--target-env",
                    "vulkan1.4",
                    "--scalar-block-layout",
                    optimized,
                ],
                check=True,
            )
            optimized.replace(output / f"{name}.spv")


if __name__ == "__main__":
    main()
