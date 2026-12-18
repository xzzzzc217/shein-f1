"""Compare native certificate subproblems to independent exhaustive enumeration."""
import csv
import itertools
import json
import random
import struct
import subprocess
from collections import Counter, defaultdict
from pathlib import Path

from check_inventory_math import FIXTURES, check_one, exact_optimum, fixture, path_cost
from run_inventory import ROOT, compile_solver


def brute_dual(stocks, randomizer):
    by_sku = defaultdict(list)
    possible, intervals = defaultdict(set), defaultdict(list)
    rewards = Counter()
    transport = 0
    saved_prices = []
    for sku, group, zone, point in stocks:
        by_sku[sku].append((group, zone, point))
    for rows in by_sku.values():
        counts = Counter(g for g, zone, point in rows)
        supply = Counter((zone, point) for g, zone, point in rows)
        ordered = sorted(supply.elements())
        cost = {}
        for group in sorted(counts):
            quota = counts[group]
            for zone, point in sorted(supply):
                possible[group, zone].add(point)
                if len(counts) > 1 and len(supply) > 1:
                    price = randomizer()
                    saved_prices.append(price)
                    cost[group, zone, point] = price
                    rewards[group, zone, point] += min(quota, supply[zone, point]) * price
            for i in range(quota):
                (za, a), (zb, b) = ordered[i], ordered[i + len(rows) - quota]
                if za == zb:
                    intervals[group, za].append((a, b))
        if cost:
            assignments = set(itertools.permutations([g for g, zone, point in rows]))
            transport += min(sum(cost[g, zone, point] for g, (ignored, zone, point) in zip(perm, rows))
                             for perm in assignments)
    route = 0
    for (g, zone), opts in possible.items():
        ordered = sorted(opts)
        best = None
        for mask in range(1 << len(ordered)):
            selected = [p for i, p in enumerate(ordered) if mask & (1 << i)]
            if all(any(a <= p <= b for p in selected) for a, b in intervals[g, zone]):
                value = 16 * path_cost(selected) - sum(rewards[g, zone, p] for p in selected)
                best = value if best is None else min(best, value)
        route += best
    return saved_prices, route, transport


def main():
    solver, _ = compile_solver()
    binary, source_hash = compile_solver("dual_certificate.cpp", ("inventory_swap.cpp",))
    outputs = ROOT / "private" / "dual_checks"
    outputs.mkdir(parents=True, exist_ok=True)
    verified = []
    for seed in range(11, 25):
        generated = check_one(solver, seed)
        folder = FIXTURES / str(seed)
        stocks = fixture(seed)
        optimum = exact_optimum(stocks)
        for trial in (0, 1, 2):
            rng = random.Random(6001 + seed * 31 + trial)
            arbitrary = (lambda: 0) if trial == 0 else (lambda: rng.randrange(1, 6000) if rng.random() < 0.85 else 0)
            prices, route, transport = brute_dual(stocks, arbitrary)
            out = outputs / f"{seed}-{trial}"
            out.mkdir(exist_ok=True)
            file = out / "arbitrary_prices.bin"
            file.write_bytes(b"F1DUAL01" + struct.pack("<Q", len(prices)) + struct.pack(f"<{len(prices)}i", *prices))
            subprocess.run([str(binary), str(folder / "batch_data.csv"), str(folder / "waves.csv"),
                            str(folder / "complete/inventory_moves.tsv"), str(out), "1", "-", str(file), "110"],
                           check=True, capture_output=True, text=True)
            native = json.loads((out / "dual_result.json").read_text(encoding="utf-8"))
            assert native["route_subproblem_scaled"] == route and native["transport_subproblem_scaled"] == transport
            assert native["lower_bound_type_2_scaled"] == route + transport <= 16 * optimum
            assert native["lower_bound_total_seconds"] == -(-(route + transport) // 16) <= optimum
            if trial == 0:
                assert native["lower_bound_total_seconds"] == generated["brute_force_interval_relaxation"]
            verified.append({"seed": seed, "arbitrary_prices_trial": trial, "route_scaled": route,
                             "transport_scaled": transport, "dual_scaled": route + transport,
                             "true_optimum_seconds": optimum})
    record = {"passed": True, "independent_exhaustive_price_checks": len(verified),
              "synthetic_instances": 14, "combined_source_hash": source_hash, "checks": verified}
    (outputs / "results.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    print(f"Verified {len(verified)} fixed-price two-subproblem optima by exhaustive enumeration across 14 fixtures.")


if __name__ == "__main__":
    main()
