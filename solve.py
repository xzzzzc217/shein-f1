"""Recompute wave groups and stock assignments from a user-provided TSV."""
import argparse
import csv
import json
import os
from datetime import datetime, timezone
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT / "waves"))
sys.path.insert(0, str(ROOT / "inventory"))

from run_inventory import compile_solver


def run(*command, cwd=None):
    subprocess.run([str(arg) for arg in command], cwd=cwd, check=True)


def make_seeds(source, work, pair_solver):
    import numpy as np
    from advanced_seeds import load_kernels
    from balanced_centers import cluster
    from construct_seeds import load_attributes, greedy
    from threadpoolctl import threadpool_limits

    matrix = work / "pair-matrix"
    run(pair_solver, source, matrix, 4, cwd=work)
    with threadpool_limits(limits=1):
        waves, _ = load_attributes(source, False)
        names = waves["wellen_code"].to_list()
        qty = waves["items"].to_numpy().astype(np.int32)
        lines = np.unique(waves["line"].to_numpy(), return_inverse=True)[1].astype(np.int32)
        ends = ((waves["created"].to_numpy() + 43199) // 43200) * 43200
        clocks = sorted(set(ends))
        timestamps = [datetime.fromtimestamp(int(t), timezone.utc).strftime("%Y-%m-%d %H:%M:%S") for t in ends]
        with (matrix / "waves.tsv").open(encoding="utf-8", newline="") as f:
            index = list(csv.DictReader(f, delimiter="\t"))
        if names != [r["wellen_code"] for r in index] or timestamps != [r["finish"] for r in index]:
            raise ValueError("Pair matrix wave order differs from input")
        solo = np.asarray([int(r["individual_type2_seconds"]) for r in index], dtype=np.float64)
        scores = np.fromfile(matrix / "pair_saved_seconds.i32", dtype="<i4").reshape(len(names), len(names))
        normalized = np.zeros(scores.shape, dtype=np.float64)
        np.divide(2.0 * scores, solo[:, None] + solo[None, :], out=normalized, where=ends[:, None] == ends[None, :])
        exact = np.clip(normalized, -1, 1).astype(np.float32)
        kernels = load_kernels(source, work / "features.npz", waves)
        for label, mix in (("center", 0.0), ("route", 0.25)):
            groups = np.full(len(names), -1, dtype=np.int32)
            offset = 1
            recipes = [("sku_heavy", .50, 71, .20, .12), ("sku_mix", .78, 933, .35, .28)]
            for number, clock in enumerate(clocks):
                key, physical, seed, volume, country = recipes[number % len(recipes)]
                ids = np.flatnonzero(ends == clock)
                ix = np.ix_(ids, ids)
                kernel = kernels[key][ix] + np.float32(mix * physical) * (exact[ix] - kernels["physical"][ix])
                local, _ = cluster(kernel, qty[ids], lines[ids], seed, volume, country, 1)
                if local is None:
                    break
                groups[ids] = local + offset
                offset += int(local.max()) + 1
            if (groups < 1).any():
                rows = greedy(waves, kernels["physical"], .20, .12, 0, False, 71, 0)
            else:
                rows = zip(names, groups, timestamps)
            with (work / (label + ".csv")).open("w", encoding="utf-8", newline="") as f:
                writer = csv.writer(f, lineterminator="\n")
                writer.writerow(["wellen_code", "group", "group_finish_time"])
                writer.writerows(rows)
    return clocks


def select_periods(parents, output):
    sys.path.insert(0, str(ROOT / "waves/review"))
    from compose_waves import write
    write(parents, output)
    return output


def solve(source, work, passes):
    import run_inventory
    build = work / "native-src"
    build.mkdir()
    for name in ("inventory_swap.cpp", "project_markets.cpp", "project_guarantees.cpp", "build_windows.cmd"):
        shutil.copyfile(ROOT / "inventory" / name, build / name)
    for name in ("optimize_waves.cpp",):
        shutil.copyfile(ROOT / "waves" / name, build / name)
    shutil.copyfile(ROOT / "waves/optimize_waves.cpp", build / "wave_engine.inc")
    shutil.copyfile(ROOT / "waves/pair_savings25/pair_savings.cpp", build / "pair_savings.cpp")
    for name in ("projected_groups.cpp", "price_columns.hpp", "exchange_cycles.hpp", "exact_small_clocks.cpp"):
        shutil.copyfile(ROOT / "waves/review" / name, build / name)
    run_inventory.ROOT = build
    wave, _ = compile_solver("optimize_waves.cpp")
    pair, _ = compile_solver("pair_savings.cpp", ("optimize_waves.cpp",))
    projection, _ = compile_solver("projected_groups.cpp", ("price_columns.hpp", "exchange_cycles.hpp"))
    stable, _ = compile_solver("project_markets.cpp", ("inventory_swap.cpp",))
    forced, _ = compile_solver("project_guarantees.cpp", ("inventory_swap.cpp",))
    clocks = make_seeds(source, work, pair)
    masks = work / "masks"
    identity = work / "identity.tsv"
    identity.write_bytes(b"inventory_id\tinventory_id_new\n")

    def improve(engine, tag, start, rounds, *extra):
        target = work / tag
        run(engine, source, start, target, 1, rounds, 1, 4819 if engine == wave else 88401,
            1500, 1, "--lock-finish", *extra, cwd=work)
        return target / "assignment.csv"

    # Independent center and route-savings starts, followed by exact route descent.
    parents = []
    for name in ("center", "route"):
        seed = improve(wave, name + "-screen", work / (name + ".csv"), 16)
        parents.append(improve(wave, name + "-deep", seed, 48))
    first = select_periods([parents[1 if i % 2 == 0 else 0] for i in range(len(clocks))], work / "initial.csv")
    run(stable, source, first, masks, 0, cwd=work)
    run(forced, source, first, masks, 3, cwd=work)

    def project(tag, start, rounds, mask, zones=False):
        extra = ["--inventory-map", identity, "--market-retention", masks / (mask + ".tsv")]
        if zones:
            extra += ["--forced-zones", masks / "forced_zones.tsv"]
        return improve(projection, tag, start, rounds, *extra)

    stable12 = project("stable12", first, 12, "retain_0")
    stable10 = project("stable10", stable12, 10, "retain_0")
    shelf = project("shelf15", stable10, 15, "forced_shelf", True)
    area = project("area24", first, 24, "forced_cells", True)
    combined = select_periods([shelf if i % 2 == 0 else area for i in range(len(clocks))], work / "combined.csv")
    nearby = project("nearby3", combined, 10, "rack_3", True)
    rack = select_periods([nearby if i % 2 == 0 else area for i in range(len(clocks))], work / "rack.csv")
    final = rack
    # The bounded small-wave partition method was developed for two adjacent half-day pools.
    if len(clocks) == 2 and clocks[1] - clocks[0] == 43200:
        subset, _ = compile_solver("exact_small_clocks.cpp", ("wave_engine.inc",))
        score_folder = work / "score-input"; score_folder.mkdir()
        shutil.copyfile(rack, score_folder / "assignment.csv")
        score_table = work / "rack-cost.csv"
        run(wave, "--score-dir", source, score_folder, score_table, cwd=work)
        with score_table.open(encoding="utf-8", newline="") as f:
            score = int(next(csv.DictReader(f))["seconds"])
        with rack.open(encoding="utf-8", newline="") as f:
            count = sum(1 for _ in csv.DictReader(f))
        if count >= 13:
            run(subset, source, rack, identity, score, work / "small", 13, cwd=work)
            final = work / "small/plans/fixed_13_18.csv"
    return final


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--waves", type=Path, help="Optional feasible group schedule to bypass grouping")
    parser.add_argument("--passes", type=int, default=56)
    parser.add_argument("--same-warehouse", action="store_true")
    args = parser.parse_args()
    source = args.data.resolve(strict=True)
    work = args.out.resolve(); work.mkdir(parents=True, exist_ok=False)
    local_source = work / "source.tsv"
    try: os.link(source, local_source)
    except OSError: shutil.copyfile(source, local_source)
    schedule = args.waves.resolve(strict=True) if args.waves else solve(local_source, work, args.passes)
    with schedule.open(encoding="utf-8-sig", newline="") as f:
        periods = sorted({r["group_finish_time"] for r in csv.DictReader(f)})
    seeds = [8041 if index % 2 == 0 else 8245 for index in range(len(periods))]
    plateaus = [35 if index % 2 == 0 else 12 for index in range(len(periods))]
    stock = work / "stock"
    extra = ["--same-warehouse"] if args.same_warehouse else []
    run(sys.executable, ROOT / "inventory/run_inventory.py", "--source", local_source, "--waves", schedule,
        "--output", stock, "--passes", args.passes, "--partners", 40, "--seed", 7503, "--mode", "periodic-deep",
        "--period-seeds", *seeds, "--period-plateaus", *plateaus, "--tidy-passes", 4, "--short-cycles", "--no-cache", *extra)
    receipt = json.loads((stock / "result.json").read_text(encoding="utf-8"))
    run(sys.executable, ROOT / "delivery/deliver.py", "export", "--source", local_source, "--waves", schedule,
        "--swaps", stock / "inventory_moves.tsv", "--expected-seconds", receipt["total_seconds"], "--out-root", work / "exports")


if __name__ == "__main__":
    main()
