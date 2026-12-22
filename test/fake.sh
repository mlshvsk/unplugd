#!/bin/bash
# Checks the commands and the service on a simulated port. Touches no hardware.
# The parts are independent and run side by side, each with its own service.
#
# The simulated Mac has ports 1 to 3 and is charging from port 2. To change it, set:
#   UNPLUGD_FAKE_SOCKET=PATH     where the service listens
#   UNPLUGD_FAKE_CUT=SECONDS     a cut is already running when a port is first used
#   UNPLUGD_FAKE_LOCKED=1        DISC is refused until LOCK is sent with the right key
#   UNPLUGD_FAKE_SINK=1          the controller says that the port is receiving power
#   UNPLUGD_FAKE_TRANSPORT=NAME  the ports are in use for this, such as DisplayPort
#   UNPLUGD_FAKE_NO_OPEN=1       the controller cannot be opened
#   UNPLUGD_FAKE_NO_READ=1       its mode cannot be read
#   UNPLUGD_FAKE_LENGTH=SECONDS  length of a cut, instead of 2
#   UNPLUGD_FAKE_FAIL=PLAN       one letter for each command, DISC or LOCK, sent to a port:
#                                x = the call fails, ! = the chip does not know the command,
#                                c or d = it works, but reading CMD1 or DATA1 fails,
#                                l = it is lost, and reading CMD1 fails,
#                                anything else = it works, as do all commands after the last
#   UNPLUGD_FAKE_POWER_FAIL=PLAN the same for each reading of the power state, x = it fails
cd "$(dirname "$0")/.." || exit 1
P="build/unplugd --fake"

expect() { # expect EXIT TEXT ARGS...
  local code=$1 want=$2; shift 2; local got rc; got=$($P "$@" 2>&1); rc=$?
  if [[ $rc = "$code" && $got == *"$want"* ]]; then echo "pass: $*  -> $rc $got"
  else echo "FAIL: $*  -> $rc $got (wanted $code $want)"; fails=1; fi; }
start() { # start NAME: returns once the service answers, after 10 s at most
  $P serve >"$DIR/$1.log" & pid=$!; trap 'kill $pid 2>/dev/null' EXIT
  for ((t = 0; t < 100; t++)); do grep -q ready "$DIR/$1.log" && return; sleep 0.1; done; }

part_commands() {
  expect 3 "not running" status
  expect 2 usage off 0               # wrong usage is noticed without the service too
  expect 2 usage --port 1 ports
  start commands
  expect 1 "already running" serve
  expect 0 on on                     # already on: must not blink
  expect 0 off off
  expect 0 off off                   # repeated off is harmless
  expect 0 on on
  for i in 1 2 3; do expect 0 off off; expect 0 on on; done   # "on" must not answer too early
  expect 0 off toggle
  expect 0 on toggle
  for bad in 0 -1 86401 5x; do expect 2 usage off "$bad"; done
  expect 2 usage nonsense
  expect 2 usage off ""              # an unset variable must not mean "for good"
  expect 2 usage off --port ""
  expect 2 usage off --port=
  expect 2 usage off "5 6"
  expect 2 '{"ok":false' off "" --json
  expect 0 on status
  expect 0 usage --help
  expect 0 "unplugd $(sed -n 's/^## \[\(.*\)\].*/\1/p' CHANGELOG.md | head -1)" --version
  expect 0 '"port":1,' status --port=1 --json
  $P off >/dev/null; kill $pid; wait $pid 2>/dev/null
  expect 3 "not running" status
  expect 3 '{"ok":false,"error":"the service is not running"}' status --json; }

part_ports() { # simulated Mac: ports 1-3, port 2 is charging it
  start ports
  expect 0 off off                   # no --port: the default, 3
  expect 0 '"port":3,"state":"off"' --json status
  expect 0 on status --port 1        # others are untouched
  expect 0 off --port 1 off 60
  expect 0 on on --port 3
  expect 0 off status --port 1
  expect 1 "refused: the Mac is charging" off --port 2
  expect 0 on status --port 2
  expect 1 "no USB-C port 4" off --port 4
  for bad in 0 x 10; do expect 2 usage off --port "$bad"; done
  expect 2 usage off 5 6
  expect 2 usage on 5
  expect 2 usage status --port
  expect 2 usage ports --port 1
  expect 0 "2  on   in use, cannot be switched: the Mac is charging" ports
  # turning port 3 off and on must not disturb a held port 1
  $P off --port 1 >/dev/null; local seen=0
  for i in 1 2 3; do $P off >/dev/null; [ "$($P status --port 1)" = off ] || ((seen++)); $P on >/dev/null; [ "$($P status --port 1)" = off ] || ((seen++)); done
  echo "port 1 held while port 3 switched, samples with power: $seen"
  ! grep "port 1: cut renewed" "$DIR/ports.log" | grep -q "seen: yes" && [ $seen = 0 ] || { echo "FAIL: port 1 disturbed"; fails=1; }; }

part_timer() {
  start timer
  expect 0 '"seconds_left":3' --json off 3
  sleep 5
  expect 0 '"state":"on","wanted":"on"' --json status; }

