"""Compile a zero-WASI guest with the tool table defined by its plugin manifest."""
import json
from pathlib import Path
import re
import subprocess
import sys

folder, dest, cc, ld, include = map(Path, sys.argv[1:])
root = folder.parents[1]
manifest = (folder / "manifest.json").read_text(encoding="utf-8")
data = json.loads(manifest)
tools = [t["name"] for t in data["tools"]]
if not tools or len(set(tools)) != len(tools):
    raise ValueError("Expected distinct tools")
for token in [*tools, data["capability"], data["id"], data["version"]]:
    if not re.fullmatch("[a-zA-Z0-9_.-]{1,96}", token):
        raise ValueError("Invalid identifier")
table = ",".join(map(json.dumps, tools))
(dest / "ops.h").write_text(f'static const char *const ops[] = {{{table}}};\n'
                           f'static const char cap[] = "{data["capability"]}";\n')
subprocess.run([cc, "--target=wasm32", "-mcpu=mvp", "-O2", "-nostdlib", "-fno-builtin",
                "-I", include, "-I", dest, "-c", root / "guest.c", "-o", dest / "guest.o"], check=True)
subprocess.run([ld, "--no-entry", "--strip-all", "-z", "stack-size=16384",
                "--export=alloc", "--export=run", "--allow-undefined", "--initial-memory=262144",
                "--max-memory=262144", dest / "guest.o", "-o", dest / "guest.wasm"], check=True)
worker = (root / "worker.py").read_text(encoding="utf-8")
for item in ("editor.html", "scene.py"):
    if (folder / item).exists():
        worker += "\nPAYLOAD = " + repr((folder / item).read_text(encoding="utf-8")) + "\n"
worker += (folder / "adapter.py").read_text(encoding="utf-8") + "\nmain()\n"
compile(worker, "<embedded>", "exec")
items = dict(manifest=manifest, skill=(folder / "SKILL.md").read_text(encoding="utf-8"),
             worker=worker, plugin_id=data["id"], plugin_version=data["version"],
             capability=data["capability"], module=(dest / "guest.wasm").read_bytes())
with (dest / "plugin_data.h").open("w", encoding="ascii") as header:
    for name, content in items.items():
        b = content if isinstance(content, bytes) else content.encode()
        print(f"static const uint8_t {name}[] = {{", file=header)
        for pos in range(0, len(b), 32):
            print(",".join(map(str, b[pos:pos+32])) + ",", file=header)
        print("};", file=header)
