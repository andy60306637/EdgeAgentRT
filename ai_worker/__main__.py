"""Entry point: `python3 -m ai_worker`.

The worker never executes tools or touches system state. agentd starts it with
a connected socket as fd 3, sends reasoning_request frames and receives one
reply per request (action_proposal, diagnosis or worker_error). EOF on the
socket means agentd is done with this worker: exit cleanly.

  python3 -m ai_worker serve --fd 3 --mock [--mock-behavior normal]
  python3 -m ai_worker serve --fd 3 --llm-url http://127.0.0.1:8080
"""

from __future__ import annotations

import argparse
import socket
import sys

from ai_worker import IPC_PROTOCOL_VERSION, __version__
from ai_worker.ipc import ProtocolError, read_frame, write_frame
from ai_worker.planner import LlmPlanner, MockPlanner, worker_error


def serve(sock: socket.socket, planner) -> int:
    while True:
        try:
            request = read_frame(sock)
        except (ProtocolError, ValueError) as e:
            print(f"ai-worker: protocol error: {e}", file=sys.stderr)
            return 2
        if request is None:
            return 0
        if not isinstance(request, dict) or request.get("type") != "reasoning_request" \
                or request.get("version") != IPC_PROTOCOL_VERSION:
            reply = worker_error(request if isinstance(request, dict) else {}, "bad_request",
                                 "expected reasoning_request v1")
        else:
            reply = planner.decide(request)
        if reply is not None:
            try:
                write_frame(sock, reply)
            except (BrokenPipeError, ConnectionResetError):
                return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="edgeagent-ai-worker")
    parser.add_argument("--version", action="store_true", help="print version and exit")
    sub = parser.add_subparsers(dest="cmd")
    s = sub.add_parser("serve", help="serve reasoning requests on an inherited socket")
    s.add_argument("--fd", type=int, default=3)
    mode = s.add_mutually_exclusive_group(required=True)
    mode.add_argument("--mock", action="store_true", help="deterministic planner, no model")
    mode.add_argument("--llm-url", help="local llama-server base URL, e.g. http://127.0.0.1:8080")
    s.add_argument("--mock-behavior", default="normal")
    s.add_argument("--schema-dir", default=None)
    s.add_argument("--max-tokens", type=int, default=160,
                   help="generation cap per model reply (a reply cut off at the cap fails schema validation)")
    args = parser.parse_args(argv)
    if args.version:
        print(f"ai-worker {__version__} (ipc protocol v{IPC_PROTOCOL_VERSION})")
        return 0
    if args.cmd != "serve":
        parser.print_help(sys.stderr)
        return 2
    if args.mock:
        planner = MockPlanner(args.mock_behavior)
    else:
        planner = LlmPlanner(args.llm_url, args.schema_dir, max_tokens=args.max_tokens)
    sock = socket.socket(fileno=args.fd)
    try:
        return serve(sock, planner)
    finally:
        sock.close()


if __name__ == "__main__":
    raise SystemExit(main())
