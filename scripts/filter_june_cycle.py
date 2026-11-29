#!/usr/bin/env python3
"""Keep the June cycle: future 20260615 and options 20260612.

Reads data-xeur/{fut,opt}/<day>/<job>/ and writes the same layout under
data-xeur/june/. Days with no matching rows are skipped.
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path

import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.feather as feather

ROOT = Path("/home/alexander/Projects/backtest-engine/data-xeur")
OUT = ROOT / "june"
KEEP = {"fut": "20260615", "opt": "20260612"}


def expiry_of(symbol: str, prefix: str) -> str | None:
    parts = symbol.split()
    if len(parts) >= 3 and parts[0] == prefix and parts[1] == "SI" and parts[2].isdigit():
        return parts[2]
    return None


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def filter_day(leg: str, day_dir: Path) -> int:
    prefix = "FCEU" if leg == "fut" else "EUCO"
    jobs = [path for path in day_dir.iterdir() if (path / "manifest.json").is_file()]
    if len(jobs) != 1:
        raise SystemExit(f"{day_dir}: expected one delivery, found {len(jobs)}")
    job = jobs[0]
    meta = json.loads((job / "source-metadata.json").read_text())
    kept_ids: set[int] = set()
    mappings = []
    for mapping in meta["mappings"]:
        if expiry_of(mapping["raw_symbol"], prefix) != KEEP[leg]:
            continue
        mappings.append(mapping)
        for interval in mapping["intervals"]:
            kept_ids.add(int(interval["symbol"]))
    if not kept_ids:
        return 0

    table = feather.read_table(job / "part-00000.feather")
    mask = pc.is_in(
        table.column("instrument_id"),
        value_set=pa.array(sorted(kept_ids), type=pa.uint32()),
    )
    filtered = table.filter(mask)
    if filtered.num_rows == 0:
        return 0

    out_dir = OUT / leg / day_dir.name / job.name
    out_dir.mkdir(parents=True, exist_ok=True)
    part = out_dir / "part-00000.feather"
    feather.write_feather(filtered, part, compression="lz4")

    meta["mappings"] = mappings
    (out_dir / "source-metadata.json").write_text(json.dumps(meta, indent=2) + "\n")

    manifest = json.loads((job / "manifest.json").read_text())
    ts = filtered.column("ts_recv")
    part_info = manifest["parts"][0]
    part_info["rows"] = filtered.num_rows
    part_info["record_batches"] = filtered.num_rows // 4096 + (1 if filtered.num_rows % 4096 else 0)
    part_info["first_ts_recv"] = int(ts[0].as_py())
    part_info["last_ts_recv"] = int(ts[filtered.num_rows - 1].as_py())
    part_info["sha256"] = sha256(part)
    manifest["parts"] = [part_info]
    manifest["record_batches"] = part_info["record_batches"]
    manifest["total_rows"] = filtered.num_rows
    manifest["symbol_count"] = len(mappings)
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return filtered.num_rows


def main() -> None:
    for leg in ("fut", "opt"):
        rows = 0
        days = 0
        for day_dir in sorted((ROOT / leg).iterdir()):
            if not day_dir.is_dir() or not day_dir.name.isdigit():
                continue
            n = filter_day(leg, day_dir)
            if n:
                rows += n
                days += 1
                print(f"{leg} {day_dir.name} rows={n}")
        print(f"{leg} days={days} rows={rows}")


if __name__ == "__main__":
    main()
