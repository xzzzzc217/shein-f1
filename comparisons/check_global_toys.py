"""Compare the global certificate with exact optima of small grid warehouses.

The exhaustive evaluator even permits same-SKU exchanges across clocks, which
is a relaxation of the official exchange rule. Wave-group deadlines still apply.
"""
import argparse
import itertools
import json
import math
import random
import subprocess
import tempfile
from collections import Counter, defaultdict
from pathlib import Path


def groupings(meta,quantities,limits):
    cap,items,max_lines=limits
    groups=[]
    def visit(w):
        if w==len(meta):
            owners=[0]*w
            for g,members in enumerate(groups):
                for member in members:owners[member]=g
            yield tuple(owners)
            return
        for i in range(len(groups)+1):
            new=i==len(groups)
            if new:groups.append([])
            members=groups[i]
            members.append(w)
            if (len(members)<=cap and sum(quantities[v] for v in members)<=items
                    and len({meta[v][2] for v in members})<=max_lines
                    and max(meta[v][0] for v in members)<=min(meta[v][1] for v in members)):
                yield from visit(w+1)
            members.pop()
            if new:groups.pop()
    yield from visit(0)


def route(points):
    total=60
    for (a,s,c,e),(b,t,d,f) in itertools.pairwise(sorted(set(points))):
        if min(s,t)<0:continue
        if a!=b:total+=11*abs(a-b)+3*(e-s+f-t)
        elif s!=t:total+=3*abs(s-t)
        elif c>=0 and d>=0:total+=2*abs(c-d)
    return total


def exact(meta,rows,limits):
    quantities=Counter(r[0] for r in rows)
    owners=list(groupings(meta,quantities,limits))
    by_sku=defaultdict(list)
    for i,r in enumerate(rows):by_sku[r[1]].append(i)
    choices=[list(set(itertools.permutations([rows[i][2:] for i in indices]))) for indices in by_sku.values()]
    best=10**20;configs=0
    for case in itertools.product(*choices):
        selected=[None]*len(rows)
        for rec,indices in zip(case,by_sku.values(),strict=True):
            for i,position in zip(indices,rec,strict=True):selected[i]=position
        for grouping in owners:
            tasks=defaultdict(list)
            for row,(z,a,s,c,e) in zip(rows,selected,strict=True):tasks[grouping[row[0]],z].append((a,s,c,e))
            best=min(best,sum(map(route,tasks.values())));configs+=1
    if not configs:raise ValueError("The generated case has no admissible assignment")
    return best,configs


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel",type=Path,required=True);p.add_argument("--out",type=Path,required=True)
    args=p.parse_args()
    rng=random.Random(61359);result=[];count=0
    with tempfile.TemporaryDirectory() as scratch:
        root=Path(scratch);input_file=root/"case.tsv";output_file=root/"answer.txt"
        while len(result)<80:
            n=rng.randrange(2,6);width=rng.randrange(1,5)
            dates=sorted(rng.randrange(7) for _ in range(n))
            meta=[(t,t+width,rng.randrange(3)) for t in dates]
            limits=(rng.randrange(1,4),rng.randrange(3,8),rng.randrange(1,4))
            ends={(z,a):rng.choice([4,7,11,22,158,200]) for z in range(2) for a in range(4)}
            rows=[]
            for w in range(n):
                for j in range(1+int(rng.random()<.38)):
                    sku=rng.randrange(4);z=rng.randrange(2);a=rng.randrange(4);e=ends[z,a]
                    shelf=-1 if rng.random()<.035 else rng.randrange(1,min(12,e)+1)
                    col=rng.choice([-1,0,2,5,8]);rows.append((w,sku,z,a,shelf,col,e))
            if math.prod(math.factorial(k) for k in Counter(r[1] for r in rows).values())>720:continue
            contents=[(*limits,n,len(rows)),*meta,*rows]
            input_file.write_text("".join(" ".join(map(str,row))+"\n" for row in contents),encoding="ascii")
            subprocess.run([str(args.kernel.resolve()),"--toy",str(input_file),str(output_file)],check=True)
            *parts,lower=map(int,output_file.read_text().split())
            optimum,evaluations=exact(meta,rows,limits)
            if not 0<=sum(parts)<=lower<=optimum:
                raise ValueError(f"Global certificate exceeds explicit optimum: {contents}, {parts}, {lower}, {optimum}")
            result.append({"case":len(result),"waves":n,"lower":lower,"relaxed_exact_optimum":optimum,"schedules_and_allocations":evaluations})
            count+=evaluations
    args.out.parent.mkdir(parents=True,exist_ok=True)
    report={"passed":True,"cases":len(result),"enumerated_schedules_and_stock_allocations":count,
            "maximum_excess":max(r["lower"]-r["relaxed_exact_optimum"] for r in result),"results":result}
    args.out.write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
    print(len(result),count,report["maximum_excess"])


if __name__=="__main__":main()
