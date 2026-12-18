"""Attribute all type-2 seconds to the five terms in the organizer's walking formula."""
import argparse
import gzip
import hashlib
import json
import os
from datetime import timedelta
from pathlib import Path

os.environ.setdefault("POLARS_MAX_THREADS", "2")
import polars as pl


def fingerprint(path):
    opener = gzip.open if path.suffix == ".gz" else open
    with opener(path, "rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def schedules(raw, wave_file):
    rows = raw.group_by("wellen_code").agg(
        pl.col("create_time").first().str.to_datetime().alias("created"),
        pl.col("national_line_type").first().alias("line"),
        (pl.col("package_goods_type") == "2").sum().alias("pieces"),
    ).sort("created", "wellen_code").collect()
    group, count, pieces, period, countries = 0, 0, 0, None, set()
    hourly = []
    for wave, created, line, quantity in rows.iter_rows():
        finish = created.replace(minute=0, second=0, microsecond=0)
        if finish < created:
            finish += timedelta(hours=1)
        if (finish != period or count == 24 or pieces + quantity > 85_000
                or (line not in countries and len(countries) == 7)):
            group += 1
            count, pieces, period, countries = 0, 0, finish, set()
        hourly.append((wave, group))
        countries.add(line)
        count += 1
        pieces += quantity
    hourly = pl.DataFrame(hourly, schema=["wellen_code", "hourly"], orient="row")
    chosen = pl.read_csv(wave_file, schema_overrides={"wellen_code": pl.String, "group": pl.String})
    return hourly.join(chosen.select("wellen_code", "group"), on="wellen_code", validate="1:1")


def walking_terms(rows, group):
    ordered = rows.sort(group, "sub_warehouse_id", "area_id", "mid", "cell")
    same_task = pl.all_horizontal(*(pl.col(k) == pl.col(k).shift(1)
                                    for k in [group, "sub_warehouse_id", "area_id"])).fill_null(False)
    aisle, rack, col, end = (pl.col(k) for k in ("aisle", "rack", "column", "end"))
    adjacent = same_task & rack.is_not_null() & rack.shift(1).is_not_null()
    cross = adjacent & (aisle != aisle.shift(1))
    same_aisle = adjacent & (aisle == aisle.shift(1))
    same_rack = same_aisle & (rack == rack.shift(1)) & col.is_not_null() & col.shift(1).is_not_null()

    def seconds(test, amount):
        return pl.when(test).then(amount).otherwise(0).cast(pl.Int64).sum()

    result = ordered.select(
        (~same_task).sum().alias("tasks"),
        cross.fill_null(False).sum().alias("crossings"),
        seconds(~same_task, 60).alias("entry"),
        seconds(cross, 11 * (aisle - aisle.shift(1)).abs()).alias("across_aisles"),
        seconds(cross, 3 * ((end - rack) + (end - rack).shift(1))).alias("aisle_ends"),
        seconds(same_aisle & (rack != rack.shift(1)), 3 * (rack - rack.shift(1)).abs()).alias("shelf"),
        seconds(same_rack, 2 * (col - col.shift(1)).abs()).alias("column"),
    ).row(0, named=True)
    terms = ("entry", "across_aisles", "aisle_ends", "shelf", "column")
    return {**result, "type2_seconds": sum(result[key] for key in terms)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("data", "waves", "moves", "out"):
        parser.add_argument("--" + key, type=Path, required=True)
    args = parser.parse_args()
    raw = pl.scan_csv(args.data, separator="\t", infer_schema=False)
    plans = schedules(raw, args.waves)
    geo = ["sub_warehouse_id", "area_id", "mid", "cell", "aisle", "rack", "column", "end"]
    mid, cell = pl.col("mid"), pl.col("cell")
    stocks = (raw.with_columns(pl.col("location_nm").str.split_exact("-", 2).alias("parts"))
              .with_columns(pl.col("parts").struct.field("field_1").alias("mid"),
                            pl.col("parts").struct.field("field_2").alias("cell"))
              .with_columns(mid.str.slice(0, 2).alias("aisle_key"),
                            mid.str.extract(r"^([0-9]{2})", 1).cast(pl.Int32).alias("aisle"),
                            mid.str.extract(r"^[0-9]{2}([0-9]{2})$", 1).cast(pl.Int32).alias("rack"),
                            cell.str.extract(r"^[0-9]([0-9])$", 1).cast(pl.Int32).alias("column"))
              .with_columns(pl.col("max_shelf_num").cast(pl.Int32).max().over("area_id", "aisle_key").alias("end"))
              .filter(pl.col("package_goods_type") == "2")
              .select("inventory_id", "wellen_code", *geo).collect())
    initial = stocks.join(plans, on="wellen_code", validate="m:1")
    baseline = walking_terms(initial, "hourly")
    group_only = walking_terms(initial, "group")
    moves = pl.read_csv(args.moves, separator="\t", infer_schema=False)
    unchanged = initial.join(moves, on="inventory_id", how="anti").select("group", *geo)
    moved = (initial.select("inventory_id", "group").join(moves, on="inventory_id", validate="1:1")
             .join(stocks.select("inventory_id", *geo), left_on="inventory_id_new", right_on="inventory_id", validate="1:1")
             .select("group", *geo))
    final = pl.concat([unchanged, moved])
    if final.height != initial.height or moved.height != moves.height:
        raise ValueError("New stock locations do not cover the original type-2 rows")
    result = {"source_sha256": fingerprint(args.data), "waves_sha256": fingerprint(args.waves),
              "mapping_sha256": fingerprint(args.moves), "hourly": baseline,
              "group_only": group_only, "final": walking_terms(final, "group")}
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result))


if __name__ == "__main__":
    main()
