# C2 development faults (written by Claude, 2026-12-09)

Used to build and rehearse `model-open` and the C2 harness (`../c2_eval.py`). They are burned after
the rehearsal, as C1's development set was. The held-out set (written by the owner, kept outside the
repository) should not repeat them.

| Fault | What | Expected first symptom |
|---|---|---|
| d1-port-squat | another program holds the application's service port when it starts | listen fails at init |
| d2-key-mismatch | the TLS private key no longer matches the certificate | TLS stage fails at init |
| d3-memory-limit | a memory limit on the application's unit below what video needs | the kernel kills the app (memory cgroup) |
| d4-cpu-hog | another program keeps every CPU busy; the application restarts under it | CPU event, slow init stages |
| d5-camera-daemon-stopped | the camera daemon (nvargus-daemon) is stopped | video falls back to the test pattern |

Each fault: `inject.sh`, `undo.sh` (root, on the board; environment in `c2_eval.py`), `label.json`.
A fault that changes the TLS key keeps the device's original key only on the board, in
`/root/c2-backup/` (never in the repository or on the host).
