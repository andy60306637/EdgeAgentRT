#!/usr/bin/env python3
"""peer_sim: the external device that uses edgeagent-simapp's HTTPS service (F14).

Runs on the host, never on the board. It keeps one persistent TLS connection, registers, then
sends GET /status every --interval seconds. Its log is the ground truth for F14 cases.

Modes (what happens when the board reboots under an open connection):
  normal  detects a dead connection quickly (TCP keepalive and a 3 s response timeout) and
          reconnects as soon as the board answers again.
  stale   keeps the old connection: no keepalive, a long response timeout, and the next request
          only at the next interval. The board's kernel answers that request with RST; only then
          does the peer reconnect. (This is the behaviour seen on real peer products.)

Every event is one JSON line on stdout (and --log): t_mono, t_wall, event, plus details.
Events: connect, connect_failed, registered, request, response, error, closed.

  peer_sim.py --host 192.168.0.200 --cafile server.crt --mode stale --interval 30 --duration 600

Stdlib only.
"""

import argparse
import json
import socket
import ssl
import sys
import time


def now():
    return time.monotonic(), time.time()


class Log:
    def __init__(self, path):
        self.f = open(path, "a", encoding="utf-8") if path else None

    def __call__(self, event, **kw):
        m, w = now()
        rec = {"t_mono": round(m, 3), "t_wall": round(w, 3), "event": event}
        rec.update(kw)
        line = json.dumps(rec, ensure_ascii=False)
        print(line, flush=True)
        if self.f:
            self.f.write(line + "\n")
            self.f.flush()


def read_response(sock):
    """Reads one HTTP response (Content-Length framing). Returns (status, body)."""
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            raise ConnectionError("connection closed by the board")
        buf += chunk
    head, _, rest = buf.partition(b"\r\n\r\n")
    lines = head.decode("latin-1").split("\r\n")
    status = int(lines[0].split()[1])
    length = 0
    for h in lines[1:]:
        k, _, v = h.partition(":")
        if k.strip().lower() == "content-length":
            length = int(v.strip())
    while len(rest) < length:
        chunk = sock.recv(4096)
        if not chunk:
            raise ConnectionError("connection closed by the board")
        rest += chunk
    return status, rest[:length].decode("utf-8", "replace")


def request(sock, method, path, body=b""):
    msg = (f"{method} {path} HTTP/1.1\r\nHost: simapp\r\nContent-Length: {len(body)}\r\n"
           "Connection: keep-alive\r\n\r\n").encode() + body
    sock.sendall(msg)
    return read_response(sock)


def classify(exc):
    if isinstance(exc, ConnectionRefusedError):
        return "refused"
    if isinstance(exc, ConnectionResetError):
        return "reset"
    if isinstance(exc, (socket.timeout, TimeoutError)):
        return "timeout"
    if isinstance(exc, ssl.SSLError):
        return "tls_error"
    if isinstance(exc, ConnectionError):
        return "closed"
    return type(exc).__name__


def connect(args, ctx, log):
    raw = socket.create_connection((args.host, args.port), timeout=5)
    local = raw.getsockname()
    if args.mode == "normal":
        raw.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPIDLE, 2)
        raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPINTVL, 1)
        raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPCNT, 3)
    sock = ctx.wrap_socket(raw, server_hostname=args.host)
    sock.settimeout(3 if args.mode == "normal" else args.stale_timeout)
    log("connect", local=f"{local[0]}:{local[1]}", remote=f"{args.host}:{args.port}", tls=sock.version())
    return sock


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", required=True)
    ap.add_argument("--port", type=int, default=8443)
    ap.add_argument("--cafile", required=True, help="the app's certificate (pinned)")
    ap.add_argument("--mode", choices=("normal", "stale"), default="normal")
    ap.add_argument("--interval", type=float, default=5.0, help="seconds between requests")
    ap.add_argument("--duration", type=float, default=0, help="stop after this many seconds (0 = run)")
    ap.add_argument("--stale-timeout", type=float, default=900, help="stale mode: response timeout")
    ap.add_argument("--log", help="also append the events to this file")
    args = ap.parse_args()

    ctx = ssl.create_default_context(cafile=args.cafile)
    ctx.check_hostname = False  # the certificate is pinned; the board has no DNS name
    log = Log(args.log)
    log("start", mode=args.mode, interval=args.interval, host=args.host, port=args.port)

    end = time.monotonic() + args.duration if args.duration else None
    sock = None
    backoff = 1.0
    try:
        while end is None or time.monotonic() < end:
            if sock is None:
                try:
                    sock = connect(args, ctx, log)
                    status, _ = request(sock, "POST", "/register", b'{"peer":"peer_sim"}')
                    log("registered", status=status)
                    backoff = 1.0
                except (OSError, ssl.SSLError) as e:
                    log("connect_failed", reason=classify(e), detail=str(e))
                    if sock:
                        sock.close()
                    sock = None
                    time.sleep(backoff)
                    backoff = min(backoff * 2, 10.0)
                    continue
            time.sleep(args.interval)
            try:
                log("request", path="/status")
                status, body = request(sock, "GET", "/status")
                log("response", status=status, body=body)
            except (OSError, ssl.SSLError) as e:
                log("error", reason=classify(e), detail=str(e))
                sock.close()
                sock = None
    except KeyboardInterrupt:
        pass
    finally:
        if sock:
            try:
                sock.close()
            except OSError:
                pass
        log("closed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
