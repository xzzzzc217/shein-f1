"""Generate compact route- and SKU-informed starting assignments on the two fixed clocks."""
import argparse
import csv
import hashlib
import json
from datetime import datetime, timezone
from pathlib import Path

from compact_seeds import repair
from construct_seeds import load_attributes
import numpy as np
import polars as pl
from scipy.cluster.hierarchy import linkage, leaves_list
from scipy.sparse import csr_matrix
from scipy.spatial.distance import squareform


W="wellen_code"


def cosine_kernel(points, keys, waves, idf):
    features=points.select(keys).unique().sort(keys).with_row_index("feature")
    rows=points.join(features,on=keys).join(waves.select(W).with_row_index("i"),on=W)
    amplitude=rows["value"].to_numpy().astype(np.float64)
    matrix=csr_matrix((amplitude,(rows["i"].to_numpy(),rows["feature"].to_numpy())),
                      shape=(waves.height,features.height))
    if idf:
        prevalence=np.bincount(matrix.indices,minlength=matrix.shape[1])
        matrix=matrix.multiply(np.sqrt(1.0+np.log((waves.height+1.0)/(prevalence+1.0)))).tocsr()
    gram=(matrix@matrix.T).toarray()
    norm=np.sqrt(gram.diagonal().copy())
    denominator=norm[:,None]*norm[None,:]
    return np.divide(gram,denominator,out=np.zeros_like(gram),where=denominator>0).astype(np.float32)


