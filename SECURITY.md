# Security

unplugd's service runs as root and listens on `/var/run/unplugd.sock`. Only the user
who installed it, and root, may connect. Any program running as that user can switch
the ports; that is intended.

Please report anything that lets someone else control the ports, or that makes the
service do more than switch them, privately: use "Report a vulnerability" under this
repository's Security tab. Please do not open a public issue for it.

Only the latest version gets fixes.
