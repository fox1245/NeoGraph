
def run(op, args, work, host):
    if op != "probe.read":
        raise ValueError("Unexpected operation")
    if args.get("again"):
        return {"status": "running"}
    return {"verified": True, "status": "completed", "artifacts": []}
