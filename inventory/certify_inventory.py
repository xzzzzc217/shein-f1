"""Optimize or verify an integral Lagrangian certificate for a fixed F1 wave layout."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess

from run_inventory import ROOT, compile_solver, digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--waves", type=Path, required=True)
    parser.add_argument("--moves", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--rounds", type=int, default=80)
    parser.add_argument("--step-percent", type=int, default=110)
    parser.add_argument("--verify-prices", type=Path)
    parser.add_argument("--no-cache", action="store_true")
    args = parser.parse_args()
    binary, combined_hash = compile_solver("dual_certificate.cpp", ("inventory_swap.cpp",))
    source, waves = args.source.resolve(strict=True), args.waves.resolve(strict=True)
    moves = args.moves.resolve(strict=True) if args.moves else None
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    source_sha256 = digest(source)
    cache = ROOT / "private" / "cache" / f"{source_sha256}-f1ic01.bin"
    verification = args.verify_prices.resolve(strict=True) if args.verify_prices else None
    rounds = 1 if verification else args.rounds
    command = [str(binary), str(source), str(waves), str(moves) if moves else "-", str(output), str(rounds),
               "-" if args.no_cache else str(cache), str(verification) if verification else "-", str(args.step_percent)]
    with (output / "certificate.log").open("w", encoding="utf-8") as log:
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8") as process:
            for line in process.stdout:
                log.write(line)
                log.flush()
                print(line, end="", flush=True)
            if process.wait():
                raise RuntimeError("Certificate generation or replay failed")
    result = json.loads((output / "dual_result.json").read_text(encoding="utf-8"))
    if verification and verification != output / "prices.bin":
        shutil.copyfile(verification, output / "prices.bin")
    result.update(source_sha256=source_sha256, waves_sha256=digest(waves),
                  allocation_sha256=digest(moves) if moves else None, combined_code_sha256=combined_hash,
                  price_file_sha256=digest(verification if verification else output / "prices.bin"),
                  independently_loaded_prices=bool(verification), step_percent=args.step_percent)
    upper, lower = result["feasible_seconds"], result["lower_bound_total_seconds"]
    result.update(most_additional_seconds_possible=upper-lower,
                  approximation_gap_pct=100*(upper-lower)/lower if lower > 0 else None,
                  possible_further_improvement_pct=100*(upper-lower)/upper if upper > 0 else None)
    temp = output / "certificate.tmp"
    temp.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    temp.replace(output / "certificate.json")


if __name__ == "__main__":
    main()
