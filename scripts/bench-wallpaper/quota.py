#!/usr/bin/env python3
import argparse, csv, json, os, statistics, subprocess, tempfile
from pathlib import Path

base = Path(__file__).resolve().parent
p = argparse.ArgumentParser(
    description="Qualify transactional decoded wallpaper cache quota accounting"
)
p.add_argument("phase", choices=("proof", "select", "gate", "confirm"))
p.add_argument("root", type=Path, help="output and ext4 working directory")
p.add_argument("--repo", type=Path, default=base.parents[1])
p.add_argument("--tmpfs", type=Path, default=Path("/dev/shm"))
p.add_argument("--cpu", type=int, required=True)
p.add_argument("--repeat", type=int, default=5)
p.add_argument("--cc", default="cc")
p.add_argument("--forms", nargs="+")
a = p.parse_args()
a.root = a.root.resolve()
a.root.mkdir(parents=True, exist_ok=True)
if not a.forms:
    a.forms = {
        "proof": ["selected"],
        "select": ["scan", "invalidate", "upper", "owner", "ledger"],
        "gate": [
            "scan",
            "upper",
            "hybrid2048",
            "hybrid4096",
            "hybrid8192",
            "hybrid16384",
            "hybrid32768",
            "owner-upper",
            "ledger-upper",
        ],
        "confirm": ["scan", "selected", "upper", "ledger-upper"],
    }[a.phase]
src = a.repo.resolve() / "src/wallpaper"
if a.phase != "proof" and a.repeat < 2:
    p.error("timing needs at least two independent lifetimes")
body = (src / "cache.c").read_text()
header = (src / "cache.h").read_text()
body_prefix = body[: body.index("\n}\n", body.index("int gb_wall_cache_allocate(")) + 3]
body_suffix = body[body.index("static bool published_winner(") :]
for form in a.forms:
    dest = a.root / "controls" / form
    dest.mkdir(parents=True, exist_ok=True)
    c = body
    h = header
    if form != "selected":
        control = (base / "quota_controls.inc").read_text()
        h = h.replace(
            "    size_t bytes, high, low;",
            """    size_t bytes, high, low;
    bool known, enroll;
    int notify, claim;
    dev_t claim_device;
    ino_t claim_inode;
    size_t last_size, visits;
    char last[192];""",
        )
        mode = {
            "scan": 0,
            "invalidate": 6,
            "upper": 5,
            "owner": 3,
            "ledger": 4,
            "owner-upper": 3,
            "ledger-upper": 4,
        }
        threshold = 0
        if form.startswith("hybrid"):
            threshold = int(form.removeprefix("hybrid"))
            ident = 5
        else:
            ident = mode[form]
        upper = int(form in ("owner-upper", "ledger-upper"))
        c = (
            f"#define QUOTA_FORM {ident}\n#define QUOTA_THRESHOLD {threshold}u\n"
            f"#define QUOTA_METADATA_UPPER {upper}\n"
            + body_prefix
            + control
            + body_suffix
        )
    (dest / "cache.h").write_text(h)
    (dest / "cache.c").write_text(c)
    flags = [
        a.cc,
        "-D_GNU_SOURCE",
        "-std=c23",
        "-O3",
        "-ffunction-sections",
        "-Wl,--gc-sections",
        "-UNDEBUG",
        "-pthread",
        "-I" + str(dest),
        "-I" + str(src),
        "-I" + str(a.repo.resolve() / "src"),
    ]
    if a.phase == "proof":
        if form != "selected":
            p.error("proof runs the exported selected representation")
        wrappers = (
            "linkat unlinkat fanotify_init fanotify_mark read fstatfs calloc".split()
        )
        subprocess.run(
            [
                *flags,
                base / "quota_proof.c",
                dest / "cache.c",
                *("-Wl,--wrap=" + x for x in wrappers),
                "-o",
                dest / "proof",
            ],
            check=True,
        )
        for parent in (a.root, a.tmpfs):
            with tempfile.TemporaryDirectory(dir=parent) as directory:
                subprocess.run([dest / "proof", directory], check=True)
    else:
        subprocess.run(
            [*flags, base / "quota_work.c", dest / "cache.c", "-o", dest / "work"],
            check=True,
        )
