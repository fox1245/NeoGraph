"""Pin only the demo plugins built by these targets, never the active slot."""
import hashlib
import json
from pathlib import Path
import sys

if __name__ == "__main__":
    pins = {hashlib.sha256(Path(p).read_bytes()).hexdigest(): cap for p, cap in
            zip(sys.argv[2:], ("demo.browser", "demo.blender"))}
    Path(sys.argv[1]).write_text(json.dumps(pins, indent=2) + "\n", encoding="utf-8")
