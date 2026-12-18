"""Exercise valid cross-warehouse swaps and reject corrupted serialized results."""

import argparse
import json
import subprocess
import tempfile
from pathlib import Path
from types import SimpleNamespace

import deliver


SOURCE_HEADER = ("wellen_code\tsku_code\tnational_line_type\tcreate_time\tinventory_id\tpackage_goods_type"
                 "\tlocation_nm\tsub_warehouse_id\tarea_id\tmax_shelf_num\tmax_col_num")
TIME = "2026-09-30 01:00:00"


def write_table(path, lines):
    path.write_bytes(("\n".join(lines) + "\n").encode("utf-8"))


def execution(kernel, arguments, valid=True, reason=None):
    result = subprocess.run([str(kernel), *map(str, arguments)], capture_output=True, encoding="utf-8",
                            errors="replace", timeout=45)
    if (result.returncode == 0) != valid:
        raise AssertionError(f"Unexpected exit code {result.returncode}: {result.stdout} {result.stderr}")
    if reason and reason not in result.stderr:
        raise AssertionError(f"Unexpected rejection: {result.stderr}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path)
    parsed = parser.parse_args()
    kernel = deliver.kernel_path(SimpleNamespace(kernel=parsed.kernel, build_cache=deliver.HERE / ".build"))
    with tempfile.TemporaryDirectory(prefix="F1复核 路径-") as temp:
        root = Path(temp)
        source = root / "source.tsv"
        waves = root / "waves.tsv"
        swaps = root / "swaps.tsv"
        group_result = root / "group_result.csv"
        time_result = root / "timecost_result.csv"
        stats = root / "stats.json"
        ids = ["0000000000000000001", "9876543210987654321", "003", "4", "00005", "6"]
        items = [
            ("A", "S", "NL0", "00:10:00.0", ids[0], "2", "AA-0202-11", "X", "001", "5"),
            ("A", "T", "NL0", "00:10:00.0", ids[1], "2", "AA-0205-19", "X", "001", "5"),
            ("A", "S", "NL0", "00:10:00.0", ids[2], "1", "AA-0204-13", "X", "001", "5"),
            ("B", "S", "NL1", "00:20:00.0", ids[3], "2", "BB-0303-12", "Y", "002", "6"),
            ("B", "T", "NL1", "00:20:00.0", ids[4], "2", "BB-0306-14", "Y", "002", "6"),
            ("B", "S", "NL1", "00:20:00.0", ids[5], "1", "BB-0304-12", "Y", "002", "6"),
        ]
        rows = []
        for wave, sku, country, created, inv, kind, location, warehouse, area, shelves in items:
            rows.append("\t".join([wave, sku, country, "2026-09-30 " + created, inv, kind,
                                   location, warehouse, area, shelves, "9"]))
        write_table(source, [SOURCE_HEADER, *rows])
        write_table(waves, ["wellen_code\tgroup\tgroup_finish_time", "A\tG1\t" + TIME, "B\tG2\t" + TIME])
        write_table(swaps, ["inventory_id\tinventory_id_new", ids[0] + "\t" + ids[3], ids[3] + "\t" + ids[0]])
        for mapping, expected in [("-", 258), (swaps, 360)]:
            execution(kernel, ["build", source, waves, mapping, group_result, time_result, stats])
            execution(kernel, ["verify", source, group_result, time_result, stats, waves, mapping])
            record = json.loads(stats.read_text(encoding="utf-8"))
            assert record["total_seconds"] == expected
            assert record["changed_across_warehouse"] == (0 if mapping == "-" else 2)
        saved_group = group_result.read_text(encoding="utf-8").splitlines()
        saved_time = time_result.read_text(encoding="utf-8").splitlines()
        good = [line.split("\t") for line in saved_group[1:]]

        def reject_group(records, reason):
            write_table(group_result, [saved_group[0], *["\t".join(row) for row in records]])
            execution(kernel, ["verify", source, group_result, time_result, stats], False, reason)

        changed = [row.copy() for row in good]
        changed[0][12] = items[0][6]
        reject_group(changed, "New location differs")
        changed = [row.copy() for row in good]
        changed[0][12:14] = [items[0][6], ids[0]]
        reject_group(changed, "not assigned one-to-one")
        reject_group(good[:-1], "result row is missing")
        changed = [row.copy() for row in good]
        for row in changed[3:]:
            row[14] = "2026-09-30 02:00:00"
        reject_group(changed, "spans group completion hours")
        changed = [row.copy() for row in good]
        for row in changed:
            row[14] = "2026-09-30 01:-0:00"
        reject_group(changed, "ASCII digits")
        changed = [row.copy() for row in good]
        for i, target in enumerate([2, 1, 0, 3, 4, 5]):
            changed[i][12:14] = [items[target][6], ids[target]]
        reject_group(changed, "type-1")
        changed = [row.copy() for row in good]
        for i, target in enumerate([1, 0, 2, 3, 4, 5]):
            changed[i][12:14] = [items[target][6], ids[target]]
        reject_group(changed, "across SKUs")
        reject_group([good[1], good[0], *good[2:]], "out of order")
        write_table(group_result, saved_group)
        bad_cost = saved_time[-1].rsplit("\t", 1)[0] + "\t0"
        write_table(time_result, [*saved_time[:-1], bad_cost])
        execution(kernel, ["verify", source, group_result, time_result, stats], False, "positive walking time")
        write_table(time_result, [*saved_time, saved_time[1]])
        execution(kernel, ["verify", source, group_result, time_result, stats], False, "Duplicate or unexpected")
        write_table(time_result, saved_time[:-1])
        execution(kernel, ["verify", source, group_result, time_result, stats], False, "Missing keys")
        write_table(time_result, saved_time)
        execution(kernel, ["verify", source, group_result, time_result, stats])
    print("PASS: identity and cross-warehouse transfer; eleven corrupted artifact variants rejected.")


if __name__ == "__main__":
    main()
