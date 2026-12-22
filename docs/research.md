# How it works, and where each fact comes from

- Each USB-C port on this Mac (MacBookPro18,3, macOS 26.5.1) has its own port
  controller, reached through Apple's `AppleHPMLib.plugin` (3.4.4). It needs root.
  The Read, Write and Command positions in its function table were checked against
  the plug-in's own exported symbols.
- The plug-in's UUIDs, argument order and unlock key (first four letters of the
  board name) come from the Asahi Linux project's `macvdmtool`.
- `DISC` is documented by TI for this controller family (SLVUBH2B, section 4.5.1):
  it acts as if the port were unplugged and turns its power switches off. One byte
  gives the seconds until it reconnects; 0 means never. Apple's chip runs Apple's
  own firmware, so TI's text is a guide, not a guarantee.

`jason5545/usbc-replug` was read during earlier research and uses the same
command. It was not installed or run, and its code is not used here.

## Safety choices

- Never sends 0, so every cut ends by itself (255 s at most).
- Refuses any port that charges the Mac or carries video or data.
- Sends only DISC, and LOCK to unlock it. No firmware or configuration writes.
- Only the user who installed it (and root) can talk to the service.

## Measured on this Mac, 2026-12-22 (results/)

The files in `results/` were recorded with earlier versions of the tool, so their
format differs from today's output. In the `live` file, parts 2 and 4 show the
attempt to extend a running cut, which failed; `hold` shows the method now used.

- A 3 s cut turned the port off and it came back by itself.
- A DISC sent while a cut is running turns the port back on within about 0.6 s, so
  cuts cannot be extended. The service waits for one to end before the next.
- STATUS bits 21:20 (VBUS level in TI's manual) read 0 with the lamp lit, so they
  are not used. Bits 9:8 (5 V switch) read "on" when powered and "off" when cut.
- Held off 270 s across one renewal: no power was seen on the 5 V switch, checked
  about every 10 ms by the service around the renewal. Measured by the
  controller's own reading, not with a meter.
- Two later holds of 300 s, with one renewal each, gave the same result. The port
  read "off" in every sample, taken about twice a second (556 and 531 samples).
