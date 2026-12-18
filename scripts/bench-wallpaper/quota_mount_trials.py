from pathlib import Path
import ctypes, os, sys, tempfile, statistics, csv, subprocess, json

d = Path(sys.argv[1])
home = Path(sys.argv[2])
os.sched_setaffinity(0, {int(sys.argv[3])})
lib = ctypes.CDLL(None, use_errno=True)
source = home / "empty"
source.mkdir()
groups = {}
for target, phase in [
    (0, "select"),
    (256, "select"),
    (1056, "select"),
    (1056, "confirmation"),
]:
    for i in range(len(list(home.glob("mount-*"))), target):
        p = home / f"mount-{i}"
        p.mkdir()
        assert lib.mount(os.fsencode(source), os.fsencode(p), None, 4096, None) == 0, (
            ctypes.get_errno()
        )
    for n in (128, 512):
        for trial in range(3):
            names = ["scan", "list", "selected"]
            k = (trial + (phase == "confirmation")) % len(names)
            for form in names[k:] + names[:k]:
                with tempfile.TemporaryDirectory(dir=home) as p:
                    proc = subprocess.run(
                        [
                            d / "controls" / form / "work",
                            p,
                            "1",
                            "576" if phase == "confirmation" else "512",
                            "1",
                            str(n),
                            "0",
                            "4096",
                        ],
                        capture_output=True,
                        text=True,
                        check=True,
                    )
                    rows = [
                        tuple(map(int, row))
                        for row in csv.reader(proc.stdout.splitlines())
                    ]
                    groups.setdefault(f"{phase}/{target}/{n}/{form}", []).append(
                        [
                            sum(r[2] for r in rows) / 1e6,
                            statistics.median(r[1] for r in rows[:-1]) / 1e3,
                        ]
                    )
(d / "namespace.json").write_text(json.dumps(groups, indent=1) + "\n")
