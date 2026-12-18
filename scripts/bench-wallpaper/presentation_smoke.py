#!/usr/bin/env python3
"""Check an instrumented bundle's telemetry completely inside a private headless Labwc."""

from contextlib import ExitStack
from pathlib import Path
import argparse
import json
import re
import shutil
import subprocess
import sys
from PIL import Image
from session import kdl, playlist, wait
from visual import private_session, stop


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--binary", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--labwc", default=shutil.which("labwc"))
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    a = p.parse_args()
    out = a.output.resolve()
    binary = a.binary.resolve()
    with ExitStack() as stack:
        env = private_session(out, a.render_node, stack, a.labwc)
        path = out / "wallpaper.kdl"
        for name, color in [("red", "red"), ("blue", "blue")]:
            Image.new("RGB", (60, 40), color=color).save(out / f"{name}.png")
        path.write_text(kdl(playlist("*", ["red.png", "blue.png"], transition=True)))
        tsv = out / "feedback.tsv"
        env.update(GAYBAR_WALLPAPER_PRESENT_LOG=str(tsv))
        env.pop("GAYBAR_CONTROL_SOCKET", None)
        log = stack.enter_context((out / "client.log").open("wb"))
        host = subprocess.Popen(
            [binary, "run", path], env=env, stdout=log, stderr=subprocess.STDOUT
        )
        stack.callback(stop, host)

        def lines():
            return tsv.read_text().splitlines() if tsv.exists() else []

        def completed(phase):
            ends = {
                (r.split("\t")[1], r.split("\t")[2])
                for r in lines()
                if r.startswith("submit\t") and f"\t{phase}\t" in r
            }
            return any(
                (r.split("\t")[1], r.split("\t")[2]) in ends
                for r in lines()
                if r.startswith("presented\t")
            )

        wait(lambda: completed("boot"), timeout=45)
        subprocess.run(
            [binary, "wallpaper", "next"],
            env=env,
            capture_output=True,
            check=True,
            timeout=5,
        )
        wait(lambda: completed("end"), timeout=20)
        stop(host)
    report = json.loads(
        subprocess.check_output(
            [sys.executable, Path(__file__).with_name("presentation_report.py"), tsv]
        )
    )
    outputs = report["outputs"]
    assert len(outputs) == 1 and not report["diagnostics"], report
    target = outputs[0]
    assert (
        target["output"] == "HEADLESS-1" and target["active_intervals_ms"]["n"] > 0
    ), report
    assert target["outcomes_by_phase"]["motion"]["presented"] >= 2, report
    assert not target["synchronized_to_other_output"], report
    text = (out / "client.log").read_text()
    wire = len(re.findall(r" -> wp_presentation#[0-9]+\.feedback\(", text))
    if not wire:
        wire = len(re.findall(r" -> wp_presentation@[0-9]+\.feedback\(", text))
    commits = len(re.findall(r" -> wl_surface[#@][0-9]+\.commit\(", text))
    assert wire == target["commits"] == commits, (wire, target["commits"], commits)
    (out / "summary.json").write_text(json.dumps(report, indent=2) + "\n")
    print(
        f"{wire} wire feedback requests matched {target['commits']} real wallpaper commits; {target['active_intervals_ms']['n']} presentation intervals; {target['synchronized_outputs']}"
    )


if __name__ == "__main__":
    main()
