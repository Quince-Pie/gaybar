#!/usr/bin/env python3
"""Compare complete Linux cache publication, including duplicate keys and lock ownership."""
import argparse
import csv
import json
from pathlib import Path
import os
import statistics
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
VARIANTS = ("native", "proc", "early", "contended")

def change_once(src, old, new):
    if src.count(old) != 1:
        raise ValueError(old)
    return src.replace(old, new)

WINNER = """static bool published_winner(int directory, const char *name, size_t size)
{
    struct stat st;
    return !fstatat(directory, name, &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode) &&
           st.st_size >= 0 && (uintmax_t)st.st_size == size;
}
"""

BLOCKING = """    pthread_mutex_lock(&c->publish);
    int r;
    do
        r = flock(c->directory, LOCK_EX);
    while (r < 0 && errno == EINTR);"""

CONTENDED = """    if (pthread_mutex_trylock(&c->publish)) {
        if (published_winner(c->directory, name, size))
            return;
        pthread_mutex_lock(&c->publish);
    }
    int r;
    do
        r = flock(c->directory, LOCK_EX | LOCK_NB);
    while (r < 0 && errno == EINTR);
    if (r < 0 && errno == EWOULDBLOCK && !published_winner(c->directory, name, size)) {
        do
            r = flock(c->directory, LOCK_EX);
        while (r < 0 && errno == EINTR);
    }"""

def candidate(src, name):
    if "static bool published_winner(" in src:
        src = change_once(src, WINNER, "")
        src = change_once(src, CONTENDED, BLOCKING)
    if name == "proc":
        old = '    if (linkat(fd, "", c->directory, name, AT_EMPTY_PATH) < 0)'
        new = ('    char proc[64];\n'
               '    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);\n'
               '    if (linkat(AT_FDCWD, proc, c->directory, name, AT_SYMLINK_FOLLOW) < 0)')
        return change_once(src, old, new)
    if name == "native":
        return src
    decl = "void gb_wall_cache_publish("
    src = change_once(src, decl, WINNER + decl)
    if name == "early":
        old = "    pthread_mutex_lock(&c->publish);"
        return change_once(src, old, """    if (published_winner(c->directory, name, size))
        return;
""" + old)
    return change_once(src, BLOCKING, CONTENDED)

def build(args):
    out = args.output
    src = args.repo.resolve() / "src/wallpaper"
    out.mkdir(parents=True, exist_ok=True)
    for name in args.variants:
        directory = out / name
        directory.mkdir(exist_ok=True)
        (directory / "cache.c").write_text(candidate((src / "cache.c").read_text(), name))
        for binary, fixture in [("proof", HERE / "cache_proof.c"), ("bench", HERE / "cache_bench.c"),
                                ("race", HERE / "cache_race.c")]:
            subprocess.run([args.cc, "-D_GNU_SOURCE", "-std=c23", "-O3", "-UNDEBUG", "-pthread",
                            "-I" + str(src), "-I" + str(src.parent), fixture, directory / "cache.c", "-o", directory / binary], check=True)
        with tempfile.TemporaryDirectory(dir=out) as d:
            subprocess.run([directory / "proof", d], check=True)
        result = []
        for owner in ("mutex", "flock"):
            with tempfile.TemporaryDirectory(dir=out) as d:
                r = subprocess.run([directory / "race", d, "stall", owner], capture_output=True,
                                   text=True, check=True)
            result.append(r.stdout.rstrip())
        print(name, *result, flush=True)

def measure(args):
    out = args.output / args.phase
    out.mkdir()
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})
    rows = []
    for i in range(args.repeat):
        index = (i + (args.phase == "confirm")) % len(args.variants)
        order = args.variants[index:] + args.variants[:index]
        for name in order:
            binary = args.output / name
            for size, pre, count, group in ((4096,256,256,1), (4096,256,256,4),
                                             (58982400,256,args.large_count,1),
                                             (58982400,256,args.large_count,4)):
                if size > 4096 and args.large_count == 0:
                    continue
                with tempfile.TemporaryDirectory(dir=out) as d:
                    result = subprocess.run([binary / "bench", d, str(size), "0", str(pre),
                                             str(count), str(group)], check=True, text=True, capture_output=True)
                for source in csv.reader(result.stdout.splitlines()):
                    j, _, allocate, write, publish, read = map(int, source)
                    rows.append([name,i,size,group,"first" if j % group == 0 else "duplicate",
                                 allocate+write+publish+read, publish])
            for owner in ("mutex", "flock"):
                with tempfile.TemporaryDirectory(dir=out) as d:
                    source=subprocess.run([binary/"race",d,"race",owner,"4","160"],
                                          check=True, text=True, capture_output=True).stdout
                for elapsed in map(int, source.splitlines()):
                    rows.append([name,i,4096,4,"race-"+owner,elapsed,0])
    with (out / "samples.csv").open("w", newline="") as f:
        w=csv.writer(f)
        w.writerow(["candidate","repetition","bytes","group","case","complete_ns","publish_ns"])
        w.writerows(rows)
    groups={}
    for name,i,size,group,case,complete,publish in rows:
        k=f"{name}/{size}/{group}/{case}"
        a,b=groups.setdefault(k, ([],[]))
        a.append(complete/1000)
        b.append(publish/1000)
    res={}
    for k, (a,b) in groups.items():
        def stats(c):
            return [len(c), statistics.median(c), statistics.quantiles(c,n=20,method="inclusive")[-1]] if len(c)>1 else [len(c), *c, *c]
        res[k]={"complete_us":stats(a), "publish_us":stats(b)}
    (out/"summary.json").write_text(json.dumps(res,indent=2)+"\n")

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--repo", type=Path, required=True)
    p.add_argument("--output",type=Path,required=True)
    p.add_argument("--cc",default="gcc")
    p.add_argument("--build",action="store_true")
    p.add_argument("--phase", choices=("select","confirm"))
    p.add_argument("--variants",choices=VARIANTS,nargs="+",default=list(VARIANTS))
    p.add_argument("--repeat",type=int,default=4)
    p.add_argument("--large-count",type=int,default=8)
    p.add_argument("--cpu",type=int)
    args=p.parse_args()
    args.output=args.output.resolve()
    if args.build:
        build(args)
    if args.phase:
        measure(args)

if __name__ == "__main__":
    main()
