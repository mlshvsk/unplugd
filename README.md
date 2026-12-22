# unplugd

Turn a MacBook's own USB-C ports off and on from a script or app, as if you had
pulled the cable.

```console
$ unplugd off
off
$ unplugd on
on
```

It is meant for things that only draw power, such as a lamp or a fan. A port that
charges the Mac, or carries data or video, is refused.

> [!WARNING]
> unplugd uses an undocumented Apple interface and runs a small service as root. Use
> it at your own risk. It is not affiliated with Apple.

## Will it work on my Mac?

| Mac | Status |
| --- | --- |
| MacBook Pro 14-inch, M1 Pro (MacBookPro18,3), macOS 26.5.1 | Tested |
| Other Apple silicon MacBooks | Probably; [reports are welcome](CONTRIBUTING.md) |
| Apple silicon desktops | Untested |
| Intel Macs | Not supported |

## Install

You need Apple's command line tools (`xcode-select --install`). In a copy of this
repository, run:

```bash
make && make test
```

```bash
sudo ./install.sh
```

This makes port 3 the default. To choose another, add its number:
`sudo ./install.sh 1`.

To check it on real hardware, plug in a lamp and watch it for about 20 seconds
(add a port number if it is not on port 3):

```bash
./test/live.sh
```

To update, run the first two commands again. To remove everything:

```bash
sudo ./uninstall.sh
```

## Find your port number

Run `unplugd ports`, plug something in, and run it again. The port that changes to
"in use" is the one. On a 14-inch MacBook Pro (2021), port 3 is on the right, next
to HDMI.

```console
$ unplugd ports
1  on   empty
2  on   empty
3  on   in use
```

## Commands

| Command | What it does |
| --- | --- |
| `unplugd on` | Turn the port on |
| `unplugd off` | Turn it off until told otherwise |
| `unplugd off 600` | Turn it off for 600 seconds, then on (1 to 86400) |
| `unplugd toggle` | Switch to the other state |
| `unplugd status` | Print `on` or `off` |
| `unplugd ports` | List the ports and whether each can be switched |

| Option | What it does |
| --- | --- |
| `--port N` | Use port N instead of the default |
| `--json` | Print JSON, including errors |

Commands need no password and return once the port has really changed, or fail after
about 5 seconds. Each port is independent. If several programs use the same port,
the last command wins.

## Stop and start the service

unplugd runs in the background from the moment you install it, and starts again
whenever the Mac does. It leaves your ports alone until you send a command.

To stop it until the next restart (ports that are off come back on):

```bash
sudo launchctl bootout system/local.unplugd
```

To start it again sooner:

```bash
sudo launchctl bootstrap system /Library/LaunchDaemons/local.unplugd.plist
```

## Use it from a script

Check the exit code:

| Code | Meaning |
| --- | --- |
| 0 | Done |
| 1 | Failed; the reason is on stderr |
| 2 | Wrong usage |
| 3 | The service is not running |

With `--json`, the answer is one line on stdout, whether it worked or not:

```console
$ unplugd off 600 --port 1 --json
{"ok":true,"port":1,"state":"off","wanted":"off","plugged":null,"seconds_left":600,"blocked":null,"error":null}
```

| Field | Value |
| --- | --- |
| `ok` | Whether the request worked |
| `port` | The port number |
| `state` | What the port is now: `on`, `off` or `unknown` |
| `wanted` | What it was last told to be: `on` or `off` |
| `plugged` | Whether something is attached; `null` if that cannot be known, as while the port is off |
| `seconds_left` | Time until it turns on again, or `null` if no timer is set |
| `blocked` | Why the port cannot be switched, or `null` |
| `error` | What went wrong, or `null` |

If the request never reached a port, only `ok` and `error` are present.
`unplugd ports --json` prints one such line per port.

### Without the command

Send the same words as one line to the Unix socket `/var/run/unplugd.sock`, and read
one line of JSON back. End the line with a newline. Everything works except `ports`.

```bash
echo "off 600 --port 1" | nc -U /var/run/unplugd.sock
```

## Good to know

- **Everything on the port loses power**, including whatever is behind a hub.
- **The port comes back by itself if something breaks.** The hardware allows a cut of
  at most 255 seconds, so the service starts a new one about every 4 minutes. If the
  service dies, the port is on again within 255 seconds.
- **Renewing a cut should not be visible.** No power was seen in between when this was
  measured, once. The log, `/var/log/unplugd.log`, records it for every renewal.
- **Sleep probably turns the port on.** A sleeping Mac cannot renew a cut, so expect
  power to return within 255 seconds. This is not tested.
- **After a restart** all ports are on.
- **Only the user who installed it, and root, can use it.**
- **A macOS update may break it.**

[docs/research.md](docs/research.md) explains how it works and where each fact comes
from.

## Contributing, security and license

- Contributions, above all reports from other Macs: [CONTRIBUTING.md](CONTRIBUTING.md)
- Security problems: [SECURITY.md](SECURITY.md)
- License: [Apache-2.0](LICENSE). The interface to Apple's plug-in is based on work by
  osy86 and the Asahi Linux project; see [NOTICE](NOTICE).
