#!/usr/bin/env python3
"""Independently exercise the directory-FD cache, then compare measured byte accounting and rescanning."""
import argparse
import csv
import json
from pathlib import Path
import statistics
import subprocess
import tempfile


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--repo", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument("--cpu")
    p.add_argument("--cc", default="gcc")
    p.add_argument("--proof-only", action="store_true")
    a = p.parse_args()
    root = a.output.resolve()
    root.mkdir(parents=True)
    src = a.repo.resolve() / "src/wallpaper"
    here = Path(__file__).resolve().parent
    for name in ("proof","bench"):
        subprocess.run([a.cc,"-D_GNU_SOURCE","-std=c23","-O3","-UNDEBUG","-pthread","-I"+str(src),"-I"+str(src.parent),
                        here/f"cache_{name}.c",src/"cache.c","-o",root/name],check=True)
    with tempfile.TemporaryDirectory(dir=root) as d:
        subprocess.run([root/"proof", d],check=True)
    if a.proof_only:
        return
    measures = {}
    for size,count in [(4096,250),(5120*2880*4,12)]:
        for rep in range(a.repeat):
            for mode in ([0,1] if rep%2 == 0 else [1,0]):
                label = "rescan" if mode else "accounted"
                csvfile = root/f"{size}-{rep}-{label}.csv"
                prefix = ["taskset","-c",a.cpu] if a.cpu else []
                with tempfile.TemporaryDirectory(dir=root) as d, csvfile.open("w") as f:
                    subprocess.run([*prefix,root/"bench",d,str(size),str(mode),"512",str(count)],stdout=f,check=True)
                with csvfile.open() as f:
                    columns = measures.setdefault(f"{size}/{label}",[[],[],[],[],[]])
                    for row in csv.reader(f):
                        times = [int(n)/1000 for n in row[2:]]
                        for column,val in zip(columns,times+[sum(times)],strict=True):
                            column.append(val)
    report={}
    for key,cols in measures.items():
        report[key] = {"observations":len(cols[0])}
        for name,vals in zip(("allocate","write","publish","hit","complete"),cols,strict=True):
            report[key][name+"_p50p95_us"]=[statistics.median(vals),statistics.quantiles(vals,n=100,method="inclusive")[94]]
        print(key,report[key])
    (root/"summary.json").write_text(json.dumps(report,indent=2)+"\n")


if __name__ == "__main__":
    main()
