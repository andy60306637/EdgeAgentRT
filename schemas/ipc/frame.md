# IPC framing v1 (draft)

- Transport: Unix domain socket (`SOCK_STREAM`), peer checked with `SO_PEERCRED`.
- Frame: 4-byte big-endian unsigned length, followed by that many bytes of UTF-8 JSON.
- Max payload: 65536 bytes. A larger length is a protocol error: close the connection.
- Every message carries `version`, `type`, `task_id`, `step`.
- Readers must handle partial reads/writes, EOF mid-frame, and read/write deadlines.
- Replies with a stale `(task_id, step)` are dropped and counted, never applied.
- `budget.deadline_ms` is a **remaining duration** in milliseconds, never a wall-clock time.
