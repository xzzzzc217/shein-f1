# SHEIN F1 — Warehouse Picking Optimization

Original implementation of a warehouse wave-grouping and inventory-assignment solver for the SHEIN AI Innovation Challenge. The solver combines spatial and SKU affinity, exact pairwise route savings, capacity-aware clustering, local search, mandatory-visit inventory projections and stock reassignment.

## Setup and usage

Use Python 3.12, a C++20 compiler (Visual Studio Build Tools on Windows or GCC/Clang on Linux), and install the pinned numerical dependencies.

```sh
python -m pip install -r requirements.txt
python solve.py --data /path/to/your-authorized-input.tsv --out work
```

The input is UTF-8 tab-separated text in the solver's supported schema. The required columns are visible in the input parsers. The command rebuilds the wave grouping and stock mapping, then exports and independently verifies the two result tables. Choose a fresh output directory. Pass `--passes` to control the stock-search budget or `--waves /path/to/schedule.csv` to start with an existing legal wave grouping.

The full grouping pipeline is designed for chronological 12-hour windows. It uses fixed random seeds. The bounded small-wave partition step applies to two adjacent windows. Runtime depends on data size, hardware and compiler.

## Components

- `waves/` implements capacitated clustering, exact route savings and grouping search.
- `waves/review/` implements mandatory-visit-based grouping and exhaustive small-wave partition search.
- `inventory/` implements SKU-conserving stock swaps, mandatory-visit projections and mathematical bounds.
- `delivery/` exports the solution and independently recalculates its walking cost and feasibility from the serialized tables.
- `comparisons/` includes independently implemented cost decomposition and a global relaxation.

Run the existing synthetic checks with:

```sh
python delivery/check_fixture.py
python inventory/check_inventory_math.py --ownership --cycles
python inventory/check_dual_math.py
```

The repository contains source code and synthetic test generators. Competition datasets, inventory identifiers, generated assignments, reports, frozen multiplier values and personal registration information are excluded. Obtain input data through an authorized source. The release removes instance-specific hashes and reference-score assertions from the solver. The original contest submission used fixed, separately validated checkpoints.

The code uses C++ and Python with NumPy, SciPy, Polars and threadpoolctl. Dependencies retain their respective licenses. This repository is an independent participant project.
