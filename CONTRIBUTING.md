# Contributing

The most useful contribution is a report from a Mac that is not in the README's
"Supported Macs" list. Open an issue with the "Mac report" template.

## Changing the code

    make && make test     # simulated ports, touches no hardware, about 10 s
    ./test/live.sh        # real port: needs the installed service; cuts power for real

- `make test` must pass. Add a check to `test/fake.sh` for anything you fix or add.
- Say in the pull request whether you ran `live.sh`, and on which Mac.
- Behaviour of the real chip belongs in `docs/research.md`, with its source or the
  measurement behind it.

These safety rules are not up for change without a very good reason:

- Never send DISC with a timer of 0: every cut must end by itself.
- Never switch a port that charges the Mac or carries data or video.
- Send no commands except DISC and LOCK. Never write firmware or configuration.

Contributions are accepted under the project's license, Apache-2.0.