def load_kernels(source,cache,waves):
    names=np.asarray(waves[W].to_list())
    if cache.exists():
        stored=np.load(cache,allow_pickle=False)
        if not np.array_equal(stored["wave_names"],names):
            raise ValueError("Feature cache does not match wave ordering")
        return {key:stored[key] for key in ("aisle","physical","sku_mix","sku_heavy")}
    raw=pl.scan_csv(source,separator="\t",infer_schema=False).filter(pl.col("package_goods_type")=="2")
    coords=raw.select(W,"sub_warehouse_id","area_id",
                      pl.col("location_nm").str.extract(r"^[^-]+-(\d{2})",1).cast(pl.Int16,strict=False).fill_null(-1).alias("aisle"),
                      pl.col("location_nm").str.extract(r"^[^-]+-\d{2}(\d{2})-",1).cast(pl.Int16,strict=False).fill_null(-1).alias("shelf"),
                      pl.col("max_shelf_num").cast(pl.Int16).alias("shelf_end"))
    zone=["sub_warehouse_id","area_id"]
    region_rows=coords.group_by([W,*zone]).len().with_columns(pl.col("len").log1p().alias("value")).collect()
    region=cosine_kernel(region_rows,zone,waves,True)
    aisle_keys=[*zone,"aisle"]
    aisle_rows=(coords.group_by([W,*aisle_keys]).agg(pl.len().alias("n"),
                (pl.col("shelf_end")-pl.col("shelf")).max().clip(lower_bound=0).alias("depth"))
                .with_columns((pl.col("n").log1p()*(0.7+0.2*pl.col("depth").log1p())).alias("value")).collect())
    aisle=cosine_kernel(aisle_rows,aisle_keys,waves,True)
    tiles=[*zone,"aisle_pair","shelf_band"]
    tile_rows=(coords.with_columns((pl.col("aisle")//2).alias("aisle_pair"),(pl.col("shelf")//8).alias("shelf_band"))
               .group_by([W,*tiles]).len().with_columns(pl.col("len").log1p().alias("value")).collect())
    tile=cosine_kernel(tile_rows,tiles,waves,True)
    physical=0.18*region+0.48*aisle+0.34*tile
    sku_pairs=raw.group_by([W,"sku_code"]).len().collect()
    multiple=sku_pairs.group_by("sku_code").len().filter(pl.col("len").is_between(2,250)).select("sku_code")
    sku_pairs=sku_pairs.join(multiple,on="sku_code",how="semi").with_columns(pl.col("len").log1p().alias("value"))
    sku=cosine_kernel(sku_pairs,["sku_code"],waves,True)
    kernels={"aisle":aisle,"physical":physical,"sku_mix":0.78*physical+0.22*sku,
             "sku_heavy":0.50*physical+0.50*sku}
    cache.parent.mkdir(parents=True,exist_ok=True)
    np.savez_compressed(cache,wave_names=names,**kernels)
    return kernels


def block_sizes(order,items,line,similarity):
    n=len(order);k=(n+23)//24
    widths=np.full((n+1,25),1e20,dtype=np.float64)
    for stop in range(1,n+1):
        left=max(0,stop-24); section=order[left:stop][::-1]
        dispersion=0.0;total=0;countries=set()
        for pos, wave in enumerate(section):
            size=pos+1
            if pos: dispersion+=float((1-similarity[wave,section[:pos]]).sum(dtype=np.float64))
            total+=int(items[wave]);countries.add(line[wave])
            # Homogeneous blocks keep path footprints together. Penalize invalid
            # blocks during ordering; final repair and the true scorer enforce all limits.
            widths[stop,size]=dispersion/max(1,size)+2.0*np.log1p(total/1500.0) \
                +12*max(len(countries)-7,0)**2+max((total-85000)/2200.0,0)**2
    dp=np.full((k+1,n+1),np.inf);prev=np.zeros((k+1,n+1),dtype=np.int16);dp[0,0]=0
    for groups in range(1,k+1):
        for end in range(max(groups,n-(k-groups)*24),min(n-(k-groups),groups*24)+1):
            sizes=np.arange(1,min(24,end)+1)
            values=dp[groups-1,end-sizes]+widths[end,sizes]
            best=int(np.argmin(values));dp[groups,end]=values[best];prev[groups,end]=sizes[best]
    capacities=[];end=n
    if not np.isfinite(dp[k,n]): raise ValueError("No cardinality-feasible continuous order")
    for groups in range(k,0,-1):
        size=int(prev[groups,end]);capacities.append(size);end-=size
    if end:raise ValueError("Boundary traceback failed")
    return list(reversed(capacities))


def main():
    p=argparse.ArgumentParser()
    p.add_argument("source",type=Path);p.add_argument("cache",type=Path);p.add_argument("out",type=Path)
    p.add_argument("--only",help="Generate only the specified recipe filename")
    a=p.parse_args();a.out.mkdir(parents=True,exist_ok=True)
    waves,_=load_attributes(a.source,False);kernels=load_kernels(a.source,a.cache,waves)
    names=waves[W].to_list(); items=waves["items"].to_numpy().astype(np.int32)
    line=np.unique(waves["line"].to_numpy(),return_inverse=True)[1].astype(np.int32)
    finish=((waves["created"].to_numpy()+43199)//43200)*43200
    clocks=[datetime.fromtimestamp(int(t),timezone.utc).replace(tzinfo=None).isoformat(sep=" ") for t in finish]
    recipes=[];seen=set()
    for kernel_no,(kernel_name,kernel) in enumerate(kernels.items()):
        for method_no,method in enumerate(("complete","average")):
            for weight_no,(size_weight,line_weight) in enumerate(((0.05,0.12),(0.12,0.12),(0.25,0.20))):
                prefix=f"latent_{kernel_no}{method_no}{weight_no}"
                if a.only and not a.only.startswith(prefix+"_"):continue
                ordering={}
                for stamp in sorted(set(finish)):
                    ids=np.flatnonzero(finish==stamp);local=kernel[np.ix_(ids,ids)]
                    volume=np.log1p(items[ids])
                    distance=1-np.clip(local.astype(np.float64),0,1)
                    distance+=size_weight*np.abs(volume[:,None]-volume[None,:])/max(1.0,np.std(volume))
                    lc=line[ids];distance+=line_weight*(lc[:,None]!=lc[None,:])
                    np.fill_diagonal(distance,0)
                    order=leaves_list(linkage(squareform(distance,checks=False),method=method,optimal_ordering=True))
                    ordering[stamp]=(ids,order,local)
                for roll in (0,6,12,18):
                    for dynamic in (False,True):
                        fname=f"{prefix}_{roll:02d}_{int(dynamic)}.csv"
                        if a.only and a.only!=fname:continue
                        group_of=np.full(waves.height,-1,np.int32);next_group=1;repairs=0
                        for stamp,(ids,order,local) in ordering.items():
                            rotated=np.roll(order,roll)
                            caps=block_sizes(rotated,items[ids],line[ids],local) if dynamic else None
                            kept,nrep=repair(rotated,items[ids],line[ids],local,False,np.random.default_rng(13631),caps)
                            if kept is None:break
                            group_of[ids]=kept+next_group;next_group+=int(kept.max())+1;repairs+=nrep
                        if np.any(group_of<0):continue
                        sig=group_of.tobytes()
                        if sig in seen:continue
                        seen.add(sig)
                        path=a.out/fname
                        with path.open("w",encoding="utf-8",newline="") as stream:
                            writer=csv.writer(stream,lineterminator="\n");writer.writerow([W,"group","group_finish_time"])
                            writer.writerows(zip(names,group_of,clocks))
                        recipes.append({"file":fname,"kernel":kernel_name,"linkage":method,"size_weight":size_weight,
                                        "line_weight":line_weight,"roll":roll,"dynamic_blocks":dynamic,
                                        "repairs":int(repairs),"groups":next_group-1,"sha256":hashlib.sha256(path.read_bytes()).hexdigest()})
                print(prefix,"feasible",len(recipes),flush=True)
    (a.out/"recipes.json").write_text(json.dumps(recipes,indent=2)+"\n",encoding="utf-8")
    if a.only and not recipes:raise SystemExit("Requested configuration failed repair")


if __name__=="__main__":
    main()
