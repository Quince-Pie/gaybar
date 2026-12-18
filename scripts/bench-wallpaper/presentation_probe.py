#!/usr/bin/env python3
"""Build a separate Gaybar benchmark bundle from an existing Nix package's exact sources and shaders."""

import argparse
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess

HERE = Path(__file__).resolve().parent


def replace_once(path, old, new):
    source = path.read_text()
    if source.count(old) != 1:
        raise ValueError(f"expected one match in {path}: {old!r}")
    path.write_text(source.replace(old, new))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--package", type=Path, required=True, help="Gaybar Nix package root"
    )
    p.add_argument("--work", type=Path, required=True, help="new directory")
    p.add_argument("--prepare-only", action="store_true")
    p.add_argument("--jobs", type=int, default=4)
    args = p.parse_args()
    package = args.package.resolve(strict=True)
    work = args.work.resolve()
    work.mkdir()
    upstream = (package / "libexec/gaybar/gaybar-wallpaper").resolve().parents[1]
    drv = subprocess.check_output(
        ["nix-store", "-q", "--deriver", upstream], text=True
    ).strip()
    data = json.loads(subprocess.check_output(["nix", "derivation", "show", drv]))
    env = next(iter(data.get("derivations", data).values()))["env"]
    source = Path(env["src"])
    flags = shlex.split(env["makeFlags"])
    shaders = next(
        x.split("=", 1)[1] for x in flags if x.startswith("PRECOMPILED_SHADER_DIR=")
    )
    dest = work / "source"
    shutil.copytree(source, dest)
    for entry in (dest, *dest.rglob("*")):
        if not entry.is_symlink():
            entry.chmod(entry.stat().st_mode | 0o200)
    sourcepath = dest / "src/wallpaper"
    shutil.copyfile(HERE / "presentation_probe.h", sourcepath / "presentation_probe.h")
    # Only the instrumented build binds the presentation-feedback protocol.
    shutil.copyfile(
        HERE.parents[1] / "protocol/presentation-time.xml",
        dest / "protocol/presentation-time.xml",
    )
    makefile = sourcepath / "Makefile"
    source_make = makefile.read_text()
    if re.search(r"(?m)^protocol_names := .*presentation-time", source_make):
        raise ValueError("updated protocol registration requires review")
    makefile.write_text(
        re.sub(
            r"(?m)^(protocol_names := .+)$",
            r"\1 presentation-time",
            source_make,
            count=1,
        )
    )
    session = sourcepath / "session.c"
    plan = sourcepath / "plan_private.h"
    renderer = sourcepath / "renderer.c"
    header = renderer.with_suffix(".h")
    signature = "uint64_t gb_probe_coverage(const struct gb_wall_vk_output *output, uint32_t extent[4])"
    anchor = "void gb_wall_vk_output_on_buffer("
    replace_once(header, anchor, signature + ";\n" + anchor)
    replace_once(
        renderer,
        "    VkRect2D held_damage;",
        "    VkRect2D held_damage;\n    uint64_t probe_attachments;",
    )
    anchor = "    wl_surface_attach(o->wayland_surface, buffer, 0, 0);"
    replace_once(renderer, anchor, "    ++o->probe_attachments;\n" + anchor)
    with renderer.open("a") as rendered:
        rendered.write(
            "\n"
            + signature
            + """ {
    if (!output) return 0;
    extent[0] = output->held_damage.extent.width;
    extent[1] = output->held_damage.extent.height;
    extent[2] = output->frame_effects.extent.width;
    extent[3] = output->frame_effects.extent.height;
    return output->probe_attachments;
}
"""
        )
    replace_once(
        session,
        '#include "events_private.h"',
        '#include "presentation_probe.h"\n#include "events_private.h"',
    )
    replace_once(
        session,
        "    /* Never bind above the advertised",
        "    present_global(reg, name, interface, ver);\n    /* Never bind above the advertised",
    )
    remove_site = "static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name)\n{"
    replace_once(session, remove_site, remove_site + "\n    present_remove(name);")
    replace_once(
        session,
        "    state.registry = wl_display_get_registry",
        "    present_init();\n    state.registry = wl_display_get_registry",
    )
    replace_once(
        session,
        "    if (state.registry)\n        wl_registry_destroy",
        "    present_close();\n    if (state.registry)\n        wl_registry_destroy",
    )
    sites = [
        'present_commit(output, "retry", progress);',
        'present_commit(output, first_boot ? "boot" : output->transition_immediate ? "plain" : "end", progress);',
        'present_commit(output, "motion", progress);',
        'present_commit(output, "setup", 0);',
    ]
    key = "wl_surface_commit(output->surface);"
    source = session.read_text()
    if source.count(key) != len(sites):
        raise ValueError(
            "the wallpaper commit sites changed, review the measurement mapping"
        )
    for site in sites:
        source = source.replace(key, site, 1)
    session.write_text(source)
    replace_once(
        plan, "wl_surface_commit(o->surface);", 'present_commit(o, "handoff", 1);'
    )
    if any(
        "wl_surface_commit(" in f.read_text()
        for f in sourcepath.glob("*")
        if (f.suffix in {".c", ".h"} and f.name != "presentation_probe.h")
    ):
        raise ValueError("an uncategorized wallpaper commit site needs instrumentation")
    bundle = work / "bundle"
    libexec = bundle / "libexec/gaybar"
    libexec.mkdir(parents=True)
    for entry in package.iterdir():
        if entry.name not in {"bin", "libexec"}:
            (bundle / entry.name).symlink_to(entry)
    (bundle / "bin").mkdir()
    for link in (package / "bin").iterdir():
        (bundle / "bin" / link.name).symlink_to(Path("../libexec/gaybar") / link.name)
    for entry in (package / "libexec/gaybar").iterdir():
        if entry.name == "gaybar":
            shutil.copy2(entry, libexec / entry.name)
        elif entry.is_dir():
            # The supervisor resolves bundle-scoped assets beneath the bundle fd.
            shutil.copytree(entry, libexec / entry.name)
        elif entry.name == "gaybar-wallpaper":
            (libexec / entry.name).symlink_to(
                dest / "build/wallpaper/gaybar-wallpaper"
            )
        else:
            (libexec / entry.name).symlink_to(entry)
    cmd = [
        "make",
        "-s",
        f"-j{args.jobs}",
        "-C",
        str(dest),
        "-f",
        "src/wallpaper/Makefile",
        f"PRECOMPILED_SHADER_DIR={shaders}",
    ]
    subprocess_cmd = ["nix-shell", drv, "--run", shlex.join(cmd)]
    build = work / "build.sh"
    build.write_text("#!/bin/sh\nexec " + shlex.join(subprocess_cmd) + "\n")
    build.chmod(0o755)
    (work / "provenance.json").write_text(
        json.dumps(
            {
                "bundle": str(package),
                "worker": str(upstream),
                "drv": drv,
                "source": env["src"],
                "shaders": shaders,
            },
            indent=2,
        )
        + "\n"
    )
    if not args.prepare_only:
        subprocess.run(subprocess_cmd, check=True)
    print(build if args.prepare_only else bundle / "bin/gaybar")


if __name__ == "__main__":
    main()
