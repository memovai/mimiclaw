"""Serve the MNIST drawing pad on loopback only."""
import argparse
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "experiments/heuge"))
from harness import Harness


class Pad(BaseHTTPRequestHandler):
    def send(self, body, mime):
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path != "/":
            return self.send_error(404)
        page = Path(__file__).with_name("pad.html").read_bytes()
        self.send(page.replace(b"{{backend}}", b"USB" if args.port else b"HOST"), "text/html; charset=utf-8")

    def do_POST(self):
        if (self.path != "/predict" or self.headers.get("Origin") != origin
                or self.headers.get("Content-Length") != "784"):
            return self.send_error(400)
        pixels = self.rfile.read(784).decode("ascii", "replace")
        reply = harness.request({"op": "run", "model": "mnist", "input": pixels})
        self.send(json.dumps(reply).encode(), "application/json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", help="USB serial port")
    parser.add_argument("--listen", type=int, default=8765)
    args = parser.parse_args()
    with Harness(args.port) as harness, HTTPServer(("127.0.0.1", args.listen), Pad) as server:
        origin = f"http://127.0.0.1:{server.server_port}"
        print(origin, flush=True)
        server.serve_forever()
