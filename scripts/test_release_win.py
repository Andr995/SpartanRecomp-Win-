"""Smoke-test the packaged RecompLauncher setup without any game files."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile


def verify(archive):
    with tempfile.TemporaryDirectory(prefix="Spartan release ") as work:
        root = Path(work)
        with zipfile.ZipFile(archive) as package:
            package.extractall(root)
        profile = json.loads((root / "recomplauncher.json").read_text(encoding="utf-8"))
        assert profile["format"] == 1 and profile["repo"] == "Andr995/SpartanRecomp-Win-"
        assert profile["start"]["program"] == profile["prepare"]["program"] == ["stw.exe"]
        build = (root / "build_id.txt").read_text().strip()
        assert any(p.endswith(f"-{build}/lifted.dll") for p in profile["prepare"]["done"])

        data = root / "recompdata"
        env = dict(os.environ, RECOMPLAUNCHER="1", RECOMPLAUNCHER_DATA=str(data))
        invalid = root / "wrong disc.iso"
        invalid.write_bytes(b"not an Xbox disc")
        for source in (invalid, root, None):
            args = [arg.replace("{input:game}", str(source)) for arg in profile["prepare"]["args"]
                    if source or "{input:game}" not in arg]
            result = subprocess.run([root / "stw.exe", *args], cwd=root, env=env,
                                    capture_output=True, timeout=15)
            assert result.returncode == 2 and b"wrong-input game " in result.stdout, result
            assert data.is_dir() and not (data / "game_disc").exists()
        print("RecompLauncher package and invalid-input checks passed.")


if __name__ == "__main__":
    verify(sys.argv[1])
