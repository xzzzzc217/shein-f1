"""Capacitated kernel clustering seeds, with assignment, price and country repair."""
import argparse
import csv
import hashlib
import json
from datetime import datetime, timezone
from pathlib import Path

from advanced_seeds import load_kernels
from compact_seeds import repair
from construct_seeds import load_attributes
import numpy as np
from scipy.optimize import linear_sum_assignment
from threadpoolctl import threadpool_limits


def cluster(base,qty,line,seed,weight,cohort_weight,small_bins):
    n=len(qty);k=(n+23)//24
    random=np.random.default_rng(seed)
    volume=np.log1p(qty.astype(np.float64))
    delta=(volume[:,None]-volume[None,:])/max(0.85,np.std(volume))
    kernel=(base.astype(np.float64)+weight*np.exp(-0.5*delta**2)
            +cohort_weight*(line[:,None]==line[None,:]))
    diag=np.diag(kernel)
    distances=np.maximum(0,diag[:,None]+diag[None,:]-2*kernel)
    centers=[int(random.integers(n))]
    closest=distances[:,centers[0]].copy()
    while len(centers)<k:
        probability=np.cumsum(closest)
        if probability[-1]<=0:
            point=next(i for i in range(n) if i not in centers)
        else:
            point=int(np.searchsorted(probability,random.random()*probability[-1],side="right"))
        centers.append(point)
        closest=np.minimum(closest,distances[:,point]);closest[centers]=0
    capacity=np.full(k,24,dtype=np.int32)
    short=24*k-n
    small=np.argsort(qty[centers],kind="stable")[:small_bins]
    for i in range(short):
        capacity[small[i%len(small)]]-=1
    slots=np.repeat(np.arange(k),capacity)
    price=np.zeros(k); line_cost=np.zeros((int(line.max())+1,k))
    feature_cost=distances[:,centers]
    assignment=None
    best=None;best_merit=np.inf
    perturb=1e-9*random.random((n,k))
    for iteration in range(24):
        cost=feature_cost+qty[:,None]*price[None,:]/1500.0+line_cost[line]+perturb
        row,column=linear_sum_assignment(cost[:,slots])
        next_assignment=np.empty(n,dtype=np.int32);next_assignment[row]=slots[column]
        group_load=np.bincount(next_assignment,weights=qty,minlength=k)
        counts=np.zeros((int(line.max())+1,k),dtype=np.int32)
        np.add.at(counts,(line,next_assignment),1)
        membership=np.zeros((n,k));membership[np.arange(n),next_assignment]=1
        affinity=kernel@membership/capacity[None,:]
        center_norm=(affinity*membership).sum(axis=0)/capacity
        feature_cost=diag[:,None]-2*affinity+center_norm[None,:]
        distortion=float(feature_cost[np.arange(n),next_assignment].sum())
        overflow=float(np.maximum(group_load-85000,0).sum()/2500)
        excess=np.maximum((counts>0).sum(axis=0)-7,0).sum()
        merit=distortion+overflow+3*excess
        if merit<best_merit:
            best_merit=merit;best=next_assignment.copy()
        price=np.maximum(0,0.70*price+0.04*(group_load-82000)/10000)
        target_lines=np.argsort(-counts,axis=0,kind="stable")[:7,:]
        allowed=np.zeros_like(counts,dtype=bool)
        np.put_along_axis(allowed,target_lines,True,axis=0)
        pressure=np.where((counts>0).sum(axis=0)>7,0.18,0.06)
        line_cost=0.5*line_cost+0.5*(~allowed)*pressure[None,:]
        if assignment is not None and np.array_equal(assignment,next_assignment) and not excess and not overflow:
            break
        assignment=next_assignment
    order=np.argsort(best,kind="stable")
    return repair(order,qty,line,base,False,np.random.default_rng(71219),capacity.tolist())


def generate(a):
    waves,_=load_attributes(a.source,False)
    kernels=load_kernels(a.source,a.cache,waves)
    names=waves["wellen_code"].to_list();qty=waves["items"].to_numpy().astype(np.int32)
    line=np.unique(waves["line"].to_numpy(),return_inverse=True)[1].astype(np.int32)
    finish=((waves["created"].to_numpy()+43199)//43200)*43200
    clock=[datetime.fromtimestamp(int(t),timezone.utc).replace(tzinfo=None).isoformat(sep=" ") for t in finish]
    recipes=[];a.out.mkdir(parents=True,exist_ok=True)
    for family,(kind,similarity) in enumerate(kernels.items()):
        for weights,(volume,country) in enumerate(((0.20,0.12),(0.65,0.12),(0.35,0.28))):
            for seed in (71,933):
                for small in (1,3):
                    file=f"center_{family}_{weights}_{seed}_{small}.csv"
                    if a.only and file!=a.only:continue
                    groups=np.full(len(names),-1,np.int32);next_id=1;fixes=0
                    for time in sorted(set(finish)):
                        ids=np.flatnonzero(finish==time)
                        local=similarity[np.ix_(ids,ids)]
                        allocated,repaired=cluster(local,qty[ids],line[ids],seed,volume,country,small)
                        if allocated is None:break
                        groups[ids]=allocated+next_id;next_id+=int(allocated.max())+1;fixes+=repaired
                    if (groups<0).any():continue
                    path=a.out/file
                    with path.open("w",encoding="utf-8",newline="") as f:
                        writer=csv.writer(f,lineterminator="\n");writer.writerow(["wellen_code","group","group_finish_time"])
                        writer.writerows(zip(names,groups,clock))
                    recipes.append({"file":file,"kernel":kind,"volume_weight":volume,"country_weight":country,
                                    "seed":seed,"small_bins_per_clock":small,"group_count":next_id-1,
                                    "repair_steps":int(fixes),"sha256":hashlib.sha256(path.read_bytes()).hexdigest()})
            print(kind,weights,len(recipes),flush=True)
    (a.out/"recipes.json").write_text(json.dumps(recipes,indent=2)+"\n",encoding="utf-8")
    if a.only and not recipes:raise ValueError("Requested seed did not yield a legal group plan")


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("source",type=Path);parser.add_argument("cache",type=Path);parser.add_argument("out",type=Path)
    parser.add_argument("--only")
    with threadpool_limits(limits=1):generate(parser.parse_args())
