"""Serve the genuine Emscripten smoke assets with pthread isolation headers."""

from __future__ import annotations

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


class SmokeHandler(SimpleHTTPRequestHandler):
    mode = "smoke"

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def do_GET(self):
        req_path = self.path.split("?", 1)[0]
        if req_path in {"/", "/smoke.html", "/module_smoke.html"}:
            if req_path == "/":
                filename = "module_smoke.html" if self.mode == "module" else "smoke.html"
            else:
                filename = req_path.lstrip("/")
            content = Path(__file__).with_name(filename).read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(content)))
            self.end_headers()
            self.wfile.write(content)
        else:
            super().do_GET()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("assets", type=Path, help="Generated build-wasm/wasm directory")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--mode", choices=("smoke", "module"), default="smoke")
    args = parser.parse_args()
    assets = args.assets.resolve(strict=True)
    required = ("neograph.mjs", "neograph_module.mjs", "neograph_module.wasm") if args.mode == "module" else ("smoke.js", "smoke.wasm")
    if not assets.is_dir() or any(not (assets / name).is_file() for name in required):
        parser.error(f"assets must contain genuine generated {', '.join(required)}")

    class ConfiguredHandler(SmokeHandler):
        mode = args.mode

    handler = partial(ConfiguredHandler, directory=str(assets))
    entry = "module_smoke.html" if args.mode == "module" else "smoke.html"
    with ThreadingHTTPServer(("127.0.0.1", args.port), handler) as server:
        print(f"http://127.0.0.1:{server.server_port}/{entry}", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
