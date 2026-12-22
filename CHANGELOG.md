# Changelog

Versions follow [Semantic Versioning](https://semver.org).

## [0.1.0] - 2026-12-22

First release.

- Turn the built-in USB-C ports of Apple silicon MacBooks off and on with `on`,
  `off [SECONDS]`, `toggle`, `status` and `ports`.
- JSON output, defined exit codes and a Unix socket for scripts and apps.
- Ports that charge the Mac, or carry data or video, are refused.
- Every power cut has a hardware timer of at most 255 seconds; the daemon renews it.

Tested on one Mac: MacBook Pro 14-inch, M1 Pro (MacBookPro18,3), macOS 26.5.1.

[0.1.0]: https://github.com/mlshvsk/unplugd/releases/tag/v0.1.0
