"""Test the backup wrapper without touching a serial port."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from backup_spiffs import backup


class BackupTest(unittest.TestCase):
    def test_backup(self):
        with tempfile.TemporaryDirectory() as tmp, patch.dict(os.environ, IDF_PATH=tmp):
            tool = Path(tmp) / "components/partition_table/parttool.py"
            tool.parent.mkdir(parents=True)
            tool.write_text("""import sys
assert sys.argv[1:7] == ['--port', 'mock', 'read_partition', '--partition-name', 'spiffs', '--output']
with open(sys.argv[7], 'wb') as out:
    out.truncate(0xBD0000)
""")
            dest = Path(tmp) / "backup"
            backup("mock", dest)
            digest = hashlib.sha256(bytes(0xBD0000)).hexdigest()
            self.assertEqual((dest / "SHA256SUMS").read_text(), f"{digest}  spiffs.bin\n")
            self.assertEqual((dest / "spiffs.bin").stat().st_size, 0xBD0000)
            self.assertEqual(dest.stat().st_mode & 0o077, 0)
            with self.assertRaises(FileExistsError):
                backup("mock", dest)
            tool.write_text("import sys\nopen(sys.argv[-1], 'wb').close()")
            with self.assertRaises(ValueError):
                backup("mock", Path(tmp) / "short")
            self.assertFalse((Path(tmp) / "short").exists())
            tool.write_text("raise SystemExit(1)")
            with self.assertRaises(subprocess.CalledProcessError):
                backup("mock", Path(tmp) / "failed")
            self.assertFalse((Path(tmp) / "failed").exists())


if __name__ == "__main__":
    unittest.main()