part_hold() { # stay off across several cuts
  start hold; $P off >/dev/null; local blips=0 n
  for ((i = 0; i < 70; i++)); do [ "$($P status)" = off ] || ((blips++)); sleep 0.1; done
  n=$(grep -c renewed "$DIR/hold.log")
  echo "held off 7 s: $n renewals, $blips samples with power"
  [ "$n" -ge 2 ] && [ $blips -le 2 ] || { echo "FAIL: did not hold"; fails=1; }; }

part_busy() { # constant requests must not hold up the renewals
  start busy; $P off >/dev/null; local n pollers=() end=$((SECONDS + 7))
  for i in 1 2 3 4 5 6; do (while [ $SECONDS -lt $end ]; do $P status >/dev/null 2>&1; done) & pollers+=($!); done
  wait "${pollers[@]}"; n=$(grep -c renewed "$DIR/busy.log")
  echo "busy for 7 s: $n renewals"
  [ "$n" -ge 2 ] || { echo "FAIL: requests held up the renewals"; fails=1; }; }

part_crash() { # the service starts while a cut from before a crash is still running
  export UNPLUGD_FAKE_CUT=8; start crash; local blips=0
  expect 0 off off --port 1          # keeps it off, also when the old cut ends
  expect 0 off status
  sleep 1.5; expect 0 off status     # asking must not turn it on
  expect 0 on on
  for ((i = 0; i < 70; i++)); do [ "$($P status --port 1)" = off ] || ((blips++)); sleep 0.1; done
  echo "port 1 held past the old cut, samples with power: $blips"
  [ $blips -le 2 ] || { echo "FAIL: did not hold"; fails=1; }; }

part_crash_toggle() {
  export UNPLUGD_FAKE_CUT=30; start crash_toggle
  expect 0 on toggle
  expect 0 off toggle; }

part_socket() { # talking to the socket directly
  start socket; local got
  say() { nc -w 3 -U "$UNPLUGD_FAKE_SOCKET"; }
  check() { [[ $got == *"$1"* ]] && echo "pass: $2 -> $got" || { echo "FAIL: $2 -> $got (wanted $1)"; fails=1; }; }
  got=$(echo "status --port 1" | say); check '"port":1,"state":"on"' "one line"
  got=$({ printf "off 6"; sleep 0.3; echo "00"; } | say); check '"seconds_left":600' "a line in two pieces"
  for bad in "off 0" "on 5" "off 5 6" "off --port" "--port 1" ports serve "" \
             "1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2"; do
    got=$(echo "$bad" | say); check '"error":"use: status' "a wrong line, '$bad'"; done
  $P on >/dev/null
  got=$({ printf "off 6"; sleep 2; } | say); check "no complete line" "an unfinished line"
  got=$(printf 'off%80s5\n' "" | say); check "too long" "a long line"
  expect 0 '"wanted":"on"' status --json; }

part_one_second() { # must last a whole second, whenever it starts
  start one_second; local i a b ms
  now() { perl -MTime::HiRes=time -e 'printf "%d", time * 1000'; }
  for i in 1 2 3; do
    a=$(now); expect 0 off off 1
    while [[ $($P status --json) == *'"wanted":"off"'* ]]; do sleep 0.02; done
    b=$(now); ms=$((b - a)); echo "off 1 lasted $ms ms"
    [ $ms -ge 1000 ] || { echo "FAIL: too short"; fails=1; }
    $P on >/dev/null; sleep 0.3
  done; }

part_retry() { # one failed attempt each way (DISC, LOCK, DISC again) is tried again
  export UNPLUGD_FAKE_FAIL=x.!.x.!; start retry
  expect 0 off off
  expect 0 on on
  [ "$(grep -c "command failed" "$DIR/retry.log")" = 2 ] || { echo "FAIL: log"; fails=1; }; }

part_failure() { # commands keep failing: report it, do not flood, do not cut later
  export UNPLUGD_FAKE_FAIL; UNPLUGD_FAKE_FAIL=$(printf 'x%.0s' {1..60}); start failure
  expect 1 "IOReturn 0xe00002bc" off
  sleep 2; expect 0 '"state":"on","wanted":"on"' status --json
  [ "$(grep -c "command failed" "$DIR/failure.log")" = 1 ] || { echo "FAIL: log"; fails=1; }; }

part_both_errors() { # the first error must not be lost
  export UNPLUGD_FAKE_FAIL; UNPLUGD_FAKE_FAIL=$(printf 'x!%.0s' {1..30}); start both_errors
  expect 1 "DISC: IOReturn 0xe00002bc; LOCK: controller rejected it (CMD1 0x444d4321)" off; }

unconfirmed() { # unconfirmed NAME LETTER: DISC works, but its result cannot be read
  export UNPLUGD_FAKE_FAIL=$2$2 UNPLUGD_FAKE_LENGTH=20; start "$1"; local n
  expect 0 off off
  sleep 1; expect 0 off status
  expect 0 on on                     # must end the cut early all the same
  n=$(grep -c "chip received" "$DIR/$1.log") # twice in a row would turn the port on
  [ "$n" = 2 ] || { echo "FAIL: $n commands, wanted 2"; fails=1; }; }
