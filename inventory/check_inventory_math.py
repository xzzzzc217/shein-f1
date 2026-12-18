"""Exhaust small synthetic F1 instances to verify route deltas, closed moves and the interval lower bound."""
import argparse
import csv
import itertools
import json
import random
import subprocess
from collections import Counter, defaultdict
from pathlib import Path

from run_inventory import compile_solver


ROOT = Path(__file__).resolve().parent
FIXTURES = ROOT / "private" / "synthetic_checks"
HEADER = ("wellen_code", "sku_code", "national_line_type", "create_time", "inventory_id",
          "package_goods_type", "location_nm", "sub_warehouse_id", "area_id", "max_shelf_num", "max_col_num")


def distance(a, b):
    m1, c1 = a
    m2, c2 = b
    if not (len(m1) == len(m2) == 4 and m1.isdigit() and m2.isdigit()):
        return 0
    aisle1, aisle2 = int(m1[:2]), int(m2[:2])
    shelf1, shelf2 = int(m1[2:]), int(m2[2:])
    if aisle1 != aisle2:
        return 11 * abs(aisle2 - aisle1) + 3 * ((24 - shelf1) + (24 - shelf2))
    if shelf1 != shelf2:
        return 3 * abs(shelf2 - shelf1)
    if len(c1) == len(c2) == 2 and c1.isdigit() and c2.isdigit():
        return 2 * abs(int(c2[-1]) - int(c1[-1]))
    return 0


def path_cost(chosen):
    if not chosen:
        return 0
    ordered = sorted(set(chosen))
    return 60 + sum(distance(a, b) for a, b in zip(ordered, ordered[1:]))


def calculate(stocks, owners):
    tasks = defaultdict(list)
    for (sku, original, zone, point), group in zip(stocks, owners):
        tasks[group, zone].append(point)
    return sum(path_cost(points) for points in tasks.values())


def exact_optimum(stocks):
    blocks = defaultdict(list)
    for i, (sku, group, zone, point) in enumerate(stocks):
        blocks[sku].append(i)
    choices = []
    for indices in blocks.values():
        groups = [stocks[i][1] for i in indices]
        choices.append(sorted(set(itertools.permutations(groups))))
    minimum = None
    original = [row[1] for row in stocks]
    for allocation in itertools.product(*choices):
        groups = original.copy()
        for indices, sampled in zip(blocks.values(), allocation):
            for i, g in zip(indices, sampled):
                groups[i] = g
        cost = calculate(stocks, groups)
        minimum = cost if minimum is None else min(minimum, cost)
    return minimum


def relaxed_optimum(stocks):
    blocks = defaultdict(list)
    possible, intervals = defaultdict(set), defaultdict(list)
    for sku, group, zone, point in stocks:
        blocks[sku].append((group, zone, point))
    for rows in blocks.values():
        n = len(rows)
        ordered = sorted((zone, point) for g, zone, point in rows)
        for group, quota in Counter(g for g, zone, point in rows).items():
            for zone, point in ordered:
                possible[group, zone].add(point)
            for k in range(quota):
                first_zone, first = ordered[k]
                last_zone, last = ordered[k + n - quota]
                if first_zone == last_zone:
                    intervals[group, first_zone].append((first, last))
    lower = 0
    for task, opts in possible.items():
        if not intervals[task]:
            continue
        ordered = sorted(opts)
        best = None
        for mask in range(1 << len(ordered)):
            selected = [p for i, p in enumerate(ordered) if mask & (1 << i)]
            if all(any(a <= p <= b for p in selected) for a, b in intervals[task]):
                seconds = path_cost(selected)
                best = seconds if best is None else min(best, seconds)
        lower += best
    return lower


def fixture(seed):
    rng = random.Random(seed)
    points = [(m, c) for m in ("0101", "0111", "0214", "02A1", "0307") for c in ("05", "79", "A7")]
    stocks = [(0, 0, 0, ("0101", "05")), (0, 1, 0, ("02A1", "A7")),
              (1, 0, 0, ("0307", "79")), (1, 2, 1, ("0111", "79"))]
    for sku, n in ((2, 3), (3, 3), (4, 4)):
        for _ in range(n):
            stocks.append((sku, rng.randrange(3), rng.randrange(2), rng.choice(points)))
    return stocks


def check_one(binary, seed):
    stocks = fixture(seed)
    folder = FIXTURES / str(seed)
    folder.mkdir(parents=True, exist_ok=True)
    source, waves, result_dir = folder / "batch_data.csv", folder / "waves.csv", folder / "complete"
    with source.open("w", encoding="utf-8", newline="") as file:
        writer = csv.writer(file, delimiter="\t", lineterminator="\n")
        writer.writerow(HEADER)
        for i, (sku, group, zone, point) in enumerate(stocks):
            mid, cell = point
            writer.writerow([f"wave{group}", sku, "line", "2026-09-30 01:05:00", f"{i+1:019d}", 2,
                             f"TEST-{mid}-{cell}", "WH", zone, 24, 9])
    with waves.open("w", encoding="utf-8", newline="") as file:
        writer = csv.writer(file, lineterminator="\n")
        writer.writerow(["wellen_code", "group", "group_finish_time"])
        writer.writerows((f"wave{i}", f"G{i}", "2026-09-30 12:00:00") for i in range(3))
    subprocess.run([str(binary), str(source), str(waves), str(result_dir), "12", "24", str(seed), "-", "-", "advanced"],
                   capture_output=True, text=True, check=True)
    outcome = json.loads((result_dir / "optimizer_result.json").read_text(encoding="utf-8"))
    original = [row[1] for row in stocks]
    owners = original.copy()
    with (result_dir / "inventory_moves.tsv").open(encoding="utf-8", newline="") as file:
        changes = list(csv.DictReader(file, delimiter="\t"))
    identifiers = {f"{i+1:019d}": i for i in range(len(stocks))}
    used, delivered = set(), set()
    for row in changes:
        p = identifiers[row["inventory_id"]]
        q = identifiers[row["inventory_id_new"]]
        assert p not in used and q not in delivered and stocks[p][0] == stocks[q][0]
        used.add(p)
        delivered.add(q)
        owners[q] = original[p]
    assert used == delivered
    feasible = calculate(stocks, owners)
    true_minimum = exact_optimum(stocks)
    independent_floor = relaxed_optimum(stocks)
    recorded_floor = outcome["fixed_schedule_inventory_lower_bound"]["type_2_seconds"]
    assert outcome["total_seconds"] == feasible and recorded_floor == independent_floor <= true_minimum <= feasible
    return {"seed": seed, "brute_force_optimum": true_minimum, "verified_solution": feasible,
            "brute_force_interval_relaxation": independent_floor}


