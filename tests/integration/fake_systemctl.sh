#!/bin/sh
# Test stand-in for `systemctl show ... UNIT...`: prints, for each *.service argument,
# the state file $FAKE_SYSTEMCTL_STATE/UNIT (KEY=VALUE lines), or not-found.
# With --value (one -p PROP), prints only that property's value, as systemctl does.
# With $FAKE_SYSTEMCTL_ENVLOG set, it also appends any NOTIFY_SOCKET/WATCHDOG_* it inherited.
# `systemctl restart|start UNIT` (M4 helper tests): appends UNIT to $FAKE_SYSTEMCTL_STATE/restarts.log and,
# if $FAKE_SYSTEMCTL_STATE/UNIT.after exists, makes it the unit's new state.
if [ "$1" = "restart" ] || [ "$1" = "start" ]; then
    echo "$2" >> "$FAKE_SYSTEMCTL_STATE/restarts.log"
    echo "$1 $2" >> "$FAKE_SYSTEMCTL_STATE/commands.log"
    [ -f "$FAKE_SYSTEMCTL_STATE/$2.after" ] && cp "$FAKE_SYSTEMCTL_STATE/$2.after" "$FAKE_SYSTEMCTL_STATE/$2"
    exit 0
fi
# `systemctl stop UNIT` (T06 model tests): the unit becomes inactive.
if [ "$1" = "stop" ]; then
    echo "stop $2" >> "$FAKE_SYSTEMCTL_STATE/commands.log"
    printf 'Id=%s\nLoadState=loaded\nActiveState=inactive\nSubState=dead\nResult=success\n' "$2" > "$FAKE_SYSTEMCTL_STATE/$2"
    exit 0
fi
[ "$1" = "show" ] || exit 1
if [ -n "$FAKE_SYSTEMCTL_ENVLOG" ]; then
    env | grep -E '^(NOTIFY_SOCKET|WATCHDOG_)' >> "$FAKE_SYSTEMCTL_ENVLOG"
    echo "ran" >> "$FAKE_SYSTEMCTL_ENVLOG"
fi
value=0
prop=""
prev=""
for a in "$@"; do
    [ "$a" = "--value" ] && value=1
    [ "$prev" = "-p" ] && prop="$a"
    prev="$a"
done
first=1
for a in "$@"; do
    case "$a" in
        *.service)
            if [ "$value" -eq 1 ]; then
                [ -f "$FAKE_SYSTEMCTL_STATE/$a" ] && sed -n "s/^$prop=//p" "$FAKE_SYSTEMCTL_STATE/$a"
                continue
            fi
            [ "$first" -eq 1 ] || echo
            first=0
            if [ -f "$FAKE_SYSTEMCTL_STATE/$a" ]; then
                cat "$FAKE_SYSTEMCTL_STATE/$a"
            else
                printf 'Id=%s\nLoadState=not-found\nActiveState=inactive\n' "$a"
            fi
            ;;
    esac
done
