"""Exercise the compiled SchemaProvider and image wire format without a remote API."""
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import subprocess
import threading


class Peer(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append(body)
        reply = self.server.script.pop(0)
        msg = {"role": "assistant", "content": json.dumps(reply)}
        data = json.dumps({"id": "chatcmpl-local", "object": "chat.completion", "created": 1,
                           "model": body["model"], "choices": [{"index": 0, "message": msg,
                                                               "finish_reason": "stop"}],
                           "usage": {"prompt_tokens": 20, "completion_tokens": 16,
                                     "total_tokens": 36}}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def run(directory, exe, name, goal, script):
    server = HTTPServer(("127.0.0.1", 0), Peer)
    server.requests = []
    server.script = list(script)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    descriptor = {"descriptor_version": 1, "revision": 1, "id": "local-acceptance",
                  "family": "openai.chat",
                  "connection": {"base_url": f"http://127.0.0.1:{server.server_port}",
                                 "paths": {"buffered": "/chat", "streaming": "/chat"}}}
    (directory / "peer.json").write_text(json.dumps(descriptor))
    try:
        env = {**os.environ, "NEOGRAPH_API_KEY": "local-fixture"}
        result = subprocess.run([exe, "--run", name, "--descriptor", "peer.json", "--model",
                                 "gpt-4o-mini", "--goal", goal], cwd=directory, env=env,
                                capture_output=True, text=True, timeout=210)
        return result, server.requests
    finally:
        server.shutdown()
        thread.join()
        server.server_close()
