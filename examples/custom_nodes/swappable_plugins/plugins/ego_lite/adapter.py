
import base64
import hashlib


def round_trip(script):
    text = command(["ego-browser", "nodejs"], 45, script + "\n")
    for line in text.splitlines():
        if line.startswith("NG_RESULT="):
            return json.loads(line[len("NG_RESULT="):])
    raise RuntimeError("No Ego Lite result. Check TaskSpace ownership and CLI availability.")


def run(op, args, work, host):
    if not shutil.which("ego-browser"):
        raise RuntimeError("Ego Lite unavailable")
    name = json.dumps("NeoGraph demo " + hashlib.sha256(str(work).encode()).hexdigest()[:16])
    url = json.dumps("data:text/html;base64," + base64.b64encode(PAYLOAD.encode()).decode())
    state = work / "browser.json"
    preview = work / "preview.png"
    if op != "browser.observe" and not state.exists():
        raise ValueError("Observe the demo first")
    script = f"""
const name={name}, url={url}
const entry=(await listTaskSpaces()).find(s=>s.name===name)
const task=entry ? await useTaskSpace(name) : await createTaskSpace(name)
if(task.ownership!=='agent')throw new Error('User owns this space')
const page=task.page('p1')
if(!entry) await page.goto(url)
if((await page.url())!==url)throw new Error('Not the demo editor')
const snapshot=await page.snapshot()
const report=object=>console.log('NG_RESULT='+JSON.stringify(object))
"""
    if op == "browser.observe":
        script += "report({scene:await page.evaluate(()=>window.scene),snapshot:snapshot.slice(0,2048)})"
        result = round_trip(script)
        state.write_text(json.dumps(result["scene"]))
        return result
    if op == "browser.arrange":
        validate(args)
        preview.unlink(missing_ok=True)
        for side in ("left", "right"):
            for key in ("shape", "color"):
                value = json.dumps(args[side][key])
                script += f"await page.selectOption('loc=css:#{side}-{key}',{{value:{value}}})\n"
        script += """await page.click('loc=css:#apply')
report({scene:await page.evaluate(()=>window.scene)})"""
        result = round_trip(script)
        if result["scene"] != args:
            raise ValueError("Read the changed controls and try again")
        state.write_text(json.dumps(result["scene"]))
        return result
    if op not in ("browser.screenshot", "browser.export"):
        raise ValueError("Unknown browser operation")
    final = op == "browser.export"
    if final and not preview.exists():
        raise ValueError("Inspect a screenshot first")
    script += """const scene=await page.evaluate(()=>window.scene)
// Capture just the editor canvas, including when Chromium is in the background.
const data=await page.evaluate(()=>document.querySelector("canvas").toDataURL("image/png"))
const fs=await import("node:fs/promises")
const path=await import("node:path"), os=await import("node:os"), crypto=await import("node:crypto")
const shot=path.join(os.tmpdir(),"ng-scene-"+crypto.randomUUID()+".png")
await fs.writeFile(shot,Buffer.from(data.split(",")[1],"base64"),{flag:"wx"})
report({scene,shot})"""
    result = round_trip(script)
    if result["scene"] != json.loads(state.read_text()):
        raise ValueError("Editor state changed. Observe again.")
    path = result.pop("shot")
    if os.name != "nt" and path[1:2] == ":":
        path = command(["wslpath", "-u", path], 5).strip()
    target = work / ("output.png" if final else "preview.png")
    if not Path(path).name.startswith("ng-scene-"):
        raise RuntimeError("Invalid canvas export")
    shutil.copyfile(path, target)
    Path(path).unlink()
    result.update(image=target.name, dimensions=png(target), verified=True)
    if final:
        round_trip(f"""const task=await useTaskSpace({name})
await task.finish({{keep:[]}})
console.log('NG_RESULT={{}}')""")
        result.update(status="completed", artifacts=["output.png"])
    return result
