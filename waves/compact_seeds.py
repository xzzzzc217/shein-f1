"""Seed capacity-tight wave groups with hierarchical footprint order and feasible repair."""
import argparse
import csv
import hashlib
import json
import math
from datetime import datetime, timezone
from pathlib import Path

from construct_seeds import load_attributes
import numpy as np
from scipy.cluster.hierarchy import leaves_list, linkage
from scipy.spatial.distance import squareform


def penalty(qty, lines):
    # Hard violations drive the repair; valid groups have exactly zero penalty.
    return np.maximum(qty-85000,0)/3000 + 3*np.maximum(lines-7,0)


def repair(order, items, line, similarity, even, rng, capacities=None):
    n=len(order); groups=(n+23)//24
    if capacities is None:
        capacities=([n//groups+int(j<n%groups) for j in range(groups)] if even else
                    [24]*(groups-1)+[n-24*(groups-1)])
    if len(capacities)!=groups or sum(capacities)!=n or min(capacities)<1 or max(capacities)>24:
        raise ValueError("Seed group capacities do not cover the bucket")
    assignment=np.empty(n,dtype=np.int32)
    assignment[order]=np.repeat(np.arange(groups),capacities)
    qty=np.bincount(assignment,weights=items,minlength=groups).astype(np.int32)
    counts=np.zeros((groups,int(line.max())+1),dtype=np.int32)
    np.add.at(counts,(assignment,line),1)
    distinct=np.count_nonzero(counts,axis=1)
    bad=penalty(qty,distinct)
    distance=0.0
    for epoch in range(220):
        if float(bad.max())==0:
            return assignment, epoch
        g=int(np.argmax(bad))
        best=None
        for a in np.flatnonzero(assignment==g):
            cand=np.flatnonzero(assignment!=g)
            dest=assignment[cand]; l1=line[a]; l2=line[cand]
            unequal=l1!=l2
            dg=distinct[g] - ((counts[g,l1]==1)&unequal) + ((counts[g,l2]==0)&unequal)
            dh=distinct[dest] - ((counts[dest,l2]==1)&unequal) + ((counts[dest,l1]==0)&unequal)
            diff=items[cand]-items[a]
            change=penalty(qty[g]+diff,dg)+penalty(qty[dest]-diff,dh)-bad[g]-bad[dest]
            # Preserve the local route affinities of a repaired initial order.
            progress=change + 0.0001*(1.0-similarity[a,cand]) + 1e-9*rng.random(len(cand))
            pos=int(np.argmin(progress))
            key=(float(progress[pos]),int(a),int(cand[pos]),float(change[pos]))
            if best is None or key<best:
                best=key
        if best is None or best[3]>1e-6:
            return None,epoch
        _,a,b,delta=best
        distance=distance+1 if delta>=-1e-10 else 0
        if distance>40:
            return None,epoch
        h=assignment[b]; la=line[a]; lb=line[b]
        qty[g]+=items[b]-items[a]; qty[h]+=items[a]-items[b]
        counts[g,la]-=1;counts[g,lb]+=1;counts[h,lb]-=1;counts[h,la]+=1
        distinct[g]=np.count_nonzero(counts[g]);distinct[h]=np.count_nonzero(counts[h])
        bad[g]=penalty(qty[g],distinct[g]);bad[h]=penalty(qty[h],distinct[h])
        assignment[a],assignment[b]=h,g
    return None,epoch


def order_bucket(mode, ids, items, line, similarities, rng, size_weight, line_weight):
    n=len(ids)
    if mode=="size": return np.lexsort((ids,-items))
    if mode=="country_size": return np.lexsort((ids,-items,line))
    if mode=="country_random": return np.lexsort((rng.random(n),line))
    metric,method=mode.split("-")
    proximity=similarities[metric][np.ix_(ids,ids)]
    volume=np.log1p(items)
    distance=1.0-np.clip(proximity,0,1)
    distance+=size_weight*np.abs(volume[:,None]-volume[None,:])/max(1.0,np.std(volume))
    if line_weight:
        distance+=line_weight*(line[:,None]!=line[None,:])
    np.fill_diagonal(distance,0)
    return leaves_list(linkage(squareform(distance,checks=False),method=method,optimal_ordering=True))


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("input",type=Path)
    parser.add_argument("directory",type=Path)
    parser.add_argument("--hours",type=int,choices=(6,12),default=12)
    parser.add_argument("--only",help="Generate only a specific compact_NN_SS_E.csv recipe.")
    parser.add_argument("--canonical",action="store_true",help="Give every geographical feature a sorted coordinate.")
    args=parser.parse_args()
    args.directory.mkdir(parents=True,exist_ok=True)
    waves,similarities=load_attributes(args.input,True,args.canonical)
    created=waves["created"].to_numpy(); names=waves["wellen_code"].to_list()
    country=np.unique(waves["line"].to_numpy(),return_inverse=True)[1].astype(np.int32)
    qty=waves["items"].to_numpy().astype(np.int32)
    span=args.hours*3600
    end=((created+span-1)//span)*span
    clock=[datetime.fromtimestamp(int(t),timezone.utc).replace(tzinfo=None).isoformat(sep=" ") for t in end]
    forms=[("size",0,0),("country_size",0,0),("country_random",0,0)]
    forms.extend((metric+"-"+method,size,line) for metric in ("jaccard","coverage","cosine")
                 for method in ("average","complete") for size,line in ((0,0),(0.15,0),(0.10,0.12)))
    written=[]; signatures=set()
    for m,(mode,weight,line_weight) in enumerate(forms):
        if args.only and not args.only.startswith(f"compact_{m:02d}_"):
            continue
        orders={}
        for time in np.unique(end):
            ids=np.flatnonzero(end==time)
            orders[time]=order_bucket(mode,ids,qty[ids],country[ids],similarities,
                                      np.random.default_rng(3811),weight,line_weight)
        for shift in (0,8):
            for even in (False,True):
                fname=f"compact_{m:02d}_{shift:02d}_{int(even)}.csv"
                if args.only and args.only!=fname:
                    continue
                owner=np.full(len(names),-1,np.int32); offset=1; repairs=0
                for time,order in orders.items():
                    ids=np.flatnonzero(end==time)
                    g,s=repair(np.roll(order,shift),qty[ids],country[ids],
                               similarities["cosine"][np.ix_(ids,ids)],even,np.random.default_rng(3131))
                    if g is None: break
                    owner[ids]=g+offset;offset+=int(g.max())+1;repairs+=s
                if np.any(owner<0): continue
                sig=tuple(owner)
                if sig in signatures: continue
                signatures.add(sig)
                path=args.directory/fname
                with path.open("w",encoding="utf-8",newline="") as f:
                    writer=csv.writer(f,lineterminator="\n")
                    writer.writerow(["wellen_code","group","group_finish_time"])
                    writer.writerows(zip(names,owner,clock))
                written.append({"file":fname,"order":mode,"size_weight":weight,"line_weight":line_weight,
                                "offset":shift,"even_group_sizes":even,"repairs":int(repairs),
                                "groups":offset-1,"sha256":hashlib.sha256(path.read_bytes()).hexdigest()})
        print(mode,weight,line_weight,"plans",len(written),flush=True)
    (args.directory/"recipes.json").write_text(json.dumps(written,indent=2)+"\n",encoding="utf-8")
    if args.only and not written:
        raise SystemExit(f"Requested recipe did not produce a feasible assignment: {args.only}")


if __name__=="__main__":
    main()
