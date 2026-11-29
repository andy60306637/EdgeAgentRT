"""Entry point: `python3 -m ai_worker`.

The worker never executes tools or touches system state. It receives a
reasoning_request from agentd over a Unix domain socket, queries the local
llama.cpp server on localhost, and returns an action_proposal or diagnosis.
"""

import argparse
import sys

from ai_worker import IPC_PROTOCOL_VERSION, __version__


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="edgeagent-ai-worker")
    parser.add_argument("--version", action="store_true", help="print version and exit")
    args = parser.parse_args(argv)
    if args.version:
        print(f"ai-worker {__version__} (ipc protocol v{IPC_PROTOCOL_VERSION})")
        return 0
    # TODO(M1/S06): connect to agentd socket and serve reasoning requests.
    print("ai-worker: not implemented yet", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
