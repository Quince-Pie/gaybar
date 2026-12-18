#!/usr/bin/env python3
"""Summarize wp_presentation feedback for actual wallpaper commits; input is the private presenter probe TSV."""

import argparse
from collections import Counter, defaultdict
import json
import math
from pathlib import Path


def distribution(nums):
    if not nums:
        return {"n": 0}
    nums = sorted(nums)
    pick = lambda q: nums[math.ceil(len(nums) * q) - 1]
    return {
        "n": len(nums),
        "p50": pick(0.50),
        "p95": pick(0.95),
        "p99": pick(0.99),
        "max": nums[-1],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    args = parser.parse_args()
    rows = {}
    clocks = {}
    diagnostics = []
    for line_no, line in enumerate(args.input.read_text().splitlines(), 1):
        row = line.split("\t")
        op = row[0]
        if op in {"start", "manager"}:
            continue
        pid, arg = int(row[1]), int(row[2])
        if op == "clock":
            clocks[pid] = arg
            continue
        if op == "error" and arg == 0:
            diagnostics.append(row)
            continue
        key = (pid, arg)
        if op == "submit":
            if key in rows:
                raise ValueError(
                    f"duplicate commit key at {line_no}; use a fresh file per run"
                )
            rows[key] = dict(
                pid=pid,
                id=arg,
                global_id=int(row[3]),
                target_id=int(row[4]),
                surf=int(row[5]),
                name=row[6],
                size=[int(row[7]), int(row[8])],
                phase=row[9],
                progress=float(row[10]),
                track=int(row[11]),
                mono=int(row[12]),
                submit=int(row[13]),
                status="unresolved",
                sync=[],
            )
            continue
        entry = rows[key]
        if op == "coverage":
            entry["attachments"] = int(row[3])
            entry["damage"] = int(row[4]) * int(row[5])
            entry["effects"] = int(row[6]) * int(row[7])
            continue
        if op == "sync":
            entry["sync"].append((int(row[3]), int(row[4]), row[5]))
            continue
        if entry["status"] != "unresolved":
            raise ValueError(f"duplicate terminal event for {key} at row {line_no}")
        entry["status"] = op
        if op == "presented":
            entry.update(
                time=int(row[3]) * 1_000_000_000 + int(row[4]),
                refresh=int(row[5]),
                seq=int(row[6]),
                flags=int(row[7]),
            )
        elif op == "error":
            diagnostics.append(row)
        elif op not in {"discarded", "pending"}:
            raise ValueError(f"unknown event at {line_no}: {op}")
    grouped = defaultdict(list)
    for entry in rows.values():
        grouped[
            (
                entry["pid"],
                entry["name"],
                entry["global_id"],
                entry["target_id"],
                entry["surf"],
            )
        ].append(entry)
    outputs = []
    for (pid, name, global_id, target_id, surface), entries in grouped.items():
        phases = defaultdict(Counter)
        displayed = []
        actual = Counter()
        mismatches = 0
        unknown = 0
        runs = defaultdict(list)
        coverage = defaultdict(Counter)
        attachments = 0
        for entry in entries:
            phases[entry["phase"]][entry["status"]] += 1
            if entry["phase"] in {"motion", "end"}:
                runs[entry["track"]].append(entry)
            if "attachments" in entry:
                area = (
                    "callback_only"
                    if entry["attachments"] == attachments
                    else ("damaged" if entry["damage"] else "empty_damage")
                )
                entry["coverage_kind"] = area
                attachments = entry["attachments"]
                coverage[entry["phase"]][f"{area}_{entry['status']}"] += 1
            if entry["status"] == "presented":
                displayed.append(entry)
                mappings = set(entry["sync"])
                if mappings:
                    if all(target_id != proxy for proxy, _, _ in mappings):
                        mismatches += 1
                    for proxy, global_, label in sorted(mappings):
                        actual[f"{label} (global {global_}, proxy {proxy})"] += 1
                else:
                    unknown += 1
        per_run = []
        all_intervals, all_gaps, all_latency = [], [], []
        changed_intervals = []
        refresh = Counter()
        flags = Counter()
        for track, group in runs.items():
            shown = [x for x in group if x["status"] == "presented"]
            for entry in shown:
                refresh[entry["refresh"]] += 1
                flags[entry["flags"]] += 1
            intervals, gaps, latencies = [], [], []
            for entry in shown:
                if entry["submit"] > 0:
                    latencies.append((entry["time"] - entry["submit"]) / 1_000_000)
            discontinuities = 0
            for a, b in zip(shown, shown[1:]):
                if set(a["sync"]) != set(b["sync"]):
                    discontinuities += 1
                    continue
                delta = b["time"] - a["time"]
                if delta <= 0:
                    discontinuities += 1
                    continue
                intervals.append(delta / 1_000_000)
                if a.get("coverage_kind") == b.get("coverage_kind") == "damaged":
                    changed_intervals.append(delta / 1_000_000)
                if (
                    a["sync"]
                    and a["seq"]
                    and b["seq"] > a["seq"]
                    and (a["flags"] & b["flags"] & 1)
                ):
                    gaps.append(b["seq"] - a["seq"] - 1)
            all_intervals.extend(intervals)
            all_gaps.extend(gaps)
            all_latency.extend(latencies)
            per_run.append(
                dict(
                    animation_monotonic_ns=track,
                    events=Counter(e["status"] for e in group),
                    first_progress=group[0]["progress"],
                    last_progress=group[-1]["progress"],
                    interval_ms=distribution(intervals),
                    vblank_intervals_with_seq=len(gaps),
                    elapsed_vblanks_without_new_wallpaper_frame=sum(gaps),
                    output_or_clock_discontinuities=discontinuities,
                )
            )
        outputs.append(
            dict(
                pid=pid,
                output=name,
                output_global=global_id,
                output_proxy=target_id,
                surface_proxy=surface,
                sizes=sorted(
                    {f"{e['size'][0]}x{e['size'][1]}" for e in entries if e["size"][0]}
                ),
                commits=len(entries),
                presented=len(displayed),
                outcomes_by_phase=phases,
                coverage_by_phase=coverage,
                synchronized_outputs=actual,
                missing_sync_output=unknown,
                synchronized_to_other_output=mismatches,
                active_intervals_ms=distribution(all_intervals),
                consecutive_damaged_presentations_ms=distribution(changed_intervals),
                active_submit_to_present_ms=distribution(all_latency),
                active_refresh_ns=refresh,
                active_flags=flags,
                vblank_intervals_with_seq=len(all_gaps),
                active_elapsed_vblanks_without_new_wallpaper_frame=sum(all_gaps),
                animations=per_run,
            )
        )
    print(
        json.dumps(
            dict(
                clocks=clocks,
                flags={"VSYNC": 1, "HW_CLOCK": 2, "HW_COMPLETION": 4, "ZERO_COPY": 8},
                diagnostics=diagnostics,
                outputs=outputs,
            ),
            indent=2,
        )
    )


if __name__ == "__main__":
    main()
