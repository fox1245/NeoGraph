"""Swap real shared objects in a private slot. Live adapters are explicitly opt-in."""
from contextlib import closing
import hashlib
import json
from pathlib import Path
import re
import shutil
import sqlite3
import subprocess
import sys
import tempfile

from provider_peer import run


def digest(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def check(ok, *info):
    if not ok:
        raise RuntimeError(str(info))


def run_tests(root, exe, ego, blender, probe, live):
    shutil.copytree(exe.parent / "topology", root / "topology")
    (root / "plugins").mkdir()
    pins = json.loads((exe.parent / "approved.json").read_text())
    slot = root / "plugins" / ("active" + ego.suffix)
    before = [digest(f) for f in sorted((root / "topology").glob("*.json"))]

    def demo(*args, code=0):
        p = subprocess.run([exe, "--demo", *args], cwd=root, capture_output=True,
                           text=True, timeout=210)
        check(p.returncode == code, p.stdout, p.stderr)
        return p.stdout + p.stderr

    (root / "approved.json").write_text(json.dumps(pins))
    shutil.copyfile(probe, slot)
    check("not approved" in demo(code=1), "unapproved plugin loaded")
    pins[digest(probe)] = "not.granted"
    (root / "approved.json").write_text(json.dumps(pins))
    check("capability not granted" in demo(code=1), "denied capability loaded")
    pins[digest(probe)] = "test.probe"
    (root / "approved.json").write_text(json.dumps(pins))

    for library, marker, name in [(ego, "browser.arrange", "ego"),
                                  (blender, "blender.inspect_scene", "blender"),
                                  (probe, "ng-scope-test-518", "probe")]:
        shutil.copyfile(library, slot)
        script = [{"delegate": True}, {"status": "unsupported"}]
        if library == probe:
            script[1] = {"action": 0, "arguments": {}}
        result, requests = run(root, exe, name, "Read the probe", script)
        check(result.returncode == (0 if library == probe else 2), result.stdout, result.stderr)
        check(len(requests) == 2, requests)
        check(marker not in json.dumps(requests[0]), "skill leaked into parent")
        check(marker in json.dumps(requests[1]), "skill not activated")
        check("ng-scope-test-518" not in result.stdout, "skill in result")

    with closing(sqlite3.connect(root / "runs/probe/state.sqlite")) as db:
        threads = {r[0] for r in db.execute("select distinct thread_id from neograph_checkpoints")}
        check(threads == {"main", "child"}, threads)
    p, calls = run(root, exe, "deny", "unsupported", [{"delegate": False}])
    check(p.returncode == 2 and len(calls) == 1 and "Activated" not in p.stdout, p.stderr)
    p, calls = run(root, exe, "bad-action", "check", [{"delegate": True},
                                                       {"action": 42, "arguments": {}}])
    check(p.returncode != 0 and "Invalid tool selection" in p.stderr, p.stderr)
    p, calls = run(root, exe, "limit", "check",
                   [{"delegate": True}] + [{"action": 0, "arguments": {"again": True}}] * 10)
    check(p.returncode == 2 and len(calls) == 11 and "budget_exhausted" in p.stdout, p.stderr)
    if live:
        shutil.copyfile(blender, slot)
        check('"completed"' in demo("--run", "render"), "Blender failed")
        check("Reused verified result" in demo("--run", "render", "--resume"), "resume failed")
        scene = {"left": {"shape": "sphere", "color": "purple"},
                 "right": {"shape": "cylinder", "color": "green"}}
        # Exercise a correction after seeing the first preview. Both previews
        # must reach the decision step through SchemaProvider as actual images.
        swapped = {"left": scene["right"], "right": scene["left"]}
        script = [{"delegate": True}, {"action": 0, "arguments": {}},
                  {"action": 1, "arguments": swapped}, {"action": 2, "arguments": {}},
                  {"action": 1, "arguments": scene}, {"action": 2, "arguments": {}},
                  {"action": 3, "arguments": {}}]
        p, calls = run(root, exe, "correct", "Purple sphere left, green cylinder right", script)
        check(p.returncode == 0 and len(calls) == len(script), p.stdout, p.stderr)
        images = re.findall(r"data:image/png;base64,([A-Za-z0-9+/=]+)", json.dumps(calls))
        check(len(images) == 2 and images[0] != images[1], "expected two distinct previews")
        actual = root / "runs/correct/workspace/scene.json"
        check(json.loads(actual.read_text()) == scene, "wrong scene after correction")
        shutil.copyfile(ego, slot)
        check("identity mismatch" in demo("--run", "render", "--resume", code=1), "identity")
        script = [{"delegate": True}] + [{"action": n, "arguments": scene if n == 1 else {}}
                                         for n in range(4)]
        p, calls = run(root, exe, "browser", "Purple sphere and green cylinder", script)
        check(p.returncode == 0 and "purple" in p.stdout, p.stdout, p.stderr)
        check("data:image/png;base64," in json.dumps(calls[-1]), "no vision input")
    check(before == [digest(f) for f in sorted((root / "topology").glob("*.json"))], "topology changed")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as name:
        run_tests(Path(name), *(Path(p).resolve() for p in sys.argv[1:5]), "--live" in sys.argv)
    print("Plugin swap checks passed")
