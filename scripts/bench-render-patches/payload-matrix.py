import argparse, csv, io, json, os, random, statistics, subprocess, sys
from pathlib import Path
here=Path(__file__).resolve().parent
p=argparse.ArgumentParser();p.add_argument('--bin-dir',type=Path,default=here);p.add_argument('--output',required=True,type=Path);p.add_argument('--cpu',type=int,required=True);p.add_argument('--blocks',type=int,default=3);p.add_argument('--reps',type=int,default=25);p.add_argument('--seed',type=int,default=18471);p.add_argument('--variants',nargs='+',default=['master','flat','binary','radix','ranked','small']);p.add_argument('--limit',nargs='+');args=p.parse_args()
cases={
    'tiny-one':(8,1,1,16,'singletext',8,1,'sequential'),
    'medium-one':(512,1,1,64,'singletext',32,1,'random'),
    'many-one':(4096,1,1,256,'singletext',32,1,'random'),
    'long-text':(1024,1,1,2048,'singletext',32,1,'random'),
    'sparse-one':(768,131,1,128,'singletext',32,1,'random'),
    'mixed-sorted':(1024,1,128,64,'sorted',64,1,'sequential'),
    'mixed-random':(1024,1,128,64,'random',64,1,'random'),
    'same-four':(1024,1,128,64,'duplicate',64,1,'random'),
    'cluster':(1024,1,32,64,'cluster',32,1,'random'),
    'cold-mixed':(2048,1,512,64,'random',128,1,'random'),
    'sparse-mixed':(768,131,128,64,'random',64,1,'random'),
    'full-scan':(2048,1,1,64,'singletext',2048,1,'sequential'),
    'unique':(2048,1,32,128,'random',64,0,'random'),
}
if os.environ.get('GSP_PAYLOAD_SWEEP'):
 cases={f'{keys}x{length}':(keys,1,1,length,'singletext',32,1,'random') for keys in (512,4096) for length in (256,512,768,1024,1536,2048,4096)}
if args.limit:cases={k:cases[k] for k in args.limit}
os.sched_setaffinity(0,{args.cpu});rng=random.Random(args.seed);args.output.mkdir(exist_ok=False)
(args.output/'cases.json').write_text(json.dumps(cases,indent=1))
meta=dict(cpu=args.cpu,blocks=args.blocks,reps=args.reps,seed=args.seed,variants=args.variants,kernel=os.uname().release,compiler=subprocess.check_output(['cc','--version'],text=True).splitlines()[0])
(args.output/'environment.json').write_text(json.dumps(meta,indent=1))
with (args.output/'rows.jsonl').open('x',buffering=1) as out:
 for block in range(args.blocks):
    runs=[(k,m) for k in cases for m in args.variants];rng.shuffle(runs)
    for name,mode in runs:
        keys,space,n,t,pattern,reads,hold,scan=cases[name];seed=args.seed+block*290617+list(cases).index(name)*1009
        exe=args.bin_dir/('masterbench' if mode=='master' else mode+'-bench')
        info=subprocess.run([exe,*map(str,[keys,space,n,t,args.reps,seed,pattern,reads,hold,scan])],capture_output=True,text=True,check=True)
        samples=[tuple(map(int,row)) for row in csv.reader(io.StringIO(info.stdout))]
        assert len(samples)==args.reps
        out.write(json.dumps(dict(block=block,name=name,mode=mode,seed=seed,rss=int(info.stderr.split()[-1]),samples=samples))+'\n')
    print('completed block',block+1,flush=True)
def report(path):
 groups={}
 for l in (path/'rows.jsonl').read_text().splitlines():
    r=json.loads(l); groups.setdefault((r['block'],r['name']),[]).append(r)
 for k,gr in groups.items():
    expected=[r[-1] for r in gr[0]['samples']]
    assert all(expected==[z[-1] for z in q['samples']] for q in gr),(k,[(v['mode'],v['samples'][0][-1]) for v in gr])
 data={}
 for gr in groups.values():
    for row in gr:data.setdefault((row['name'],row['mode']),[]).append(row)
 for k,gr in sorted(data.items()):
    out=[]
    for m in [1,2,3]:
        vals=[v[m]/1000 for r in gr for v in r['samples']]; q=statistics.quantiles(vals,n=100,method='inclusive')
        out.extend([round(statistics.median(vals),3),round(q[94],3),round(q[98],3)])
    print(*k,*out,round(statistics.median(v[5] for r in gr for v in r['samples'])/1024,1),round(statistics.median(v[6] for r in gr for v in r['samples'])/1024,1),max(r['rss'] for r in gr),sep=',')
report(args.output)
