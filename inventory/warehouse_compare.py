"""Independently verify a same-wave, same-budget cross-subwarehouse counterfactual."""
import argparse
import csv
import json
from pathlib import Path

from raw_route_audit import independent_scores, load_wave_schedule
from run_inventory import digest


def read_map(path):
    with path.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream, delimiter="\t")
        if reader.fieldnames != ["inventory_id", "inventory_id_new"]:
            raise ValueError("Unexpected inventory mapping schema")
        rows = [(r["inventory_id"], r["inventory_id_new"]) for r in reader]
    source = {a for a,b in rows}
    target = {b for a,b in rows}
    if len(source) != len(rows) or source != target or any(a==b for a,b in rows):
        raise ValueError("Sparse inventory mapping did not form a unique closed change set")
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("source", "waves", "unrestricted", "restricted", "output"):
        parser.add_argument("--"+name, type=Path, required=True)
    args = parser.parse_args()
    source_hash, wave_hash = digest(args.source), digest(args.waves)
    cases = {}
    required_ids = set()
    for name, folder in (("unrestricted", args.unrestricted), ("restricted", args.restricted)):
        record = json.loads((folder/"result.json").read_text(encoding="utf-8"))
        mapping = folder/"inventory_moves.tsv"
        if record["source_sha256"] != source_hash or record["wave_assignment_sha256"] != wave_hash or digest(mapping) != record["mapping_sha256"]:
            raise ValueError("Scenario input receipt mismatch")
        restrictions = dict(record["parameters"])
        extra = restrictions.pop("same_warehouse", False)
        if bool(extra) != (name == "restricted"):
            raise ValueError("Counterfactual restrictions disagree with the chosen cases")
        moves = read_map(mapping)
        required_ids.update(a for a,b in moves)
        cases[name] = (mapping, moves, record, restrictions)
    if cases["restricted"][3] != cases["unrestricted"][3]:
        raise ValueError("Resource/search settings differed between the two cases")
    if cases["restricted"][2]["optimizer_source_sha256"] != cases["unrestricted"][2]["optimizer_source_sha256"]:
        raise ValueError("The counterfactual must use the same solver source")
    schedule, clocks, group_clock = load_wave_schedule(args.waves)
    info = {}
    with args.source.open(encoding="utf-8-sig", newline="") as stream:
        rows = csv.reader(stream, delimiter="\t")
        head = next(rows)
        ident, sku, wh, zone, kind, wave = [head.index(k) for k in (
            "inventory_id", "sku_code", "sub_warehouse_id", "area_id", "package_goods_type", "wellen_code")]
        for row in rows:
            key = row[ident]
            if key not in required_ids:
                continue
            if key in info or row[kind] != "2":
                raise ValueError("A changed inventory was duplicated or maps to a fixed type-1 visit")
            group, finish = schedule[row[wave]]
            info[key] = (row[sku], row[wh], row[zone], finish, group)
    if required_ids != info.keys():
        raise ValueError("Some changed IDs were not located in the original input")
    overrides = {name: {b:info[a][4] for a,b in moves} for name,(path,moves,record,_) in cases.items()}
    raw = independent_scores(args.source, schedule, clocks, group_clock, overrides, cases["unrestricted"][2]["rows"])
    measured = {}
    for name, (path, moves, record, _) in cases.items():
        crosses = 0
        zones = 0
        by_finish = {clock:0 for clock in clocks}
        for a,b in moves:
            s1,w1,z1,t1,_ = info[a]
            s2,w2,z2,t2,_ = info[b]
            if s1 != s2 or t1 != t2:
                raise ValueError("Original raw rows expose a cross-SKU or cross-time move")
            crosses += w1 != w2
            zones += (w1,z1) != (w2,z2)
            by_finish[t1] += w1 != w2
        if name == "restricted" and crosses:
            raise ValueError("A restricted move changed subwarehouse in the original raw data")
        evaluated = raw["type_2"][name]
        total = raw["type_1"]["seconds"] + evaluated["seconds"]
        if total != record["total_seconds"] or len(moves) != record["moved_rows"]:
            raise ValueError("Independent raw-geometry score or movement count disagreed")
        measured[name] = {
            "total_seconds": total, "type_2_seconds": evaluated["seconds"],
            "moved_rows": len(moves), "cross_subwarehouse_rows": crosses, "cross_subwarehouse_or_area_rows": zones,
            "cross_subwarehouse_rows_by_finish": by_finish, "mapping_sha256": record["mapping_sha256"],
            "periods":evaluated["periods"],
        }
    opening = measured["unrestricted"]
    cost = measured["restricted"]["total_seconds"] - opening["total_seconds"]
    compares = {
        "source_sha256":source_hash, "wave_sha256":wave_hash,
        "same_solver_source_sha256":cases["unrestricted"][2]["optimizer_source_sha256"],
        "identical_search_parameters":cases["unrestricted"][3], "verified_against_original_sub_warehouse_id":True,
        "unchanged_type1_seconds":raw["type_1"]["seconds"], "cases":measured, "walking_seconds_difference":cost,
        "independent_raw_audit":{key: raw[key] for key in ("source_rows","globally_unique_original_inventory_ids",
                                                           "type_1_rows","type_2_rows","type_1")},
        "break_even_seconds_per_cross_subwarehouse_changed_row":(
            cost/opening["cross_subwarehouse_rows"] if opening["cross_subwarehouse_rows"] else None),
        "interpretation":"Two actual feasible allocations on this exact schedule; assumes a uniform additive cost per changed row crossing sub_warehouse_id.",
    }
    args.output.parent.mkdir(parents=True,exist_ok=True)
    args.output.write_text(json.dumps(compares,indent=2)+"\n",encoding="utf-8")
    print(json.dumps(compares,indent=2))


if __name__ == "__main__":
    main()
