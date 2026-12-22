# unplugd

[![test](https://github.com/mlshvsk/unplugd/actions/workflows/test.yml/badge.svg)](https://github.com/mlshvsk/unplugd/actions/workflows/test.yml)

A macOS daemon and CLI that switch power on the built-in USB-C ports of Apple silicon
MacBooks, by sending the USB-C port controller a simulated disconnect.

```console
$ unplugd off
off
$ unplugd on
on
```

- One C file with no third-party dependencies; the same binary is client and daemon.
- JSON output, defined exit codes and a Unix socket for scripts and apps.
- Fail-safe: every power cut has a hardware timer of at most 255 seconds.
- Made for power-only devices, such as a lamp or a fan. Ports that charge the Mac or
  carry data or video are refused.

> [!WARNING]
> unplugd uses an undocumented Apple interface and runs a daemon as root. Use it at
> your own risk. It is not affiliated with Apple.

**Contents:** [Supported Macs](#supported-macs) · [Installation](#installation) ·
[Usage](#usage) · [Scripting interface](#scripting-interface) ·
[Architecture](#architecture) · [Limitations](#limitations) ·
[Operations](#operations) · [Development](#development)

## Supported Macs

| Mac | Status |
| --- | --- |
| MacBook Pro 14-inch, M1 Pro (MacBookPro18,3), macOS 26.5.1 | Tested |
| Other Apple silicon MacBooks | Expected to work; [reports are welcome](CONTRIBUTING.md) |
| Apple silicon desktops | Untested |
| Intel Macs | Not supported |

## Installation

Requires Apple's command line tools (`xcode-select --install`). Build and test from a
clone of this repository:

```bash
make && make test
```

Then install the binary and the launchd service:

```bash
sudo ./install.sh
```

The default port is 3. Pass a number to choose another: `sudo ./install.sh 1`.

To verify on real hardware, plug in a lamp and watch it for about 20 seconds. Add the
port number if it is not on port 3:

```bash
./test/live.sh
```

To upgrade, update your clone and repeat the build and install steps. Changes are
listed in [CHANGELOG.md](CHANGELOG.md). To uninstall:

```bash
sudo ./uninstall.sh
```

## Usage

```text
unplugd <command> [--port N] [--json]
```

| Command | Description |
| --- | --- |
| `on` | Turn the port on |
| `off` | Turn the port off until told otherwise |
| `off SECONDS` | Turn the port off for 1 to 86400 seconds, then on |
| `toggle` | Switch to the other state |
| `status` | Print `on` or `off` |
| `ports` | List all ports and whether each can be switched |

| Option | Description |
| --- | --- |
| `--port N` | Use port N (1 to 9) instead of the default; not for `ports` |
| `--json` | Print JSON, including errors |
| `--version` | Print the version |
| `--help` | Print a short summary |

Client commands need no `sudo`. `on`, `off` and `toggle` block until the controller
reports the new state, and fail after about 5 seconds. Ports are independent. If
several clients use the same port, the last command wins.

### Finding a port number

Run `unplugd ports` before and after plugging something in. The port that changes to
`in use` is the one. On a 14-inch MacBook Pro (2021), port 3 is on the right, next to
HDMI.

```console
$ unplugd ports
1  on   empty
2  on   empty
3  on   in use
```

## Scripting interface

### Exit codes

| Code | Meaning |
| --- | --- |
| 0 | Success |
| 1 | Failure; the reason is on stderr, or in `error` with `--json` |
| 2 | Invalid usage |
| 3 | The daemon is not running |

### JSON output

With `--json`, the result is one line on stdout, for success and failure alike:

```console
$ unplugd off 600 --port 1 --json
{"ok":true,"port":1,"state":"off","wanted":"off","plugged":null,"seconds_left":600,"blocked":null,"error":null}
```

| Field | Type | Description |
| --- | --- | --- |
| `ok` | boolean | Whether the request succeeded |
| `port` | number | Port number |
| `state` | string | Actual state: `on`, `off` or `unknown` |
| `wanted` | string | Requested state: `on` or `off` |
| `plugged` | boolean or null | Whether something is attached; `null` if unknown, as while the port is off |
| `seconds_left` | number or null | Time until the port turns on; `null` if no timer is set |
| `blocked` | string or null | Why the port cannot be switched |
| `error` | string or null | What went wrong |

If a request never reaches a port, only `ok` and `error` are present.
`unplugd ports --json` prints one object per line, one for each port.

### Socket protocol

The daemon listens on the Unix stream socket `/var/run/unplugd.sock`. Each connection
carries one request and one reply:

- **Request:** a command as in the CLI, such as `off 600 --port 1`, ending in a newline.
  It must fit in 64 bytes, newline included, and arrive within 1 second.
- **Reply:** one line of JSON, as above.

`ports` is not available here: the CLI builds it from one `status` request per port.

```bash
echo "off 600 --port 1" | nc -U /var/run/unplugd.sock
```

## Architecture

```text
unplugd CLI, scripts, apps          run as the installing user
        |
        |  /var/run/unplugd.sock    one request line, one JSON reply
        v
unplugd serve                       launchd daemon, runs as root
        |
        |  AppleHPMLib.plugin       Apple's undocumented IOKit plug-in
        v
USB-C port controller               one per port; runs the disconnect timer
```

**Switching.** To cut power, the daemon sends the controller `DISC`, a command that
simulates unplugging the cable. Its argument is the number of seconds until the port
reconnects.

**Holding a port off.** `DISC` lasts at most 255 seconds, and sending it again during a
cut turns the port back on. The daemon therefore waits for each cut to expire and
starts the next one at once. To end a cut early, it replaces it with a 1-second one.

**Failure behavior.** The daemon never sends a timer of 0, which would mean "never
reconnect". If it crashes, the port is on again within 255 seconds. Requested states
are kept in memory only, so a restarted daemon does not resume a cut.

**Safety checks.** Before every cut, the daemon checks that the port is not charging
the Mac and not carrying data or video. It sends no controller commands other than
`DISC` and `LOCK` (to unlock `DISC`), and never writes firmware or configuration.

**Access control.** The socket accepts only root and the user who installed unplugd.
The installed binary is owned by root, so that user cannot replace it.

[docs/research.md](docs/research.md) has the sources and measurements behind this.

## Limitations

- **Everything on the port loses power**, including whatever is behind a hub.
- **Renewal is lightly tested.** Three renewals were measured and no power was seen in
  between, going by the controller's own reading. The log records the result of each.
- **Sleep probably turns the port on.** A sleeping Mac cannot renew a cut, so expect
  power to return within 255 seconds. This is not tested.
- **State does not survive a restart.** All ports are on after the Mac restarts.
- **A macOS update may break it**, because the interface is undocumented.

## Operations

The daemon starts at install and at every boot, and launchd restarts it if it exits. It
leaves the ports alone until it receives a command.

| Item | Location |
| --- | --- |
| Service label | `io.github.mlshvsk.unplugd` |
| Binary | `/Library/PrivilegedHelperTools/unplugd` |
| Command | `/usr/local/bin/unplugd` (symlink to the binary) |
| launchd configuration | `/Library/LaunchDaemons/io.github.mlshvsk.unplugd.plist` |
| Socket | `/var/run/unplugd.sock` |
| Log | `/var/log/unplugd.log` |

Stop it until the next boot (ports that are off come back on):

```bash
sudo launchctl bootout system/io.github.mlshvsk.unplugd
```

Start it again:

```bash
sudo launchctl bootstrap system /Library/LaunchDaemons/io.github.mlshvsk.unplugd.plist
```

## Development

| Command | Description |
| --- | --- |
| `make` | Build `build/unplugd` |
| `make test` | Test the CLI and daemon on simulated ports; touches no hardware |
| `./test/live.sh [PORT]` | Test a real port; needs the installed service and cuts power |
| `make clean` | Remove build output |

| Path | Contents |
| --- | --- |
| [src/unplugd.c](src/unplugd.c) | Client, daemon and simulated controller |
| [service.plist](service.plist) | launchd configuration template |
| [test/](test) | Simulated and live tests |
| [docs/research.md](docs/research.md) | How the interface works, with sources |
| [results/](results) | Recorded hardware measurements |

CI builds with `-Werror` and runs `make test` on macOS. See
[CONTRIBUTING.md](CONTRIBUTING.md) for the contribution rules, and
[SECURITY.md](SECURITY.md) to report a vulnerability.

## License

[Apache-2.0](LICENSE). The interface to Apple's plug-in is based on work by osy86 and
the Asahi Linux project; see [NOTICE](NOTICE).