if a.phase == "proof":
    raise SystemExit(0)
os.sched_setaffinity(0, {a.cpu})
out = a.root / a.phase
out.mkdir(exist_ok=False)
cases = [
    ("six", 6, 1, 48, 2, 4096, 1),
    ("six-5k", 6, 1, 6, 2, 58982400, 1),
    ("one-6", 512, 1, 6, 0, 4096, 1),
    ("one-32", 512, 1, 32, 0, 4096, 1),
    ("one-128", 512, 1, 128, 0, 4096, 1),
    ("alt-128", 512, 4, 128, 0, 4096, 1),
    ("alt-512", 512, 4, 512, 0, 4096, 1),
    ("sat", 512, 1, 128, 1, 4096, 1),
    ("alt-sat", 512, 4, 128, 1, 4096, 1),
    ("dup", 512, 4, 192, 0, 4096, 4),
    ("big-5k", 256, 1, 5, 0, 58982400, 1),
]
if a.phase == "select":
    cases = [
        ("six", 6, 1, 48, 2, 4096, 1),
        ("six-5k", 6, 1, 6, 2, 58982400, 1),
        ("one-128", 512, 1, 128, 0, 4096, 1),
        ("alt-128", 512, 4, 128, 0, 4096, 1),
        ("sat", 512, 1, 128, 1, 4096, 1),
        ("alt-sat", 512, 4, 128, 1, 4096, 1),
        ("dup", 512, 4, 192, 0, 4096, 4),
        ("big-5k", 256, 1, 5, 0, 58982400, 1),
    ]
data = {}
with (out / "samples.csv").open("w") as fh:
    w = csv.writer(fh)
    w.writerow(["trial", "fs", "case", "form", "id", "pub_ns", "complete_ns"])
    for trial in range(a.repeat):
        for fs, parent in [("ext4", a.root), ("tmpfs", a.tmpfs)]:
            for ix, (label, pre, owners, n, sat, size, g) in enumerate(cases):
                if a.phase == "confirm" and pre > 8:
                    pre += 64
                r = (ix + trial + (a.phase == "confirm")) % len(a.forms)
                for form in a.forms[r:] + a.forms[:r]:
                    with tempfile.TemporaryDirectory(
                        dir=parent, prefix="gaybar-quota-gate-"
                    ) as d:
                        proc = subprocess.run(
                            [
                                a.root / "controls" / form / "work",
                                d,
                                *map(str, (owners, pre, g, n, sat, size)),
                            ],
                            capture_output=True,
                            text=True,
                            check=True,
                        )
                    rows = [
                        tuple(map(int, x)) for x in csv.reader(proc.stdout.splitlines())
                    ]
                    for i, pub, complete in rows:
                        w.writerow((trial, fs, label, form, i, pub, complete))
                    v = data.setdefault(
                        "/".join((fs, label, form)),
                        {
                            "life": [],
                            "pub": [],
                            "complete": [],
                            "close": [],
                            "first": [],
                        },
                    )
                    v["life"].append(sum(x[2] for x in rows) / 1000)
                    v["close"].append(rows[-1][-1] / 1000)
                    v["first"].append(rows[0][-1] / 1000)
                    v["pub"].extend(x[1] / 1000 for x in rows[:-1] if x[0] % g == 0)
                    v["complete"].extend(
                        x[2] / 1000 for x in rows[:-1] if x[0] % g == 0
                    )
summary = {
    k: {
        name: [
            len(a),
            statistics.median(a),
            statistics.quantiles(a, n=20, method="inclusive")[-1],
        ]
        for name, a in v.items()
    }
    for k, v in data.items()
}
(out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
