#!/usr/bin/env bash
# Remaining EMS command v3 tests, one command at a time.
set -Eeuo pipefail
export LC_ALL=C
umask 077
CMD=${EMS_COMMAND:-./emsCommand}
UNIT=${EMS_UNIT:-emsSerio.service}
WAIT=${EMS_WAIT:-12}
LOG=${EMS_TEST_LOG:-ems-test-$(date +%Y%m%d-%H%M%S).log}
[[ $EUID == 0 ]] || { echo 'Run with sudo (TX queue mode 0600).'; exit 1; }
[[ -x $CMD && $WAIT =~ ^[1-9][0-9]*$ ]] || { echo 'Invalid EMS_COMMAND or EMS_WAIT.'; exit 1; }
[[ -t 0 ]] || { echo 'Interactive terminal required for write approvals.'; exit 1; }
exec 9>/run/lock/ems-test-rest.lock
flock -n 9 || { echo 'Another test script is running.'; exit 1; }
: >> "$LOG"
log() { printf '%s\n' "$*" | tee -a "$LOG"; }
die() { log "STOP: $*"; exit 1; }
RECOVERY=()
cleanup() {
    local rc=$?
    trap - EXIT
    if ((${#RECOVERY[@]})); then
        log 'ATTENTION: original settings may not be restored.'
        log 'Read current values first; if needed restore manually, one command at a time, checking ACK/readback:'
        for line in "${RECOVERY[@]}"; do log "  $line"; done
        log 'No automatic retry or rollback after an uncertain result.'
    fi
    log "Log: $LOG (exit=$rc)"
    exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
PID=$(systemctl show -p MainPID --value "$UNIT")
[[ $PID =~ ^[1-9][0-9]*$ ]] || die "$UNIT is not running"
check_pid() {
    [[ $(systemctl show -p MainPID --value "$UNIT") == "$PID" ]] || die 'emsSerio restarted or stopped'
}
# Only this daemon instance, after the cursor captured immediately before enqueue.
journal() { journalctl -u "$UNIT" "_PID=$PID" --no-pager -o cat "$@"; }
REPLY=''
exchange() {
    local kind=$1 cursor tail out line deadline seen failure expected
    shift
    check_pid
    tail=$(journal -n 1 --show-cursor) || die 'Cannot read journal'
    cursor=$(sed -n 's/^-- cursor: //p' <<< "$tail" | tail -n 1)
    [[ -n $cursor ]] || die 'No journal cursor; check unit/PID and journal access'
    printf -v out '%q ' "$CMD" "$@"
    log "$(date +%T) $out"
    out=$("$CMD" "$@" 2>&1) || die "CLI failed: $out"
    log "$out"
    deadline=$((SECONDS + WAIT))
    REPLY=''
    while ((SECONDS < deadline)); do
        check_pid
        tail=$(journal --after-cursor="$cursor") || die 'Cannot read new journal entries'
        seen=0; failure=''; REPLY=''
        while IFS= read -r line; do
            case "$line" in
                *'EMS command: READ OK '*)
                    if [[ $kind == read ]]; then REPLY=$line; seen=$((seen+1)); else failure=$line; fi ;;
                *'EMS command: ACK 01'*)
                    if [[ $kind == write ]]; then REPLY=$line; seen=$((seen+1)); else failure=$line; fi ;;
                *'EMS command: NACK'*|*'EMS command: expected response missing'*|*'EMS command: empty read response'*|*'EMS command: invalid read response'*|*'EMS command: TX failed'*|*'EMS command: bus release failed'*|*'active TX disabled'*|*'TX fail:'*)
                    failure=$line ;;
            esac
        done <<< "$tail"
        [[ -z $failure ]] || die "$failure"
        ((seen <= 1)) || die 'Multiple command responses; concurrent commands?' 
        if ((seen == 1)); then
            # Allow release_poll() and its diagnostics to finish before proceeding.
            sleep 0.3
            tail=$(journal --after-cursor="$cursor") || die 'Cannot read journal after response'
            if grep -Eq 'EMS command: (NACK|expected response missing|empty read response|invalid read response|TX failed|bus release failed)|active TX disabled|TX fail:' <<< "$tail"; then
                die "Transport/transaction failure after response: $tail"
            fi
            check_pid
            log "$REPLY"
            return 0
        fi
        sleep 0.2
    done
    die "No $kind response within ${WAIT}s; result unknown"
}
VALUE=0
DATA=()
read_value() {
    local src=$1 type=$2 offset=$3 count=$4 index=$5 prefix b
    shift 5
    exchange read -s "$@"
    prefix="EMS command: READ OK src=$src type=$type offset=$offset data: "
    [[ $REPLY == "$prefix"* ]] || die "Unexpected read header: $REPLY"
    read -r -a DATA <<< "${REPLY#"$prefix"}"
    ((${#DATA[@]} == count && index < count)) || die "Unexpected data length: $REPLY"
    for b in "${DATA[@]}"; do [[ $b =~ ^[[:xdigit:]]{2}$ ]] || die 'Malformed hex byte'; done
    VALUE=$((16#${DATA[index]}))
}
read_hc() { read_value 10 02B9 0 11 "$1" hc 1; }
read_dhw_mode() { read_value 10 02F5 2 1 0 dhw-mode; }
read_flow() { read_value 08 E6 1 1 0 flow-read; }
check_value() { local want=$1; ((VALUE == want)) || die "Readback mismatch: expected $want, got $VALUE"; }
write_cmd() { exchange write -w "$@"; }
half() { printf '%d.%d' "$(($1/2))" "$((($1%2)*5))"; }
PASS=0; SKIP=0
approve() {
    local answer
    log "$*"
    read -r -p 'Execute this test (including restoration)? [y/N] ' answer || exit 130
    [[ $answer == y || $answer == Y || $answer == j || $answer == J ]]
}
pass() { PASS=$((PASS+1)); log "PASS: $* (original value verified)"; }
skip() { SKIP=$((SKIP+1)); log "SKIP: $*"; }
recovery_hc() { RECOVERY=("sudo $CMD -s hc 1" "sudo $CMD -w $*"); }
# D/E: select a reversible half-degree change, never above current comfort
# for eco or below current eco for comfort. Skip unfamiliar values.
test_temp() {
    local label=$1 op=$2 off=$3 old new comfort eco
    read_hc "$off"; old=$VALUE
    comfort=$((16#${DATA[2]})); eco=$((16#${DATA[4]}))
    if ((old < 10 || old > 60 || eco < 10 || eco > comfort || comfort > 60)); then skip "$label: unsupported temperatures"; return; fi
    new=$((old+1))
    if [[ $op == eco ]]; then
        if ((new > comfort)); then new=$((old-1)); fi
    elif ((new > 60)); then new=$((old-1)); fi
    if ((new < 10 || new > 60)) || { [[ $op == eco ]] && ((new > comfort)); } || { [[ $op == comfort ]] && ((new < eco)); }; then skip "$label: no suitable test value"; return; fi
    if ! approve "$label: $op $(half "$old") -> $(half "$new") -> $(half "$old") C"; then skip "$label: declined"; return; fi
    recovery_hc "$op 1 $(half "$old")"
    write_cmd "$op" 1 "$(half "$new")"; read_hc "$off"; check_value "$new"
    write_cmd "$op" 1 "$(half "$old")"; read_hc "$off"; check_value "$old"
    RECOVERY=(); pass "$label"
}
# F/G/H: test auto/manual, temporary and clear as one group so the
# temporary override is tested in automatic mode, then restore starting mode.
test_hc_modes() {
    local old mode cmd restore temp manual
    read_hc 0; old=$VALUE
    if ((old != 0 && old != 255)); then skip 'F-H: unfamiliar heating mode'; return; fi
    if ((16#${DATA[8]} != 255)); then skip 'F-H: existing temporary override; do not overwrite'; return; fi
    manual=$((16#${DATA[10]}))
    if ((manual < 10 || manual > 60)); then skip 'F-H: invalid manual setpoint'; return; fi
    temp=$((manual+1)); ((temp <= 60)) || temp=$((manual-1))
    restore=auto; ((old == 255)) || restore=manual
    if ! approve "F-H: auto/manual, temporary $(half "$temp") C, clear. May temporarily activate heating according to schedule. Restore $restore and no override."; then skip 'F-H: declined'; return; fi
    RECOVERY=("sudo $CMD -s hc 1" "sudo $CMD -w clear 1" "sudo $CMD -w $restore 1" "If manual setpoint changed: sudo $CMD -w manual-temp 1 $(half "$manual")")
    if ((old == 255)); then
        write_cmd manual 1; read_hc 0; check_value 0
    fi
    write_cmd auto 1; read_hc 0; check_value 255
    if ((16#${DATA[8]} != 255)); then die 'Unexpected override after mode switch'; fi
    write_cmd temporary 1 "$(half "$temp")"; read_hc 8; check_value "$temp"
    write_cmd clear 1; read_hc 8; check_value 255
    if ((old == 0)); then write_cmd manual 1; read_hc 0; check_value 0; fi
    read_hc 0; check_value "$old"
    ((16#${DATA[8]} == 255 && 16#${DATA[10]} == manual)) || die 'Original override/manual setpoint not restored'
    RECOVERY=(); pass 'F-H: auto, manual, temporary, clear'
}
# I: only alternate between the two scheduled DHW modes. Never enable
# a system that was off, or switch to forced high/reduced mode.
test_dhw_mode() {
    local old new
    read_dhw_mode; old=$VALUE
    case $old in 3) new=4;; 4) new=3;; *) skip 'I: DHW mode is not 3 or 4'; return;; esac
    if ! approve "I: dhw-mode $old -> $new -> $old (may change DHW schedule)"; then skip 'I: declined'; return; fi
    RECOVERY=("sudo $CMD -s dhw-mode" "sudo $CMD -w dhw-mode $old")
    write_cmd dhw-mode "$new"; read_dhw_mode; check_value "$new"
    write_cmd dhw-mode "$old"; read_dhw_mode; check_value "$old"
    RECOVERY=(); pass 'I: dhw-mode'
}
# J: only lower the existing limit by one degree, then restore it. The
# operator must explicitly approve the original limit as appropriate.
test_flow() {
    local old new
    read_flow; old=$VALUE
    if ((old <= 20 || old > 90)); then skip 'J: flow limit outside reversible CLI range'; return; fi
    new=$((old-1))
    if ! approve "J: maximum flow limit $old -> $new -> $old C. Approve only if both limits are suitable for the installation."; then skip 'J: declined'; return; fi
    RECOVERY=("sudo $CMD -s flow-read" "sudo $CMD -w -F $old max-flow $old")
    write_cmd -F "$old" max-flow "$new"; read_flow; check_value "$new"
    write_cmd -F "$old" max-flow "$old"; read_flow; check_value "$old"
    RECOVERY=(); pass 'J: max-flow'
}
log "EMS remaining tests; daemon PID=$PID; no simultaneous EMS commands or RC310 parameter changes."
log 'Keep emsSerio -a -w; each write needs ACK and separate readback. A-C are not repeated.'
log 'Wait for normal heating operation before testing. On uncertainty, stop and inspect before restoration.'
# First exercise the journal correlation without writing anything.
read_value 10 02 0 8 0 identify
log 'Read-only preflight OK.'
test_temp D comfort 2
test_temp E eco 4
test_hc_modes
test_dhw_mode
test_flow
log "Finished: $PASS groups passed, $SKIP groups skipped (5 groups total)."
((SKIP == 0)) || exit 2
