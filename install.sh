#!/bin/bash
# Installs unplugd and its background service. Run: sudo ./install.sh [DEFAULT_PORT]
set -euo pipefail
cd "$(dirname "$0")"
[ "$(id -u)" = 0 ] && [ -n "${SUDO_UID:-}" ] || { echo "run with sudo"; exit 1; }
PORT=${1:-3}; ID=io.github.mlshvsk.unplugd; LINK=/usr/local/bin/unplugd
BIN=/Library/PrivilegedHelperTools/unplugd; PLIST=/Library/LaunchDaemons/$ID.plist
[[ $PORT =~ ^[1-9]$ ]] || { echo "the port must be a number, like 3"; exit 1; }
[ -x build/unplugd ] || { echo "run make first"; exit 1; }
[ ! -e $LINK ] || [ "$(readlink $LINK)" = "$BIN" ] || { echo "$LINK is something else"; exit 1; }

launchctl bootout system/$ID 2>/dev/null || true
for _ in {1..50}; do launchctl print system/$ID >/dev/null 2>&1 || break; sleep 0.2; done
# Any other service would keep the new one from starting, and answer in its place.
for _ in {1..50}; do # exit code 3: not running
  rc=0; build/unplugd status >/dev/null 2>&1 || rc=$?
  [ $rc != 3 ] || break; sleep 0.2
done
[ $rc = 3 ] || { echo "another unplugd service is still running, stop it first"; exit 1; }
# The service runs as root, so its program must not be writable by the user.
DIR=$(dirname "$BIN")
[ -d "$DIR" ] || install -d -o root -g wheel -m 1755 "$DIR"
install -o root -g wheel -m 755 build/unplugd "$BIN"
mkdir -p /usr/local/bin; ln -sf "$BIN" $LINK
sed -e "s/@PORT@/$PORT/" -e "s/@UID@/$SUDO_UID/" service.plist > "$PLIST"
chown root:wheel "$PLIST"; chmod 644 "$PLIST"
launchctl bootstrap system "$PLIST"
for _ in {1..50}; do # exit code 3: not running yet
  rc=0; $LINK status >/dev/null 2>&1 || rc=$?
  [ $rc = 3 ] || break; sleep 0.2
done
echo "installed, default port $PORT"
$LINK ports || { echo "the service does not work, see /var/log/unplugd.log"; exit 1; }
$LINK status >/dev/null || echo "choose another default port: sudo ./install.sh N"
