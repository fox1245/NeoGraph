"""Common, embedded process boundary for the two sample plugins."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import time

HERE = Path(__file__).resolve().parent
COLORS = {"red": "#dc3545", "blue": "#2365de", "green": "#169454",
          "orange": "#ed8320", "purple": "#7d42ce"}
SHAPES = ("cube", "sphere", "cylinder")


def command(argv, timeout, stdin=None):
    # No model-supplied shell, paths, environment options or script.
    env = {k: v for k, v in os.environ.items() if k != "NEOGRAPH_API_KEY"}
    with subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          stdin=subprocess.PIPE if stdin else subprocess.DEVNULL,
                          env=env, text=True, encoding="utf8", errors="replace") as proc:
        until = time.monotonic() + timeout
        try:
            while time.monotonic() < until and not (HERE / "cancel").exists():
                try:
                    stdout, stderr = proc.communicate(stdin, timeout=0.3)
                    if proc.returncode:
                        raise RuntimeError((stderr or stdout)[-1200:])
                    # Ego CLI on Windows writes console output to stderr.
                    return stdout + "\n" + stderr if argv[0] == "ego-browser" else stdout
                except subprocess.TimeoutExpired:
                    stdin = None
            raise TimeoutError("operation cancelled or timed out")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


def validate(args):
    if set(args) != {"left", "right"}:
        raise ValueError("Specify left and right")
    for obj in args.values():
        if (not isinstance(obj, dict) or set(obj) != {"shape", "color"} or
                obj["shape"] not in SHAPES or obj["color"] not in COLORS):
            raise ValueError("Invalid shape or color")
    return args


def png(path):
    if not path.is_file() or path.stat().st_size > 8 * 1024 * 1024:
        raise ValueError("Missing or oversized PNG")
    with path.open("rb") as stream:
        header = stream.read(24)
    dims = [int.from_bytes(header[i:i+4], "big") for i in (16, 20)]
    if header[:8] != b"\x89PNG\r\n\x1a\n" or min(dims) < 128:
        raise ValueError("Invalid PNG")
    return dims


def main():
    try:
        request = json.loads((HERE / "request.json").read_text())
        op = (HERE / "op").read_text()
        work = Path(request["host"]["workspace"]).resolve(strict=True)
        result = run(op, request["arguments"], work, request["host"])
        if "status" not in result:
            result["status"] = "running"
    except (ValueError, KeyError, TypeError) as exc:
        result = {"status": "running", "retry": str(exc)[:240]}
    except Exception as exc:
        result = {"status": "blocked", "reason": str(exc)[:1200]}
    (HERE / "result.json").write_text(json.dumps(result))
