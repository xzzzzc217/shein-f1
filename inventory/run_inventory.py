"""Compile and run the deterministic, local F1 stock-reassignment solver."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import time


ROOT = Path(__file__).resolve().parent


def digest(path):
    check = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(4 * 1024 * 1024), b""):
            check.update(block)
    return check.hexdigest()


@contextmanager
def exclusive_build(directory):
    # Parallel calls for two wave plans may need the same executable. An OS file
    # lock also releases correctly if a compiler worker is interrupted.
    with (directory / "compile.lock").open("a+b") as lock:
        if os.name == "nt":
            import msvcrt
            if lock.tell() == 0:
                lock.write(b"\0")
                lock.flush()
            deadline = time.monotonic() + 300
            while True:
                lock.seek(0)
                try:
                    msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
                    break
                except OSError:
                    if time.monotonic() >= deadline:
                        raise TimeoutError("Timed out waiting for a concurrent C++ build")
                    time.sleep(0.2)
            try:
                yield
            finally:
                lock.seek(0)
                msvcrt.locking(lock.fileno(), msvcrt.LK_UNLCK, 1)
        else:
            import fcntl
            fcntl.flock(lock, fcntl.LOCK_EX)
            try:
                yield
            finally:
                fcntl.flock(lock, fcntl.LOCK_UN)


def compile_solver(filename="inventory_swap.cpp", dependencies=()):
    original = ROOT / filename
    originals = [original, *(ROOT / name for name in dependencies)]
    hashes = [digest(item) for item in originals]
    source_hash = hashes[0] if len(hashes) == 1 else hashlib.sha256(":".join(hashes).encode("ascii")).hexdigest()
    build = ROOT / "build" / source_hash[:20]
    build.mkdir(parents=True, exist_ok=True)
    with exclusive_build(build):
        return compile_locked(filename, originals, hashes, source_hash, build)


def compile_locked(filename, originals, hashes, source_hash, build):
    original = originals[0]
    source = build / filename
    binary = build / (original.stem + (".exe" if os.name == "nt" else ""))
    receipt = build / "source.sha256"
    if binary.is_file() and receipt.is_file() and receipt.read_text().strip() == source_hash:
        return binary, source_hash
    for item, expected in zip(originals, hashes):
        target = build / item.name
        shutil.copyfile(item, target)
        if digest(target) != expected:
            raise RuntimeError("Solver source changed during build initialization. Retry with a stable source file.")

    compiler = next((found for name in ("g++", "clang++") if (found := shutil.which(name))), None)
    if compiler:
        subprocess.run([compiler, "-std=c++20", "-O3", "-DNDEBUG", str(source), "-o", str(binary)],
                       cwd=build, check=True)
    elif os.name == "nt":
        locator = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
        output = subprocess.check_output(
            [str(locator), "-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
             "-property", "installationPath"], text=True,
        ).strip()
        if not output:
            raise RuntimeError("Install a C++20 compiler or Visual Studio C++ Build Tools.")
        setup = Path(output) / "Common7/Tools/VsDevCmd.bat"
        env = os.environ.copy()
        env.update(INVENTORY_VS_SETUP=str(setup), INVENTORY_SOURCE=str(source), INVENTORY_BINARY=str(binary),
                   INVENTORY_OBJECT=str(build / "inventory_swap.obj"), VSCMD_SKIP_SENDTELEMETRY="1")
        subprocess.run([os.environ.get("COMSPEC", "cmd.exe"), "/d", "/c", str(ROOT / "build_windows.cmd")],
                       cwd=build, env=env, check=True)
    else:
        raise RuntimeError("Install a C++20 GCC or Clang compiler.")
    receipt.write_text(source_hash + "\n", encoding="ascii")
    return binary, source_hash


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="Official batch_data.csv (tab-separated).")
    parser.add_argument("--waves", type=Path, required=True, help="CSV: wellen_code,group,group_finish_time.")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--passes", type=int, default=8)
    parser.add_argument("--partners", type=int, default=14)
    parser.add_argument("--seed", type=int, default=20261125)
    parser.add_argument("--warm", type=Path, help="Optional sparse legal inventory_id/inventory_id_new TSV.")
    parser.add_argument("--no-cache", action="store_true", help="Re-parse the official TSV without a private geometry cache.")
    parser.add_argument("--mode", choices=["basic", "advanced", "periodic", "periodic-deep"], default="advanced")
    parser.add_argument("--period-seeds", type=int, nargs="+", help="One seed for each chronological finish in periodic mode.")
    parser.add_argument("--period-passes", type=int, nargs="+", help="Optional per-finish pass counts (0 through --passes).")
    parser.add_argument("--tidy-passes", type=int, default=0, help="Restore original IDs when total walking cost does not increase.")
    parser.add_argument("--plateau-percent", type=int, default=0, help="Optional percentage of SKU blocks sampled for genuine zero-cost rearrangements.")
    parser.add_argument("--period-plateaus", type=int, nargs="+", help="Optional independent plateau rates, one per chronological finish.")
    parser.add_argument("--short-cycles", action="store_true", help="Maximize direct reciprocal stock transfers while keeping every route and changed row.")
    parser.add_argument("--same-warehouse", action="store_true", help="Additional business restriction: every reassignment stays within its original sub_warehouse_id.")
    args = parser.parse_args()
    binary, source_hash = compile_solver()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    source = args.source.resolve(strict=True)
    waves = args.waves.resolve(strict=True)
    warm = args.warm.resolve(strict=True) if args.warm else None
    source_sha256 = digest(source)
    wave_sha256 = digest(waves)
    warm_sha256 = digest(warm) if warm else None
    if warm == output / "inventory_moves.tsv":
        raise ValueError("The output must not replace its warm-start input")
    cache = ROOT / "private" / "cache" / f"{source_sha256}-f1ic01.bin"
    if not args.no_cache:
        cache.parent.mkdir(parents=True, exist_ok=True)
    command = [str(binary), str(source), str(waves), str(output), str(args.passes), str(args.partners),
               str(args.seed), str(warm) if warm else "-", "-" if args.no_cache else str(cache), args.mode]
    if args.period_seeds or args.period_passes:
        if not args.mode.startswith("periodic") or any(x < 0 for x in (args.period_seeds or [])):
            raise ValueError("Nonnegative per-period seeds require --mode periodic")
        command.append(",".join(map(str, args.period_seeds)) if args.period_seeds else "-")
        if args.period_passes:
            if any(x < 0 or x > args.passes for x in args.period_passes):
                raise ValueError("Per-period pass counts must lie between zero and the overall pass budget.")
            command.append(",".join(map(str, args.period_passes)))
    if args.tidy_passes:
        if args.tidy_passes < 0:
            raise ValueError("ID-restoration passes must be nonnegative")
        command.append(f"tidy={args.tidy_passes}")
    if args.plateau_percent:
        if not 0 <= args.plateau_percent <= 100:
            raise ValueError("Plateau percentage must be in 0..100.")
        command.append(f"plateau={args.plateau_percent}")
    if args.period_plateaus:
        if not args.mode.startswith("periodic") or any(x < 0 or x > 100 for x in args.period_plateaus):
            raise ValueError("Per-period plateau percentages require periodic mode and values in 0..100.")
        command.append("plateaus=" + ",".join(map(str,args.period_plateaus)))
    if args.short_cycles:
        command.append("short-cycles")
    if args.same_warehouse:
        command.append("same-warehouse")
    started = time.perf_counter()
    with (output / "optimizer.log").open("w", encoding="utf-8") as log:
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, encoding="utf-8", errors="replace") as process:
            for line in process.stdout:
                log.write(line)
                log.flush()
                print(line, end="", flush=True)
            if process.wait():
                raise RuntimeError(f"Stock solver failed; see {log.name}")
    result = json.loads((output / "optimizer_result.json").read_text(encoding="utf-8"))
    if digest(waves) != wave_sha256 or digest(source) != source_sha256 or (warm is not None and digest(warm) != warm_sha256):
        raise RuntimeError("An input changed during the optimization; no frozen receipt was written")
    result["source_sha256"] = source_sha256
    result["wave_assignment_sha256"] = wave_sha256
    result["mapping_sha256"] = digest(output / "inventory_moves.tsv")
    result["optimizer_source_sha256"] = source_hash
    result["warm_sha256"] = warm_sha256
    result["parameters"] = {"passes": args.passes, "partners": args.partners, "seed": args.seed, "mode": args.mode}
    if args.period_seeds:
        result["parameters"]["period_seeds"] = args.period_seeds
    if args.period_passes:
        result["parameters"]["period_passes"] = args.period_passes
    if args.short_cycles:
        result["parameters"]["short_cycles"] = True
        result["cycle_structure"] = json.loads((output / "cycle_structure.json").read_text(encoding="utf-8"))
    if args.same_warehouse:
        result["parameters"]["same_warehouse"] = True
        result["additional_inventory_restriction"] = json.loads((output / "warehouse_scope.json").read_text(encoding="utf-8"))
    if args.plateau_percent:
        result["parameters"]["plateau_percent"] = args.plateau_percent
    if args.period_plateaus:
        result["parameters"]["period_plateaus"] = args.period_plateaus
    if args.mode.startswith("periodic"):
        result["period_metrics"] = json.loads((output / "periods.json").read_text(encoding="utf-8"))
    if args.tidy_passes:
        result["parameters"]["tidy_passes"] = args.tidy_passes
        restored = json.loads((output / "ownership.json").read_text(encoding="utf-8"))
        result["ownership_restoration"] = restored
        if "period_metrics" in result:
            by_finish = {r["finish"]: r for r in restored["periods"]}
            for period in result["period_metrics"]["periods"]:
                latest = by_finish[period["finish"]]
                period["before_restoration_type_2_seconds"] = period["type_2_seconds"]
                period["type_2_seconds"] = latest["type_2_seconds"]
                period["type_2_tasks"] = latest["type_2_tasks"]
    result["elapsed_seconds"] = round(time.perf_counter() - started, 3)
    temp = output / "result.tmp"
    temp.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    temp.replace(output / "result.json")


if __name__ == "__main__":
    main()
