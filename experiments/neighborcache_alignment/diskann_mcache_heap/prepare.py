"""Prepare the DiskANN M-cache and heap variant using the optimized DiskANN search."""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("destination", type=Path, help="new directory for the prepared DiskANN tree")
destination = parser.parse_args().destination.resolve()
if destination.exists():
    parser.error(f"destination already exists: {destination}")
destination.parent.mkdir(parents=True, exist_ok=True)
package = Path(__file__).resolve().parent
with tempfile.TemporaryDirectory(dir=destination.parent) as staging:
    source = Path(staging) / "source"
    subprocess.run([sys.executable, package.parent / "eviction_seed_packing" / "prepare.py", source], check=True)
    with (package / "heap-integration.patch").open("rb") as patch:
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1"], stdin=patch, cwd=source, check=True)
    for header in (package / "include").glob("*.h"):
        shutil.copy2(header, source / "include" / header.name)
    shutil.copy2(package / "neighborcache_metadata_cache.cpp", source / "src")
    shutil.copy2(package / "check_policy.cpp", source / "apps")
    source.rename(destination)
print(destination)
