"""Read the board's SPIFFS partition into a new private backup directory."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def backup(port, destination):
    tool = Path(os.environ["IDF_PATH"]) / "components/partition_table/parttool.py"
    if not tool.is_file():
        raise FileNotFoundError(tool)
    if destination.exists():
        raise FileExistsError(destination)
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        image = Path(tmp) / "spiffs.bin"
        subprocess.run([sys.executable, str(tool), "--port", port,
                        "read_partition", "--partition-name", "spiffs",
                        "--output", str(image)], check=True)
        # Both shipped firmware variants use the same 16 MiB partition table.
        if image.stat().st_size != 0xBD0000:
            raise ValueError("Unexpected SPIFFS size. Check the board partition table.")
        digest = hashlib.sha256(image.read_bytes()).hexdigest()
        destination.mkdir(mode=0o700)
        image.rename(destination / image.name)
        (destination / "SHA256SUMS").write_text(f"{digest}  spiffs.bin\n", encoding="ascii")
    print(f"SPIFFS saved in {destination}. Keep this directory private.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    if "IDF_PATH" not in os.environ:
        parser.error("Activate ESP-IDF first.")
    backup(args.port, args.destination)
