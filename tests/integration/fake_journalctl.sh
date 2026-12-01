#!/bin/sh
# Test stand-in for `journalctl ... -n N _SYSTEMD_INVOCATION_ID=ID + INVOCATION_ID=ID`:
# prints the last N lines of $FAKE_JOURNAL_DIR/ID. Records its argv in $FAKE_JOURNAL_DIR/argv.
n=10
prev=""
id=""
for a in "$@"; do
    [ "$prev" = "-n" ] && n="$a"
    case "$a" in _SYSTEMD_INVOCATION_ID=*) id="${a#_SYSTEMD_INVOCATION_ID=}" ;; esac
    prev="$a"
done
echo "$*" > "$FAKE_JOURNAL_DIR/argv"
[ -n "$id" ] && [ -f "$FAKE_JOURNAL_DIR/$id" ] && tail -n "$n" "$FAKE_JOURNAL_DIR/$id"
exit 0
