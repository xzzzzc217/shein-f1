"""Write and independently re-read the two official SHEIN F1 result TSV files."""

import argparse
import codecs
import csv
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


HERE = Path(__file__).resolve().parent
KERNEL = HERE / "f1_artifacts.cpp"
GROUP_FILE = "group_result.csv"
TIME_FILE = "timecost_result.csv"
WAVE_COLUMNS = ["wellen_code", "group", "group_finish_time"]
CHECKS = [
    "Original eleven fields and source row order are byte-identical, allowing line-ending differences.",
    "Every original demand and inventory ID is present exactly once.",
    "Each assigned inventory ID has its exact source location and the same SKU as the demand.",
    "Swaps involve only type-2 records and the same scheduled completion hour on both sides.",
    "Type-1 demand, location and inventory occupation are unchanged.",
    "Every wave belongs to one group with one finish hour, and all three group capacity limits hold.",
    "Each group's timestamp is an exact hour from zero to twelve hours after every member wave's creation.",
    "Every task is reconstituted from the assigned inventory's original subwarehouse, area, aisle and shelf.",
    "The timecost table enumerates every computed key once, with the exact positive time and correct date hour.",
    "All input and result TSV text uses valid UTF-8.",
]


def describe(path, *, utf8=False):
    digest = hashlib.sha256()
    decoder = codecs.getincrementaldecoder("utf-8")("strict") if utf8 else None
    size = 0
    with path.open("rb") as stream:
        while block := stream.read(4 * 1024 * 1024):
            digest.update(block)
            size += len(block)
            if decoder:
                decoder.decode(block, final=False)
    if decoder:
        decoder.decode(b"", final=True)
    return {"bytes": size, "sha256": digest.hexdigest()}


def save_json(path, payload):
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", prefix=path.name + ".", suffix=".tmp",
                                     delete=False, dir=path.parent) as output:
        json.dump(payload, output, ensure_ascii=False, indent=2, allow_nan=False)
        output.write("\n")
        temporary = Path(output.name)
    os.replace(temporary, path)


def windows_compiler(staging):
    direct = shutil.which("cl")
    flags = ["/nologo", "/O2", "/DNDEBUG", "/std:c++20", "/EHsc", "/utf-8", "/MD",
             "f1_artifacts.cpp", "/Fe:f1_artifacts.exe"]
    if direct and os.environ.get("INCLUDE"):
        subprocess.run([direct, *flags], cwd=staging, check=True)
        return
    locator = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"))
    locator /= "Microsoft Visual Studio/Installer/vswhere.exe"
    if not locator.is_file():
        raise RuntimeError("C++20 compiler required. Use a Visual Studio developer shell or pass --kernel.")
    installation = subprocess.check_output(
        [str(locator), "-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
         "-property", "installationPath"], encoding="utf-8-sig", errors="strict",
    ).strip()
    developer = Path(installation) / "Common7/Tools/VsDevCmd.bat"
    if not developer.is_file():
        raise RuntimeError("Visual Studio C++ desktop tools are required to build this kernel.")
    launcher = staging / "build.cmd"
    launcher.write_text(
        '@echo off\ncall "%F1_VS_INIT%" -arch=x64 -host_arch=x64 -no_logo\n'
        'if errorlevel 1 exit /b 1\ncl.exe ' + " ".join(flags) + "\nexit /b %errorlevel%\n",
        encoding="ascii",
    )
    subprocess.run([os.environ.get("COMSPEC", "cmd.exe"), "/d", "/c", launcher.name],
                   cwd=staging, env={**os.environ, "F1_VS_INIT": str(developer)}, check=True)