part_unconfirmed_cmd1() { unconfirmed unconfirmed_cmd1 c; }
part_unconfirmed_data1() { unconfirmed unconfirmed_data1 d; }

part_lost() { # not confirmed, and it did not work either: send it again
  export UNPLUGD_FAKE_FAIL=l.l UNPLUGD_FAKE_LENGTH=20; start lost
  expect 0 off off
  expect 0 on on; }

part_power_unreadable() { # never cut without knowing, but do not give up on a held port
  export UNPLUGD_FAKE_POWER_FAIL=.x; start power_unreadable
  expect 0 off off
  sleep 3; expect 0 '"state":"off","wanted":"off"' status --json
  grep -q "cannot read whether" "$DIR/power_unreadable.log" || { echo "FAIL: log"; fails=1; }; }

part_power_never() {
  export UNPLUGD_FAKE_POWER_FAIL; UNPLUGD_FAKE_POWER_FAIL=$(printf 'x%.0s' {1..60}); start power_never
  expect 1 "cannot read whether the port is receiving power" off
  expect 0 '"state":"on","wanted":"on"' status --json
  ! grep "chip received" "$DIR/power_never.log" || { echo "FAIL: a command was sent"; fails=1; }; }

part_locked() { # DISC is locked: unlock it without reporting a failure
  export UNPLUGD_FAKE_LOCKED=1; start locked
  expect 0 off off
  expect 0 on on
  ! grep "command failed" "$DIR/locked.log" || { echo "FAIL: log"; fails=1; }; }

part_sink() { # the controller's own reading protects a port that macOS says is free
  export UNPLUGD_FAKE_SINK=1; start sink
  expect 1 "refused: port is receiving power" off
  expect 0 '"state":"on","wanted":"on"' status --json; }

part_transport() { # a port that carries data or video
  export UNPLUGD_FAKE_TRANSPORT=DisplayPort; start transport
  expect 1 "refused: port is in use for DisplayPort" off
  expect 0 '"state":"on","wanted":"on"' status --json
  expect 0 "3  on   in use, cannot be switched: port is in use for DisplayPort" ports; }

part_quotes() { # odd names must not break the JSON
  export UNPLUGD_FAKE_TRANSPORT='a"b\c'; start quotes
  expect 1 'port is in use for a"b\c' off
  expect 0 '"blocked":"port is in use for a\"b\\c","error":null}' status --json; }

part_deadline() { # a timed off ends on time, also when something else woke the service
  export UNPLUGD_FAKE_LENGTH=20; start deadline; local a ms
  now() { perl -MTime::HiRes=time -e 'printf "%d", time * 1000'; }
  a=$(now); expect 0 off off 3; sleep 0.8; expect 0 off status
  for ((t = 0; t < 300; t++)); do grep -q "time is up" "$DIR/deadline.log" && break; sleep 0.02; done
  ms=$(($(now) - a)); echo "off 3 ended after $ms ms"
  [ $ms -ge 2950 ] && [ $ms -le 3500 ] || { echo "FAIL: not on time"; fails=1; }; }

part_stop() { # must end at once, also while it has nothing to do
  start stop; expect 0 on status; sleep 0.5; kill $pid
  for ((t = 0; t < 20; t++)); do kill -0 $pid 2>/dev/null || break; sleep 0.1; done
  [ $t -lt 20 ] && grep -q "stopped" "$DIR/stop.log" || { echo "FAIL: still running"; fails=1; }; }

part_no_read() {
  export UNPLUGD_FAKE_NO_READ=1; start no_read
  expect 1 "cannot read the port controller" off
  expect 0 '"state":"unknown","wanted":"on","plugged":null' status --json
  [ "$(grep -c "port 3: cannot read" "$DIR/no_read.log")" = 1 ] || { echo "FAIL: log"; fails=1; }
  ! grep "chip received" "$DIR/no_read.log" || { echo "FAIL: a command was sent"; fails=1; }; }

part_no_open() { # Apple's interface is gone, for example after an update
  export UNPLUGD_FAKE_NO_OPEN=1; start no_open
  expect 1 "cannot open the port controller" off
  expect 1 "cannot open the port controller" ports; }

DIR=$(mktemp -d); trap 'rm -rf "$DIR"' EXIT; pids=()
for part in commands ports timer hold busy crash crash_toggle socket one_second retry failure both_errors \
  unconfirmed_cmd1 unconfirmed_data1 lost power_unreadable power_never locked sink transport \
  quotes deadline stop no_read no_open; do
  (fails=0; export UNPLUGD_FAKE_SOCKET="$DIR/$part.sock"; part_$part; exit $fails) >"$DIR/$part.out" 2>&1 & pids+=($!)
done
bad=0; for p in "${pids[@]}"; do wait "$p" || bad=1; done
cat "$DIR"/*.out
[ $bad = 0 ] && echo "ALL PASSED"; exit $bad
