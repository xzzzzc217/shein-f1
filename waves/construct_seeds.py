"""Create deterministic packing starts from wave size, country lines and route footprints."""
import argparse
import csv
import hashlib
import json
import os
from datetime import datetime, timezone
from pathlib import Path

os.environ.setdefault("POLARS_MAX_THREADS", "2")
os.environ.setdefault("OPENBLAS_NUM_THREADS", "1")

import numpy as np
import polars as pl
from scipy.sparse import csr_matrix


def load_attributes(source, geographic, canonical=False):
    original = pl.scan_csv(source, separator="\t", infer_schema=False)
    waves = (
        original.group_by("wellen_code")
        .agg(
            pl.col("create_time").first().str.to_datetime().dt.epoch("s").alias("created"),
            pl.col("national_line_type").first().alias("line"),
            (pl.col("package_goods_type") == "2").sum().alias("items"),
        )
        .sort("wellen_code")
        .collect()
    )
    if not geographic:
        return waves, None
    visits = (
        original.filter(pl.col("package_goods_type") == "2")
        .select("wellen_code", "area_id", pl.col("location_nm").str.extract(r"^[^-]+-(\d{2})",1)
                .cast(pl.Int16, strict=False).fill_null(-1).floordiv(4).alias("band"))
        .group_by(["wellen_code", "area_id", "band"]).len().collect()
    )
    positions = waves.select("wellen_code").with_row_index("row")
    places = visits.select("area_id", "band").unique()
    if canonical:
        places = places.sort(["area_id", "band"])
    places = places.with_row_index("col")
    entries = visits.join(positions, on="wellen_code").join(places, on=["area_id", "band"])
    triples = (entries["row"].to_numpy(), entries["col"].to_numpy())
    counts = entries["len"].to_numpy()
    matrix = csr_matrix((np.ones(entries.height, np.float32), triples),
                        shape=(waves.height, places.height))
    dot = (matrix @ matrix.T).toarray()
    sizes = dot.diagonal().copy()
    union = sizes[:,None] + sizes[None,:] - dot
    jaccard = np.divide(dot, union, out=np.zeros_like(dot), where=union > 0)
    coverage = np.divide(dot, np.sqrt(sizes[:, None] * sizes[None, :]),
                         out=np.zeros_like(dot), where=(sizes[:, None] * sizes[None, :]) > 0)
    weighted = csr_matrix((np.log1p(counts.astype(np.float32)), triples),
                          shape=(waves.height, places.height))
    dot = (weighted @ weighted.T).toarray()
    norm = np.sqrt(dot.diagonal().copy())
    cosine = np.divide(dot, norm[:, None] * norm[None, :],
                       out=np.zeros_like(dot), where=(norm[:, None] * norm[None, :]) > 0)
    return waves, {"jaccard":jaccard,"coverage":coverage,"cosine":cosine}


def greedy(waves, similarity, volume_weight, line_weight, variation, reverse, seed, offset):
    names = waves["wellen_code"].to_list()
    created = waves["created"].to_numpy()
    items = waves["items"].to_numpy().astype(np.int32)
    _, country = np.unique(waves["line"].to_numpy(), return_inverse=True)
    interval = 12 * 3600
    ends = ((created - offset * 3600 + interval - 1) // interval) * interval + offset * 3600
    random = np.random.default_rng(seed)
    # Normalizing volume by a fixed reference allows the strategy to group bulky
    # waves together or to explore smaller variants without using target results.
    volumes = np.log1p(items) / np.log(12000)
    if reverse:
        volumes = -volumes
    noise = random.uniform(-variation, variation, len(names))
    groups = np.full(len(names),-1,np.int32)
    number = 0
    for end in np.unique(ends):
        available = ends == end
        while available.any():
            number += 1
            eligible_indices = np.flatnonzero(available)
            start = eligible_indices[np.argmax(volumes[eligible_indices] + noise[eligible_indices])]
            available[start] = False
            members = [start]
            lines = {country[start]}
            quantity = int(items[start])
            affinity = similarity[start].copy() if similarity is not None else None
            while len(members) < 24:
                mask = available & (items <= 85_000 - quantity)
                if len(lines) >= 7:
                    mask &= np.isin(country, list(lines))
                candidates = np.flatnonzero(mask)
                if not len(candidates):
                    break
                scores = volume_weight * volumes[candidates] + noise[candidates]
                if affinity is not None:
                    scores += affinity[candidates] / len(members)
                if line_weight:
                    scores += line_weight * np.isin(country[candidates], list(lines))
                chosen = candidates[np.argmax(scores)]
                available[chosen] = False
                members.append(chosen)
                quantity += int(items[chosen])
                lines.add(country[chosen])
                if affinity is not None:
                    affinity += similarity[chosen]
            groups[members] = number
    formatted = [datetime.fromtimestamp(int(t), timezone.utc).replace(tzinfo=None).isoformat(sep=" ") for t in ends]
    return list(zip(names, groups, formatted))


def recipes(mode):
    if mode == "volume":
        for offset in (0,):
            for order in (False, True):
                for line_bonus in (0, 0.02, 0.1, 0.35):
                    for variation in (0, 0.012, 0.035):
                        yield {"metric":"none","volume_weight":1.0,"line_weight":line_bonus,
                               "variation":variation,"reverse":order,"seed":7123,"offset":offset}
    else:
        for metric in ("jaccard", "coverage", "cosine"):
            for weight in (0.0, 0.15, 0.5, 1.5, 4.0):
                for line_bonus in (0.0, 0.07, 0.2):
                    for order in (False, True):
                        yield {"metric":metric,"volume_weight":weight,"line_weight":line_bonus,
                               "variation":0.0,"reverse":order,"seed":7123,"offset":0}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("input", type=Path)
    p.add_argument("directory", type=Path)
    p.add_argument("--mode", choices=["volume","geographic"], default="volume")
    args = p.parse_args()
    args.directory.mkdir(parents=True, exist_ok=True)
    waves, affinities = load_attributes(args.input, args.mode=="geographic")
    manifest = []
    duplicate = set()
    for i, recipe in enumerate(recipes(args.mode)):
        metric = recipe["metric"]
        parameters = {k:v for k,v in recipe.items() if k!="metric"}
        rows = greedy(waves, None if metric=="none" else affinities[metric], **parameters)
        signature = tuple(row[1] for row in rows)
        if signature in duplicate:
            continue
        duplicate.add(signature)
        name = f"{args.mode}_{i:03d}.csv"
        path = args.directory / name
        with path.open("w", newline="", encoding="utf-8") as f:
            writer=csv.writer(f, lineterminator="\n")
            writer.writerow(("wellen_code", "group", "group_finish_time"))
            writer.writerows(rows)
        manifest.append({"file": name, "groups": max(int(row[1]) for row in rows), **recipe,
                         "sha256":hashlib.sha256(path.read_bytes()).hexdigest()})
    (args.directory / f"{args.mode}_manifest.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2)+"\n", encoding="utf-8")
    print(f"{args.mode}: generated {len(manifest)} distinct assignments")


if __name__=="__main__":
    main()