def kernel_path(args):
    if args.kernel:
        binary = args.kernel.resolve(strict=True)
        if not binary.is_file():
            raise ValueError("--kernel must name a compiled executable")
        return binary
    suffix = ".exe" if os.name == "nt" else ""
    cache = args.build_cache.resolve()
    cache.mkdir(parents=True, exist_ok=True)
    binary = cache / ("f1_artifacts_" + describe(KERNEL)["sha256"][:20] + suffix)
    if binary.is_file():
        return binary
    with tempfile.TemporaryDirectory(prefix="f1-build-", dir=cache) as spot:
        staging = Path(spot)
        shutil.copyfile(KERNEL, staging / KERNEL.name)
        if os.name == "nt":
            windows_compiler(staging)
        else:
            subprocess.run([os.environ.get("CXX", "c++"), "-O3", "-DNDEBUG", "-std=c++20",
                            "f1_artifacts.cpp", "-o", "f1_artifacts"], cwd=staging, check=True)
        try:
            os.replace(staging / ("f1_artifacts" + suffix), binary)
        except PermissionError:
            if not binary.is_file():
                raise
    return binary


def normalize_waves(source, target):
    with source.open(encoding="utf-8-sig", newline="") as stream, target.open("wb") as output:
        table = csv.DictReader(stream)
        if table.fieldnames != WAVE_COLUMNS:
            raise ValueError(f"Expected assignment CSV header {','.join(WAVE_COLUMNS)}")
        output.write("\t".join(WAVE_COLUMNS).encode("utf-8") + b"\n")
        for number, row in enumerate(table, start=2):
            cells = [row[name] for name in WAVE_COLUMNS]
            if None in row or any(not cell or any(c in cell for c in "\t\r\n") for cell in cells):
                raise ValueError(f"Malformed assignment CSV row {number}")
            output.write("\t".join(cells).encode("utf-8") + b"\n")


def timed_run(binary, args):
    started = time.perf_counter()
    subprocess.run([str(binary), *map(str, args)], check=True)
    return round(time.perf_counter() - started, 3)


def inputs(args):
    result = {"source": describe(args.source, utf8=True)}
    if args.waves:
        result["wave_assignment"] = describe(args.waves, utf8=True)
        result["sparse_inventory_assignment"] = describe(args.swaps, utf8=True) if args.swaps else "identity"
    return result


def verify(args, binary, directory, scratch, fingerprints):
    group = directory / GROUP_FILE
    times = directory / TIME_FILE
    before = {GROUP_FILE: describe(group, utf8=True), TIME_FILE: describe(times, utf8=True)}
    stats_path = scratch / "reread.json"
    arguments = ["verify", args.source, group, times, stats_path]
    if args.waves:
        normalized = scratch / "planned_again.tsv"
        normalize_waves(args.waves, normalized)
        arguments.extend([normalized, args.swaps or "-"])
    elapsed = timed_run(binary, arguments)
    stats = json.loads(stats_path.read_text(encoding="utf-8"))
    if args.expected_seconds is not None and stats["total_seconds"] != args.expected_seconds:
        raise ValueError(f"Recomputed total {stats['total_seconds']:,} s differs from {args.expected_seconds:,} s")
    after = {GROUP_FILE: describe(group, utf8=True), TIME_FILE: describe(times, utf8=True)}
    if before != after:
        raise ValueError("A result file changed during artifact verification")
    return {
        "passed": True,
        "checks": CHECKS + (["The re-read assignment matches every requested wave and inventory decision."]
                            if args.waves else []),
        "statistics": stats,
        "inputs": fingerprints,
        "outputs": after,
        "kernel_source_sha256": describe(KERNEL)["sha256"],
        "kernel_executable_sha256": describe(binary)["sha256"],
        "verification_seconds": elapsed,
    }


