#!/usr/bin/env python3
"""Test stand-in for journalctl as agentd's investigation uses it (C1).

  journalctl -u UNIT -b -o json ... [--after-cursor=C] [-n N | -n +N]
                                                                 lines of $FAKE_JOURNAL_JSON (after C; the
                                                                 newest N, or with +N the oldest N)
  journalctl -u UNIT --since T -o json ...                       lines of $FAKE_JOURNAL_JSON (T ignored)
  journalctl -u UNIT -b BOOTID -o json ...                       the lines with that _BOOT_ID
  journalctl -k -b -o short-monotonic ...                        $FAKE_KERNEL_LOG (if any)

Lines in $FAKE_JOURNAL_JSON are journal JSON objects with __CURSOR.
"""
import json
import os
import sys

args = sys.argv[1:]
if "-k" in args:
    path = os.environ.get("FAKE_KERNEL_LOG", "")
    if path and os.path.exists(path):
        sys.stdout.write(open(path).read())
    sys.exit(0)
lines = []
path = os.environ.get("FAKE_JOURNAL_JSON", "")
if "--since" in args and os.environ.get("FAKE_JOURNAL_SINCE_JSON"):
    path = os.environ["FAKE_JOURNAL_SINCE_JSON"]  # the window's view, when a test needs it to differ
if path and os.path.exists(path):
    lines = [l for l in open(path).read().splitlines() if l.strip()]
b = args.index("-b") if "-b" in args else -1
if 0 <= b < len(args) - 1 and len(args[b + 1]) == 32 and all(c in "0123456789abcdef" for c in args[b + 1]):
    lines = [l for l in lines if json.loads(l).get("_BOOT_ID") == args[b + 1]]
after = next((a.split("=", 1)[1] for a in args if a.startswith("--after-cursor=")), None)
if after is not None:
    idx = next((i for i, l in enumerate(lines) if json.loads(l).get("__CURSOR") == after), None)
    lines = lines[idx + 1:] if idx is not None else lines
if "-n" in args:
    n = args[args.index("-n") + 1]
    if n.startswith("+"):
        lines = lines[:int(n[1:])]
    elif after is None:
        lines = lines[-int(n):]
sys.stdout.write("".join(l + "\n" for l in lines))
