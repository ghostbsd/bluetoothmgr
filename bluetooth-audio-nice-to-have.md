# Bluetooth audio in ghostbsd-src: nice to have

Things that are not written yet. Listed on 2026-12-12.

## virtual_oss

| Item | What it gives |
|---|---|
| Accept a stream the speaker starts | Headsets that call the PC reconnect by themselves. A2DP requires it of a source. |
| `-y` with negative values | The user latency can go both ways |
| Delay reports in the AAC setup | A build with AAC gets the speaker's real delay |
| Try again without delay reporting | Covers a speaker that offers it and then refuses the setup |
| AVRCP | Pause, next and volume from the speaker's buttons |
| LE Audio | The new low energy audio, with the LC3 codec |
| Fast switch back at power off | Sound returns to the PC speakers in about a second. A patch exists and is uncommitted. |

## sdpd

| Item | What it gives |
|---|---|
| A2DP 1.4 in the source record | The current version. Waits for "accept a stream the speaker starts". |
| A2DP version set by the caller | The number is no longer fixed in sdpd's code |
| A2DP version in the sink record | It still says 1.0. Only matters when the PC acts as a speaker. |

## Kernel, Bluetooth

| Item | What it gives |
|---|---|
| Record the real role on an accepted link | The connection list shows `SLAV` when the PC is the follower. Display only. |
| Dead incoming link with one headset | Unknown cause. May be the headset, not FreeBSD. |

## Packaging

| Item | What it gives |
|---|---|
| `virtual_oss_bluetooth` built with libav | AAC for GhostBSD users |

## Notes

- A2DP 1.4 adds only optional codecs over 1.3. Source: A2DP 1.4.1, section 1.4.1.1.
- The source must support starting a stream and accepting one. Source: A2DP 1.4.1, section 5, tables 5.1 and 5.2.
- A speaker that calls the PC asks to open L2CAP PSM 25. Nothing listens today, so the PC refuses.
- A speaker also asks for the AVRCP record `0x110c` and for L2CAP PSM 23. Both are refused today.
