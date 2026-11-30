"""IPC framing v1 (schemas/ipc/frame.md): 4-byte big-endian length + UTF-8 JSON.

Mirror of core/ipc/frame.cpp. The worker is a client of agentd only: it gets a
connected socket as fd 3 from the process that started it.
"""

from __future__ import annotations

import json
import socket
import struct
from typing import Any

MAX_FRAME_BYTES = 65536


class ProtocolError(Exception):
    pass


def encode_frame(obj: Any) -> bytes:
    payload = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if not 0 < len(payload) <= MAX_FRAME_BYTES:
        raise ProtocolError(f"frame size {len(payload)} outside 1..{MAX_FRAME_BYTES}")
    return struct.pack(">I", len(payload)) + payload


def _recv_exact(sock: socket.socket, n: int) -> bytes | None:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            if buf:
                raise ProtocolError("EOF in the middle of a frame")
            return None
        buf += chunk
    return bytes(buf)


def read_frame(sock: socket.socket) -> Any | None:
    """Next decoded JSON message, or None on a clean EOF."""
    header = _recv_exact(sock, 4)
    if header is None:
        return None
    (n,) = struct.unpack(">I", header)
    if not 0 < n <= MAX_FRAME_BYTES:
        raise ProtocolError(f"invalid frame length {n}")
    payload = _recv_exact(sock, n)
    if payload is None:
        raise ProtocolError("EOF in the middle of a frame")
    return json.loads(payload.decode("utf-8"))


def write_frame(sock: socket.socket, obj: Any) -> None:
    sock.sendall(encode_frame(obj))
