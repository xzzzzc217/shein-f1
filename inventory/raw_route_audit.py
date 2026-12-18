"""Independent NumPy/TSV F1 scorer. Does not load the solver's geometry cache."""
import csv
from datetime import datetime

import numpy as np


def load_wave_schedule(path):
    records, finish_by_group = {}, {}
    with path.open(encoding="utf-8-sig", newline="") as stream:
        for row in csv.DictReader(stream):
            wave, group = row["wellen_code"], row["group"]
            moment = datetime.fromisoformat(row["group_finish_time"])
            if moment.minute or moment.second or moment.microsecond:
                raise ValueError("Group finish is not an exact hour")
            finish = moment.isoformat(sep=" ", timespec="seconds")
            if wave in records or finish_by_group.setdefault(group, finish) != finish:
                raise ValueError("Repeated wave or inconsistent group finish")
            records[wave] = (group, finish)
    groups = sorted(finish_by_group)
    clocks = sorted(set(finish_by_group.values()))
    by_name = {name: i for i, name in enumerate(groups)}
    clock_by_group = np.array([clocks.index(finish_by_group[g]) for g in groups], dtype=np.int32)
    return {w: (by_name[g], t) for w, (g, t) in records.items()}, clocks, clock_by_group


def independent_scores(source, schedule, clocks, clock_by_group, overrides, expected_rows):
    n = expected_rows
    kind = np.empty(n, dtype=np.uint8)
    wave = np.empty(n, dtype=np.int32)
    zone = np.empty(n, dtype=np.int32)
    middle = np.empty(n, dtype=np.int32)
    cell = np.empty(n, dtype=np.int32)
    raw_end = np.empty(n, dtype=np.int32)
    # Exact uniqueness of decimal strings, including distinct leading-zero IDs.
    id_integer = np.empty(n, dtype=np.uint64)
    id_width = np.empty(n, dtype=np.uint8)
    owners = {name: np.empty(n, dtype=np.int32) for name in overrides}
    wave_names = {name: i for i, name in enumerate(sorted(schedule))}
    zone_ids, middle_ids, cell_ids = {}, {}, {}
    observed_waves = set()
    count = 0
    with source.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.reader(stream, delimiter="\t")
        header = next(reader)
        fields = ("wellen_code", "inventory_id", "package_goods_type", "location_nm",
                  "sub_warehouse_id", "area_id", "max_shelf_num")
        wave_i, id_i, pick_i, loc_i, warehouse_i, area_i, end_i = [header.index(k) for k in fields]
        for i, row in enumerate(reader):
            if i >= n:
                raise ValueError("Source exceeds declared row count")
            ident = row[id_i]
            if not (ident.isascii() and ident.isdecimal() and 1 <= len(ident) <= 19):
                raise ValueError("A source inventory ID is not a literal 1-19 digit identifier")
            id_integer[i] = int(ident)
            id_width[i] = len(ident)
            w = row[wave_i]
            observed_waves.add(w)
            wave[i] = wave_names[w]
            pick = row[pick_i]
            if pick not in ("1", "2"):
                raise ValueError("Unexpected pick type")
            kind[i] = 1 if pick == "1" else 2
            _, mid, position = row[loc_i].split("-", 2)
            if not (mid and position):
                raise ValueError("Empty location segment")
            zone[i] = zone_ids.setdefault((row[warehouse_i], row[area_i]), len(zone_ids))
            middle[i] = middle_ids.setdefault(mid, len(middle_ids))
            cell[i] = cell_ids.setdefault(position, len(cell_ids))
            raw_end[i] = int(row[end_i])
            orig_group = schedule[w][0]
            for name, inventory in overrides.items():
                owners[name][i] = inventory.get(ident, orig_group)
            count = i + 1
    if count != n or observed_waves != wave_names.keys():
        raise ValueError("Source row count or wave universe changed")
    order = np.lexsort((id_integer, id_width))
    ids, widths = id_integer[order], id_width[order]
    if np.any((ids[:-1] == ids[1:]) & (widths[:-1] == widths[1:])):
        raise ValueError("Original inventory IDs are not globally unique")
    del order, ids, widths, id_integer, id_width

    mid_lex = np.empty(len(middle_ids), dtype=np.int32)
    cell_lex = np.empty(len(cell_ids), dtype=np.int32)
    aisles = np.full(len(middle_ids), -1, dtype=np.int32)
    shelves = np.full(len(middle_ids), -1, dtype=np.int32)
    columns = np.full(len(cell_ids), -1, dtype=np.int32)
    for rank, raw in enumerate(sorted(middle_ids)):
        index = middle_ids[raw]
        mid_lex[index] = rank
        if len(raw) >= 2 and raw[:2].isascii() and raw[:2].isdigit():
            aisles[index] = int(raw[:2])
        if len(raw) == 4 and raw.isascii() and raw.isdigit():
            shelves[index] = int(raw[2:])
    for rank, raw in enumerate(sorted(cell_ids)):
        index = cell_ids[raw]
        cell_lex[index] = rank
        if len(raw) == 2 and raw.isascii() and raw.isdigit():
            columns[index] = int(raw[1])
    # Include every original type 1 and type 2 row when determining the aisle end.
    stride = 101
    key = zone * stride + aisles[middle] + 1
    aisle_end = np.zeros(len(zone_ids) * stride, dtype=np.int32)
    np.maximum.at(aisle_end, key, raw_end)
    del raw_end

    def score(mask, owner, period=None):
        rows = np.flatnonzero(mask)
        sequence = np.lexsort((cell_lex[cell[rows]], mid_lex[middle[rows]], zone[rows], owner[rows]))
        idx = rows[sequence]
        groups = owner[idx]
        areas = zone[idx]
        a = aisles[middle[idx]]
        shelf = shelves[middle[idx]]
        col = columns[cell[idx]]
        limit = aisle_end[key[idx]]
        starts = np.r_[True, (groups[1:] != groups[:-1]) | (areas[1:] != areas[:-1])]
        lengths = np.zeros(len(idx), dtype=np.int32)
        edge = lengths[1:]
        valid = (shelf[:-1] >= 0) & (shelf[1:] >= 0)
        cross = valid & (a[1:] != a[:-1])
        edge[cross] = (11 * np.abs(a[1:][cross] - a[:-1][cross])
                       + 3 * (limit[:-1][cross] - shelf[:-1][cross] + limit[1:][cross] - shelf[1:][cross]))
        other_shelf = valid & ~cross & (shelf[1:] != shelf[:-1])
        edge[other_shelf] = 3 * np.abs(shelf[1:][other_shelf] - shelf[:-1][other_shelf])
        same_shelf = valid & ~cross & ~other_shelf & (col[1:] >= 0) & (col[:-1] >= 0)
        edge[same_shelf] = 2 * np.abs(col[1:][same_shelf] - col[:-1][same_shelf])
        lengths[starts] = 60
        task_rows = np.flatnonzero(starts)
        costs = np.add.reduceat(lengths.astype(np.int64), task_rows)
        if np.any(costs <= 0):
            raise ValueError("A physical route has nonpositive cost")
        result = {"seconds": int(costs.sum()), "tasks": len(costs)}
        if period is not None:
            labels = period[groups[task_rows]]
            result["periods"] = [{"finish": stamp, "type_2_seconds": int(costs[labels == j].sum()),
                                  "tasks": int((labels == j).sum())} for j, stamp in enumerate(clocks)]
        return result

    fixed = score(kind == 1, wave)
    variable = {name: score(kind == 2, assigned, clock_by_group) for name, assigned in owners.items()}
    return {"source_rows": n, "globally_unique_original_inventory_ids": n, "type_1_rows": int((kind == 1).sum()),
            "type_2_rows": int((kind == 2).sum()), "type_1": fixed, "type_2": variable}