def publish_export(args, binary):
    fingerprints = inputs(args)
    identity = {
        "inputs": fingerprints,
        "implementation": [describe(KERNEL)["sha256"], describe(Path(__file__).resolve())["sha256"]],
    }
    run_id = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()[:20]
    root = args.out_root.resolve()
    root.mkdir(parents=True, exist_ok=True)
    target = root / f"f1-{run_id}"
    if target.exists():
        with tempfile.TemporaryDirectory(prefix="f1-check-", dir=root) as scratch:
            receipt = verify(args, binary, target / "result", Path(scratch), fingerprints)
        shown = json.loads((target / "verification.json").read_text(encoding="utf-8"))
        if (shown.get("passed") is not True or shown.get("inputs") != receipt["inputs"]
                or shown.get("kernel_source_sha256") != receipt["kernel_source_sha256"]
                or shown.get("outputs") != receipt["outputs"] or shown.get("statistics") != receipt["statistics"]):
            raise ValueError("Existing receipt and recomputed result differ; preserve the directory for review")
        print(json.dumps({"run_dir": str(target), "total_seconds": receipt["statistics"]["total_seconds"],
                          "cached_files_reverified": True}, ensure_ascii=False))
        return
    started = time.perf_counter()
    with tempfile.TemporaryDirectory(prefix="f1-publish-", dir=root) as temporary:
        staging = Path(temporary)
        release = staging / "release"
        result = release / "result"
        result.mkdir(parents=True)
        wave_table = staging / "planned.tsv"
        normalize_waves(args.waves, wave_table)
        build_stats = staging / "written.json"
        build_time = timed_run(binary, ["build", args.source, wave_table, args.swaps or "-",
                                       result / GROUP_FILE, result / TIME_FILE, build_stats])
        receipt = verify(args, binary, result, staging, fingerprints)
        written = json.loads(build_stats.read_text(encoding="utf-8"))
        if written != receipt["statistics"]:
            raise ValueError("The written result differs from the driver's original calculation")
        if inputs(args) != fingerprints:
            raise ValueError("An input changed during export and verification")
        receipt.update(export_seconds=build_time, end_to_end_seconds=round(time.perf_counter() - started, 3))
        save_json(release / "verification.json", receipt)
        try:
            release.rename(target)
        except OSError:
            if not target.is_dir():
                raise
            other = json.loads((target / "verification.json").read_text(encoding="utf-8"))
            if receipt["outputs"] != other["outputs"] or receipt["statistics"] != other["statistics"]:
                raise ValueError("Concurrent publish produced different artifacts")
    print(json.dumps({"run_dir": str(target), "total_seconds": receipt["statistics"]["total_seconds"],
                      "end_to_end_seconds": receipt["end_to_end_seconds"]}, ensure_ascii=False))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    shared = argparse.ArgumentParser(add_help=False)
    shared.add_argument("--kernel", type=Path, help="optional compatible prebuilt native executable")
    shared.add_argument("--build-cache", type=Path, default=HERE / ".build")
    shared.add_argument("--source", type=Path, required=True, help="original unmodified UTF-8 batch TSV")
    actions = parser.add_subparsers(dest="action", required=True)
    export = actions.add_parser("export", parents=[shared])
    export.add_argument("--waves", required=True, type=Path, help="wellen_code,group,group_finish_time CSV")
    export.add_argument("--swaps", type=Path, help="optional sparse inventory_id,inventory_id_new TSV")
    export.add_argument("--expected-seconds", type=int)
    export.add_argument("--out-root", required=True, type=Path, help="parent for immutable per-input result directories")
    check = actions.add_parser("verify", parents=[shared])
    check.add_argument("--result", type=Path, required=True, help="directory containing the two actual TSV files")
    check.add_argument("--waves", type=Path, help="optional match against the requested wave assignment")
    check.add_argument("--swaps", type=Path, help="optional match against a sparse inventory mapping; requires --waves")
    check.add_argument("--expected-seconds", type=int)
    check.add_argument("--report", type=Path)
    anchors = actions.add_parser("references", parents=[shared])
    anchors.add_argument("--out", type=Path, required=True, help="directory for both public reference checks")
    args = parser.parse_args()
    binary = kernel_path(args)
    args.source = args.source.resolve(strict=True)
    if args.action == "references":
        args.out.mkdir(parents=True, exist_ok=True)
        timed_run(binary, ["references", args.source, args.out.resolve()])
        return
    if args.swaps and not args.waves:
        parser.error("--swaps requires --waves")
    if args.waves:
        args.waves = args.waves.resolve(strict=True)
    if args.swaps:
        args.swaps = args.swaps.resolve(strict=True)
    if args.action == "export":
        publish_export(args, binary)
    else:
        initial = inputs(args)
        with tempfile.TemporaryDirectory(prefix="f1-verify-") as work:
            receipt = verify(args, binary, args.result.resolve(strict=True), Path(work), initial)
        if inputs(args) != initial:
            raise ValueError("An input changed during verification")
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            save_json(args.report, receipt)
        print(json.dumps(receipt, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
