
def run(op, args, work, host):
    scene = work / "scene.blend"
    spec = work / "scene.json"
    preview = work / "preview.png"
    if op == "blender.inspect_scene":
        return {"scene": json.loads(spec.read_text()) if spec.exists() else None,
                "saved": scene.exists()}
    if op not in ("blender.build", "blender.preview", "blender.render_final"):
        raise ValueError("Unknown Blender operation")
    if op == "blender.build":
        validate(args)
        for p in (scene, preview, work / "output.png"):
            p.unlink(missing_ok=True)
        spec.write_text(json.dumps(args))
    elif not scene.exists():
        raise ValueError("Build the scene first")
    elif op == "blender.render_final" and not preview.exists():
        raise ValueError("Preview first")
    # An explicit host setting can select the default WSL distribution on
    # Windows. Use the same Docker engine for image checks, run and cleanup.
    via_wsl = os.name == "nt" and os.getenv("NEOGRAPH_DEMO_DOCKER_WSL") == "1"
    docker = ["wsl.exe", "--exec", "docker"] if via_wsl else ["docker"]
    if not shutil.which(docker[0]):
        raise RuntimeError(f"{docker[0]} unavailable")
    mount = command(["wsl.exe", "--exec", "wslpath", "-u", str(work)], 10).strip() if via_wsl else str(work)
    if not mount or "," in mount or (via_wsl and not mount.startswith("/")):
        raise RuntimeError("Invalid Docker workspace path")
    (work / "scene.py").write_text(PAYLOAD, encoding="utf8")
    (work / "op").write_text(op)
    report = work / "report.json"
    report.unlink(missing_ok=True)
    image = command([*docker, "image", "inspect", "neograph-blender:0.18.1",
                     "--format", "{{.Id}}"], 10).strip()
    lock = work / "image.id"
    if lock.exists() and lock.read_text() != image:
        raise RuntimeError("Blender image changed since the last step")
    lock.write_text(image)
    name = "ng-blender-" + os.urandom(10).hex()
    uid = f"{os.getuid()}:{os.getgid()}" if hasattr(os, "getuid") and os.getuid() else "65532:65532"
    argv = [*docker, "run", "--rm", "--name", name, "--user", uid,
            "--read-only", "--network=none", "--cap-drop=ALL", "--security-opt=no-new-privileges",
            "--cpus=2", "--memory=2g", "--pids-limit=160", "--tmpfs", "/tmp:rw,size=256m",
            "--mount", f"type=bind,src={mount},dst=/workspace", image]
    try:
        command(argv, 110)
    finally:
        subprocess.run([*docker, "rm", "-f", name], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, timeout=6, check=False,
                       env={k: v for k, v in os.environ.items() if k != "NEOGRAPH_API_KEY"})
    info = json.loads(report.read_text())
    if not info.get("verified") or not scene.is_file() or scene.stat().st_size < 1024:
        raise RuntimeError("Blender scene failed verification")
    if op == "blender.build":
        return info
    final = op == "blender.render_final"
    path = work / ("output.png" if final else "preview.png")
    dims = png(path)
    if dims != ([768, 768] if final else [384, 384]):
        raise RuntimeError("Unexpected render resolution")
    info.update(image=path.name, dimensions=dims)
    if final:
        info.update(status="completed", artifacts=["output.png", "scene.blend"])
    return info
