---
name: Mac report
about: Tell us whether unplugd works on your Mac
title: "Mac report: "
---

- Model (`sysctl -n hw.model`):
- macOS version (`sw_vers -productVersion`):
- unplugd commit (`git rev-parse --short HEAD`):
- What was plugged in, and which side and position the port is on:

Output of `unplugd ports`:

Output of `./test/live.sh PORT` (this cuts power to that port for real):

Did the device really lose power, and come back?
