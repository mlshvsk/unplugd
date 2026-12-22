#!/bin/bash
# Removes everything install.sh added. The ports are left on. Run: sudo ./uninstall.sh
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
BIN=/Library/PrivilegedHelperTools/unplugd
launchctl bootout system/io.github.mlshvsk.unplugd 2>/dev/null
[ "$(readlink /usr/local/bin/unplugd)" = "$BIN" ] && rm -f /usr/local/bin/unplugd
rm -f "$BIN" /Library/LaunchDaemons/io.github.mlshvsk.unplugd.plist /var/log/unplugd.log
echo removed
