# Changelog

Versions follow [Semantic Versioning](https://semver.org).

## [0.1.1] - 2026-12-22

Fixes, mostly for when something goes wrong.

- A port that is held off no longer turns on for good when reading its power state fails
  once.
- `DISC` is no longer sent again when only its result could not be read. A second one
  during a cut turns the port on.
- Wrong usage, such as `off 0`, gives exit code 2 also when the daemon is not running.
- The daemon starts turning a port back on as soon as the time of `off SECONDS` is up,
  not up to a second later. Power still returns about a second after that.
- The daemon no longer wakes up every second while all ports are on.
- The log says when the port controller cannot be read.
- `install.sh` stops with an error if another unplugd daemon is still running, instead of
  reporting success.
- Error messages keep the first error when unlocking `DISC` fails too.

Tested on the same Mac as 0.1.0. The handling of failed commands and readings is tested on
simulated ports only.

## [0.1.0] - 2026-12-22

First release.

- Turn the built-in USB-C ports of Apple silicon MacBooks off and on with `on`,
  `off [SECONDS]`, `toggle`, `status` and `ports`.
- JSON output, defined exit codes and a Unix socket for scripts and apps.
- Ports that charge the Mac, or carry data or video, are refused.
- Every power cut has a hardware timer of at most 255 seconds; the daemon renews it.

Tested on one Mac: MacBook Pro 14-inch, M1 Pro (MacBookPro18,3), macOS 26.5.1.

[0.1.1]: https://github.com/mlshvsk/unplugd/releases/tag/v0.1.1
[0.1.0]: https://github.com/mlshvsk/unplugd/releases/tag/v0.1.0
