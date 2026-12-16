#!/usr/bin/env python3
"""Render a captured chat request with the Qwen2.5 chat template (tools in the system turn)."""
import json, sys
def tojson(o): return json.dumps(o, ensure_ascii=False)
def render(b, with_tools=True, system_override=None):
    msgs = b["messages"]; tools = b.get("tools") or []
    out = []
    sys_txt = msgs[0]["content"] if msgs and msgs[0]["role"] == "system" else "You are Qwen, created by Alibaba Cloud. You are a helpful assistant."
    if system_override is not None: sys_txt = system_override
    rest = msgs[1:] if msgs and msgs[0]["role"] == "system" else msgs
    if tools and with_tools:
        s = sys_txt + "\n\n# Tools\n\nYou may call one or more functions to assist with the user query.\n\nYou are provided with function signatures within <tools></tools> XML tags:\n<tools>"
        for t in tools: s += "\n" + tojson(t)
        s += '\n</tools>\n\nFor each function call, return a json object with function name and arguments within <tool_call></tool_call> XML tags:\n<tool_call>\n{"name": <function-name>, "arguments": <args-json-object>}\n</tool_call>'
    else:
        s = sys_txt
    out.append("<|im_start|>system\n" + s + "<|im_end|>\n")
    for m in rest:
        c = m["content"] if isinstance(m["content"], str) else "".join(p.get("text", "") for p in m["content"])
        out.append(f"<|im_start|>{m['role']}\n{c}<|im_end|>\n")
    out.append("<|im_start|>assistant\n")
    return "".join(out)
if __name__ == "__main__":
    reqs = [json.loads(l)["body"] for l in open(sys.argv[1])]
    b = reqs[int(sys.argv[2])]
    part = sys.argv[3]
    if part == "full": print(render(b), end="")
    elif part == "notools": print(render(b, with_tools=False), end="")
    elif part == "toolsonly": print(render(b, system_override=""), end="")
    elif part == "system": print(b["messages"][0]["content"], end="")
