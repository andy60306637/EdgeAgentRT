# IPC framing v1

- **Transport.** A `socketpair(AF_UNIX, SOCK_STREAM)` created by agentd.
  - agentd starts the ai-worker itself, with the worker's end as **fd 3** (`python3 -m ai_worker serve --fd 3 ...`).
  - There is no filesystem socket. No other process can connect, so the peer is authenticated by construction.
  - agentd's other descriptors are close-on-exec.
  - A future long-lived worker listening on a path must check `SO_PEERCRED`.
- **Frame.** A 4-byte big-endian unsigned length, followed by that many bytes of UTF-8 JSON.
- **Payload size.** 1..65536 bytes. Length 0 or > 65536 is a protocol error: close the connection.
  - agentd trims the oldest observation payloads to keep requests under ~60 KB.
- **Envelope.** Every message carries `version`, `type`, `task_id` and `step`.
- **Message flow.** One request, then exactly one reply.
  - agentd → worker: `reasoning_request`.
  - worker → agentd: `action_proposal` | `diagnosis` | `worker_error`.
  - Schemas are in this directory.
- **Robustness.** Readers must handle partial reads/writes, EOF mid-frame, invalid JSON and read/write deadlines.
  - agentd uses `MSG_NOSIGNAL`: a dead worker is an error, never SIGPIPE.
- **Stale replies.** A reply whose `(task_id, step)` does not match the outstanding request is dropped and counted (`stale_replies_dropped`), never applied.
- **Deadlines.** `budget.deadline_ms` is a **remaining duration** in milliseconds, never a wall-clock time. All agentd deadlines use CLOCK_MONOTONIC.
- **EOF.** EOF on the socket tells the worker to exit. agentd closes the socket, waits, then sends SIGTERM, then SIGKILL.