def check_identity_restoration(binary):
    folder = FIXTURES / "restore-original-ids"
    folder.mkdir(parents=True, exist_ok=True)
    source, waves, warm = folder/"batch_data.csv", folder/"waves.csv", folder/"warm.tsv"
    with source.open("w", encoding="utf-8", newline="") as file:
        writer = csv.writer(file, delimiter="\t", lineterminator="\n")
        writer.writerow(HEADER)
        for i in range(4):
            writer.writerow([f"wave{i//2}", "sku", "line", "2026-09-30 01:05:00", f"{i+1:019d}", 2,
                             "TEST-0101-05" if i%2==0 else "TEST-0212-19", "WH", "Z", 24, 9])
    waves.write_text("wellen_code,group,group_finish_time\nwave0,0,2026-09-30 12:00:00\nwave1,1,2026-09-30 12:00:00\n",
                     encoding="utf-8")
    warm.write_text("inventory_id\tinventory_id_new\n" +
                    "".join(f"{i+1:019d}\t{(i+2)%4+1:019d}\n" for i in range(4)), encoding="utf-8")
    output=folder/"output"
    subprocess.run([str(binary), str(source), str(waves), str(output), "0", "16", "27",
                    str(warm), "-", "advanced", "tidy=3"], capture_output=True, text=True, check=True)
    record=json.loads((output/"ownership.json").read_text(encoding="utf-8"))
    assert record["type2_seconds_before"] == record["type2_seconds_after"]
    assert record["moved_before"] == 4 and record["moved_after"] == 0
    assert (output/"inventory_moves.tsv").read_bytes() == b"inventory_id\tinventory_id_new\n"
    return record


def check_reciprocal_cycles(binary):
    folder = FIXTURES / "reciprocal-cycle-maximum"
    folder.mkdir(parents=True, exist_ok=True)
    source, waves, warm = folder/"batch_data.csv", folder/"waves.csv", folder/"warm.tsv"
    groups = [0, 0, 1, 1, 2, 2]
    target = [2, 5, 0, 4, 1, 3]
    with source.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream, delimiter="\t", lineterminator="\n")
        writer.writerow(HEADER)
        for i,group in enumerate(groups):
            writer.writerow([f"wave{group}", "sku", "line", "2026-09-30 01:05:00", f"{i+1:019d}", 2,
                             f"TEST-0{1+i%3}12-1{i}", "WH", "Z", 24, 9])
    with waves.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["wellen_code", "group", "group_finish_time"])
        writer.writerows((f"wave{g}", g, "2026-09-30 12:00:00") for g in range(3))
    warm.write_text("inventory_id\tinventory_id_new\n" +
                    "".join(f"{i+1:019d}\t{t+1:019d}\n" for i,t in enumerate(target)), encoding="utf-8")
    output = folder / "output"
    subprocess.run([str(binary), str(source), str(waves), str(output), "0", "16", "27",
                    str(warm), "-", "advanced", "short-cycles"], capture_output=True, text=True, check=True)
    result = json.loads((output/"cycle_structure.json").read_text(encoding="utf-8"))
    assert result["before"] == {"2":1, "4":1} and result["after"] == {"2":3}
    assert result["moved_rows"] == 6 and result["maximum_reciprocal_pairs"] == 3
    if "max_cycle_length_lower_bound_at_max_pairs" in result:
        assert result["max_cycle_length_lower_bound_at_max_pairs"] == result["observed_max_cycle_length"] == 2
        assert result["minimum_possible_max_cycle_length_certified"]
    old_owner = {}
    for i,t in enumerate(target):
        old_owner[t] = groups[i]
    with (output/"inventory_moves.tsv").open(encoding="utf-8", newline="") as stream:
        recorded = {int(row["inventory_id_new"])-1:groups[int(row["inventory_id"])-1]
                    for row in csv.DictReader(stream,delimiter="\t")}
    assert recorded == old_owner
    return result


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ownership", action="store_true")
    parser.add_argument("--cycles", action="store_true")
    options=parser.parse_args()
    executable, source_hash = compile_solver()
    rows = [check_one(executable, seed) for seed in range(11, 25)]
    result = {"source_sha256": source_hash, "fixtures": rows, "passed": True,
              "solution_equal_to_optimum": sum(r["brute_force_optimum"] == r["verified_solution"] for r in rows)}
    if options.ownership:
        result["original_id_restoration"] = check_identity_restoration(executable)
    if options.cycles:
        result["reciprocal_cycle_maximum"] = check_reciprocal_cycles(executable)
    (FIXTURES / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(f"Verified {len(rows)} exhaustive small-instance lower bounds and feasible mappings; "
          f"hit the exact feasible optimum in {result['solution_equal_to_optimum']}.")
