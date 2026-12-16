#!/usr/bin/env python3
"""Fake OpenAI-compatible endpoint: records every request body, answers with a short streamed text."""
import json, sys, time
from http.server import BaseHTTPRequestHandler, HTTPServer

OUT = sys.argv[2] if len(sys.argv) > 2 else "/root/e1/capture.jsonl"
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8090


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def _rec(self, body):
        with open(OUT, "a") as f:
            f.write(json.dumps({"t": time.time(), "method": self.command, "path": self.path,
                                "body": body}) + "\n")

    def do_GET(self):
        self._rec(None)
        data = json.dumps({"object": "list", "data": [{"id": "qwen", "object": "model"}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n)
        try:
            body = json.loads(raw)
        except Exception:
            body = raw.decode("utf-8", "replace")
        self._rec(body)
        stream = isinstance(body, dict) and body.get("stream")
        if stream:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            base = {"id": "x", "object": "chat.completion.chunk", "created": int(time.time()), "model": "qwen"}
            chunks = [
                dict(base, choices=[{"index": 0, "delta": {"role": "assistant", "content": "ok"}, "finish_reason": None}]),
                dict(base, choices=[{"index": 0, "delta": {}, "finish_reason": "stop"}]),
                dict(base, choices=[], usage={"prompt_tokens": 1, "completion_tokens": 1, "total_tokens": 2}),
            ]
            for c in chunks:
                self.wfile.write(b"data: " + json.dumps(c).encode() + b"\n\n")
            self.wfile.write(b"data: [DONE]\n\n")
        else:
            data = json.dumps({"id": "x", "object": "chat.completion", "created": int(time.time()), "model": "qwen",
                               "choices": [{"index": 0, "message": {"role": "assistant", "content": "ok"},
                                            "finish_reason": "stop"}],
                               "usage": {"prompt_tokens": 1, "completion_tokens": 1, "total_tokens": 2}}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)


HTTPServer(("127.0.0.1", PORT), H).serve_forever()
