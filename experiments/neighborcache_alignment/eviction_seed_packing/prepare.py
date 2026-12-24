"""Prepare a standalone DiskANN source tree for the eviction-triggered cache benchmark."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("destination", type=Path, help="new directory for the prepared source")
options = parser.add_mutually_exclusive_group()
options.add_argument("--fusion", action="store_true", help="build the bounded cache with pipelined reranking and both prefetch strategies")
options.add_argument("--dynamic-quota", action="store_true", help="build the bounded dual-LRU cache with optional parent-copy deduplication")
args = parser.parse_args()
destination = args.destination.resolve()
if destination.exists():
    parser.error(f"destination already exists: {destination}")
package = Path(__file__).resolve().parent
repo = package.parents[2]
tracked = subprocess.check_output(["git", "ls-files", "-z", "--", "diskann"], cwd=repo)
if not tracked:
    parser.error("no tracked DiskANN sources found in this checkout")
destination.parent.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(dir=destination.parent) as temp:
    source = Path(temp) / "source"
    for item in tracked.split(b"\0"):
        if item:
            path = Path(item.decode())
            target = source / path.relative_to("diskann")
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(repo / path, target, follow_symlinks=False)
    with (package / "diskann.patch").open("rb") as patch:
        subprocess.run(["patch", "--batch", "--no-backup-if-mismatch", "--forward", "--fuzz=0", "-p1"], cwd=source, stdin=patch, check=True)
    for header in (package / "include").glob("*.h"):
        shutil.copy2(header, source / "include" / header.name)
    shutil.copy2(package / "linux_read_recovery.h", source / "src")
    variants = ["dynamic_quota"] if args.dynamic_quota or args.fusion else []
    if args.fusion:
        variants.append("fusion")
    for name in variants:
        variant = package / name
        with (variant / "diskann.patch").open("rb") as patch:
            subprocess.run(["patch", "--batch", "--no-backup-if-mismatch", "--forward", "--fuzz=0", "-p1"], cwd=source, stdin=patch, check=True)
        for header in (variant / "include").glob("*.h"):
            shutil.copy2(header, source / "include" / header.name)
    source.rename(destination)
print(destination)
