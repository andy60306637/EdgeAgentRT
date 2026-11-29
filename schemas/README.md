# Schemas

JSON Schema (draft 2020-12) definitions shared by agentd (C++) and ai-worker (Python).
Both sides must test against these files. Status: **draft v1**, derived from plan §3.4–§3.5;
fields will change once the first vertical slice runs.

| File | Producer → Consumer |
| --- | --- |
| `event.v1.schema.json` | monitors → agentd queue |
| `ipc/frame.md` | framing rules for every IPC message |
| `ipc/reasoning_request.v1.schema.json` | agentd → ai-worker |
| `ipc/action_proposal.v1.schema.json` | ai-worker → agentd |
