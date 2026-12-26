# BluetoothMgr — Specification

Companion to `PLAN.md`. The plan carries the build order. This document carries
the contract, and the platform constraints that contract rests on.

| Part | Scope | Status |
|---|---|---|
| A | On-disk files and operation ordering | **Normative.** Verified against `../ghostbsd-src`. Stable. |
| B | IPC protocol | **Normative.** Fields may be added; existing fields keep their meaning. |
| C | Platform constraints of the base Bluetooth stack | **Normative.** Verified against `../ghostbsd-src` and by measurement. |
| D | Audio | **Draft.** Verified against `../ghostbsd-src`. |
| E | Input devices | **Draft.** Verified against `../ghostbsd-src`. |

---

# Part A — Files and ordering (normative)

## A0. Rules for every file the daemon writes

- **A0.1** Every write must update the existing file in place: write the new
  content into it, truncate it to that length, then `fsync()` it. The file must
  not be replaced. A file that does not exist yet is created with the mode its
  section names.
- **A0.2** Before modifying an existing file, the daemon must copy it to
  `<path>.bak`, preserving mode and ownership, unless `<path>.bak` already
  exists. It must not modify or replace an existing `.bak`.
- **A0.3** The daemon must not edit individual lines with line-oriented or
  regex editing. It must parse the file into a model, modify the model, and
  re-emit the file in full.
- **A0.4** Content the daemon did not write must be preserved, including
  comments, blank lines and ordering.
- **A0.5** The daemon must not write a file if the re-emitted content is
  byte-identical to what is already on disk.
- **A0.6** The daemon must not change the mode or ownership of an existing
  file.

## A1. `/etc/bluetooth/hcsecd.conf`

Owned by `hcsecd`. Mode `0600`.

### A1.1 Accepted grammar

```
device {
        bdaddr  xx:xx:xx:xx:xx:xx ;
        name    "string" ;
        key     0x<hex> | nokey ;
        pin     "string" | nopin ;
}
```

- **A1.1.1** `bdaddr` is only a literal six-octet address, never an alias from
  `/etc/bluetooth/hosts`.
- **A1.1.2** `key` is `0x` followed by hex bytes, or the bare word `nokey`.
- **A1.1.3** `pin` is a double-quoted string, or the bare word `nopin`.
- **A1.1.4** A string is `\".+\"` on a single line.
- **A1.1.5** Comments run from `#` to end of line.

### A1.2 Semantics the generator must respect

- **A1.2.1** The entry with `bdaddr 00:00:00:00:00:00` is the default entry.
  The daemon must not remove, move or alter it unless the user explicitly asks.
- **A1.2.2** The daemon must write at most one block per address. If the file
  holds duplicates, it must keep the first, drop the rest, and should report it
  to the client.
- **A1.2.4** A block must exist for every device BluetoothMgr expects to keep a
  link key for.

### A1.3 Emission

- **A1.3.2** Blocks the daemon writes use the form above, one option per line,
  tab indented.
- **A1.3.3** Blocks the daemon writes are preceded by
  `# managed by bluetoothmgr`. A missing or moved marker must be tolerated.

## A2. `/etc/bluetooth/hosts`

Mode `0644`.

Format, one record per line:

```
BD_ADDR                 Name [ alias0 alias1 ... ]
```

- **A2.1** Fields are whitespace separated. Comments run from `#` to end of
  line.
- **A2.2** An alias must match `[A-Za-z0-9._-]+`. Anything else must be
  transliterated per A7 before being written.
- **A2.3** An alias must be at most 11 characters.
- **A2.4** Aliases must be unique within the file. On collision the daemon must
  append a numeric suffix, truncating the stem as needed to stay within A2.3.
- **A2.5** An alias must not be a string that `bt_aton()` would parse as an
  address.

## A3. `/var/db/hcsecd.keys`

Owned by `hcsecd`.

- **A3.1** The daemon must not read or write this file.

## A4. `/var/db/bluetoothmgr/devices.json`

Ours alone. Directory mode `0700`, file mode `0600`, owner root.

- **A4.1** This file must not contain PINs or link keys.
- **A4.2** The top level must be an object with an integer `version` field.
- **A4.3** The daemon only adds, updates and removes devices in
  `devices.json`.
- **A4.4** When the daemon loads `hcsecd.conf` or `bthidd.conf` and finds a
  device with no entry in `devices.json`, it must import it: mark each block
  the device has as written by BluetoothMgr (A1.3.3, A10.4), keeping its `key`
  and `pin`; add the device to `devices.json`, with `trusted` true for an audio
  or HID device (A6.8); add a hosts alias only when the address has no hosts
  record; then reload `hcsecd` (A8.1) or signal `bthidd` (A8.6) for each file
  that changed. The `hcsecd.conf` default entry (A1.2.1) is not a device.
- **A4.5** An entry with no `trusted` field must count as `trusted` true for an
  audio or HID device, and false for any other device.

## A5. `/var/run/bluetoothmgr.sock`

- **A5.1** A `SOCK_STREAM` Unix domain socket that any local user can connect
  to. A5.3 decides what is served.
- **A5.2** The daemon must `unlink()` a stale socket at startup, and must remove
  it on clean shutdown.
- **A5.3** Every request must be refused unless the peer is root, or the peer
  process belongs to an active GUI session as A9 defines one. After sending the
  refusal the daemon must close the connection. A peer in any active GUI session
  is allowed. The test is on the peer process (A9.4), not its uid. The peer's
  uid and pid come from `getsockopt(LOCAL_PEERCRED)`.
- **A5.4** The daemon must send an event only to the process that opened the
  connection, only while A5.3 still admits it, and only while the connection
  holds a lease: a message from it within the last `BTMGR_LEASE_SEC`. A
  connection without a lease must receive no `state` event and no broadcast.
- **A5.5** For a request, the peer is the process that sent it. The daemon must
  set `LOCAL_CREDS_PERSISTENT` on each accepted socket before its first read and
  take the sender from `sc_pid` and `sc_euid` of the `SCM_CREDS2` message. A
  message without credentials must authorize nothing. Every send must carry the
  `sc_pid` and `sc_euid` of the process that opened the connection; any other
  send must close the connection.

## A6. Pairing sequence

The daemon must perform pairing in exactly this order:

1. Resolve the device name and class. Generate an alias per A2.
2. Write the alias to `/etc/bluetooth/hosts` (A2).
3. Write or update the device's block in `hcsecd.conf`, including the PIN (A1).
4. Reload `hcsecd` (A8.1). Wait for it to complete.
5. Only now issue `Create_Connection`, then on `Connection_Complete` issue
   `Authentication_Requested` for that handle (A6.5).
6. On `Link_Key_Notification`, reload `hcsecd` again so it writes the new key
   to disk.
7. Update `devices.json` (A4).

- **A6.1** The daemon must not issue step 5 before step 3 is done.
- **A6.2** The daemon must not reload `hcsecd` between steps 5 and 6.
- **A6.3** If step 4 fails, the daemon must abort and must not attempt step 5.
- **A6.4** On abort after step 2, the daemon should roll the config back to its
  prior content, and should drop the link step 5 opened.
- **A6.5** Authentication must be requested per link with
  `Authentication_Requested`, not by enabling the adapter's global
  authentication mode.
- **A6.6** The daemon must refuse `pair` for a device that already has a
  connection.
- **A6.7** The daemon must refuse `pair` with `already_paired` for a device that
  already has a block in `hcsecd.conf` or `bthidd.conf`, before writing any
  file.
- **A6.8** In step 7, the daemon must store an audio device or an HID device
  (E1.1) with `trusted` true.
- **A6.9** Between steps 6 and 7, the daemon must run
  `bthidcontrol -a <address> query`. When it prints a block, the daemon must
  write it to `bthidd.conf` (A10) and make `bthidd` re-read it (A8.6).

## A7. Sanitisation of device-supplied strings

- **A7.1** Before a name is written to `hcsecd.conf` as a quoted string, the
  daemon must remove or replace `"`, `\`, newline, and all other control
  characters.
- **A7.2** Before a name becomes an alias in `/etc/bluetooth/hosts`, it must be
  transliterated to `[A-Za-z0-9._-]` with all other bytes replaced by `_`, then
  truncated per A2.3.
- **A7.3** The daemon must not construct any shell command from a
  device-supplied string. An external program, such as the `service` call in
  A8.5, must be run with `posix_spawn()` or `fork()` plus `execve()` with an
  argument vector, never `system()` or `popen()`.
- **A7.4** A name that sanitises to the empty string must fall back to a
  generated alias derived from the address, for example `bt-112233` from the
  last three octets.
- **A7.5** Before a name a device reported is stored or sent to a client, the
  daemon must remove the C1 controls (U+0080 to U+009F) and the bidirectional
  embeddings, overrides and isolates (U+202A to U+202E, U+2066 to U+2069). A
  frontend must remove them again before it shows a name.

## A8. Service control

- **A8.1** To make `hcsecd` re-read its configuration the daemon must send it
  `SIGHUP`. It must not restart `hcsecd`, and must not run
  `service hcsecd reload`.
- **A8.1.1** The daemon must find `hcsecd` by enumerating processes and
  matching the process name.
- **A8.1.2** A match must also require uid 0.
- **A8.1.3** A matched pid must be greater than 1, and a zombie must not count
  as running.
- **A8.2** If `hcsecd` is not running, the daemon must refuse to pair and report
  that as its own error.
- **A8.5** `set_power: false` runs `service bluetooth stop <unit>`, and
  `set_power: true` runs `service bluetooth start <unit>`.
- **A8.5.1** `set_power` must carry `on`. A request without it is `bad_json`.
- **A8.5.2** A `set_power` matching the current state must reply `ok` without
  running anything.
- **A8.5.3** While a power change runs, another `set_power` must be refused with
  `busy`.
- **A8.5.4** `adapter_present` must report whether the USB device is attached,
  and `powered` whether its HCI unit is inited. A stopped stack must report
  `adapter_present` true and `powered` false.
- **A8.5.5** While `powered` is false, `adapter` must carry the address and name
  last read from that device. If none was read, the address must be
  `00:00:00:00:00:00` and the name empty. They must be dropped when the device
  detaches.
- **A8.5.6** While a power change runs, every request other than `get_state`
  must be refused with `busy`.
- **A8.5.7** A power change still running after 60 seconds must be killed
  together with its process group, and its request answered with `timeout`.
  It must count as running until its process has exited.
- **A8.6** To make `bthidd` re-read `bthidd.conf`, the daemon must send it
  `SIGHUP`, found as A8.1.1 to A8.1.3 find `hcsecd`. It must not restart
  `bthidd`. It must do so only after a write that changed `bthidd.conf` (A0.5).

## A9. Permission: who may use BluetoothMgr

- **A9.2** A GUI session is a `USER_PROCESS` record whose `ut_line` or
  `ut_host` is a display: `:` followed by a decimal display number, optionally
  `.` and a screen number. A leading `:` alone is not a display. The test must
  be bounded by the field size.
- **A9.3** A text console login, which has no host, is not a GUI session. A
  record whose `ut_line` begins with `pts/` must not be one, whatever its
  `ut_host`.
- **A9.4** The peer must belong to the session a GUI record names: walking its
  parent chain, either a pid equals the record's `ut_pid` or a `ki_sid` does.
- **A9.5** The daemon must confirm the session process still exists and runs as
  the peer's uid. It must not compare the process's start time with the
  record's `ut_tv`.
- **A9.6** If `/var/run/utx.active` is absent, empty or unreadable, the daemon
  must refuse every request.
- **A9.7** The check must run per request, not once on accept.

## A10. `/etc/bluetooth/bthidd.conf`

Read by `bthidd`. Mode `0644`.

- **A10.1** The block for a device must be the output of
  `bthidcontrol -a <address> query` for that device, unchanged.
- **A10.2** The daemon must not write `/var/db/bthidd.hids`. `bthidd` owns it.
- **A10.3** `remove` must also drop the device's block from this file.
- **A10.4** Blocks the daemon writes are preceded by
  `# managed by bluetoothmgr`. A missing or moved marker must be tolerated.

---

# Part B — IPC protocol

## B1. Transport and framing

- **B1.1** `SOCK_STREAM` over the Unix socket at A5.
- **B1.2** Exactly one JSON object per line, terminated by `\n` (0x0A). No
  embedded literal newlines.
- **B1.3** A line longer than 64 KiB must cause the daemon to close the
  connection without parsing it.
- **B1.4** Encoding is UTF-8. Non-UTF-8 bytes in device names must be replaced
  before emission, per A7.

## B2. Handshake

On accept, the daemon must send exactly one greeting before anything else:

```json
{"event": "hello", "proto": 0, "daemon": "bluetoothmgr/0.1.0"}
```

- **B2.1** A client that does not recognise `proto` must disconnect and report a
  version mismatch.
- **B2.2** `proto` is an integer that increments on any breaking change.

## B3. Envelope

Client to daemon:

```json
{"id": <int>, "cmd": "<string>", ...}
```

- **B3.1** `id` must be present and must be unique among the client's in-flight
  requests. The daemon must echo it in the reply.
- **B3.2** The daemon must reply to every request exactly once.

Daemon to client, reply:

```json
{"id": <int>, "ok": true,  "result": { ... }}
{"id": <int>, "ok": false, "error": "<code>", "detail": "<human string>"}
```

Daemon to client, unsolicited event, distinguished by having no `id`:

```json
{"event": "<name>", ...}
```

- **B3.3** A message with `id` is a reply. A message with `event` is
  unsolicited. A message must not carry both.

## B4. Requests

| `cmd` | Fields | Notes |
|---|---|---|
| `get_state` | | Full snapshot, same shape as the `state` event |
| `scan` | `action`: `start`\|`stop`, `duration` | Inquiry. Results arrive as `device_found` events |
| `connect` | `address` | |
| `disconnect` | `address` | |
| `pair` | `address`, `pin`, `name` | Executes A6 in full |
| `remove` | `address` | Drops the `hcsecd.conf` block, the `bthidd.conf` block (A10.3), the hosts alias and the store entry. Refused with `powered_off` while the adapter is powered off. A connected or connecting device is refused with `busy` |
| `set_power` | `on` | See A8.5 |
| `set_discoverable` | `timeout` or `on` | `timeout` 0 means off, and must be 0..3600. A request with neither field is `bad_json` |
| `set_alias` | `address`, `alias` | Subject to A2.3 |
| `set_trusted` | `address`, `trusted` | Stores the flag. A trusted audio device is called at start (D1.10) |
| `set_latency` | `address`, `latency` | The user's sound delay correction for an audio device, in milliseconds. See B4.12 |
| `confirm` | `address`, `accept` | Answers a `pairing_confirm` event (C5.5) |

- **B4.1** A request refused per A5.3 must get error `not_permitted`.
- **B4.2** `scan` while a scan is running must be idempotent, not an error.
- **B4.3** When several requests wait for the same device, one completion must
  answer all of them.
- **B4.4** `pair`'s `pin` is optional. Absent means the device needs no PIN; an
  empty string must be refused.
- **B4.5** A `pin` must be a JSON string of 1 to 16 bytes. A longer one must be
  refused, not truncated.
- **B4.6** A `pin` containing `"`, `\`, a C0 control or DEL must be refused. The
  daemon must not log a PIN.
- **B4.7** While a pairing is parked, between A6 step 5 and step 6, the daemon
  must refuse `pair`, `remove`, `set_alias`, `set_trusted`,
  `set_latency` and `set_power` with `busy`. `get_state`, `scan`, `connect`,
  `disconnect`, `set_discoverable` and `confirm` must remain available.
- **B4.8** The reply to a `scan` start must follow the controller's
  `Command_Status` for `Inquiry`: `ok` for status 0, `busy` for Command
  Disallowed, `io_error` for any other status, and `timeout` if none arrives.
  `scanning` must not become true before status 0 is seen. A `scan` arriving
  while a start awaits its status must be refused with `busy`. On `timeout` the
  daemon must send `Inquiry_Cancel`.
- **B4.9** The reply to a `scan` stop must follow the controller's
  `Command_Complete` for `Inquiry_Cancel`: `ok` for status 0 or Command
  Disallowed, `io_error` for any other status, and `timeout` if none arrives.
  `scanning` must become false on `ok`. A `scan` arriving while a stop awaits
  its status must be refused with `busy`.
- **B4.12** `set_latency` must store `latency` for the device in
  `devices.json`. `latency` must be an integer from -2000 to 2000. A request
  without it, or with a value outside that range, is `bad_json`. A device that
  is not in `devices.json` must be refused with `not_found`.
- **B4.13** Before a `connect` or a D1.10 call sends `Create_Connection`, the
  daemon must send `Inquiry_Cancel` if a scan is running, and must not send
  `Create_Connection` until the scan has stopped. A scan whose start still
  awaits its status must be cancelled once status 0 is seen. If the scan cannot
  be stopped, the `connect` must fail with `io_error`. A `pair` must be refused
  with `busy` while a `connect` or a D1.10 call is out. A `scan` start must be
  refused with `busy` while a `connect` or a D1.10 call is out, even while the
  scan it waits for is still running.

## B5. State object

```json
{
  "event": "state",
  "adapter_present": true,
  "powered": true,
  "discoverable": false,
  "discoverable_left": 0,
  "scanning": false,
  "adapter": {
    "address": "aa:bb:cc:11:22:03",
    "name": "example-pc",
    "node": "ubt0hci"
  },
  "connections": [
    {
      "address": "0a:bb:cc:11:22:01",
      "handle": 11,
      "link": "acl",
      "encrypted": true,
      "role": "master"
    }
  ],
  "devices": [
    {
      "address": "0a:bb:cc:11:22:01",
      "name": "Headset H200",
      "alias": "headphones",
      "type": "headset",
      "class": "28:04:3c",
      "connected": true,
      "connecting": false,
      "can_connect": true,
      "can_disconnect": true,
      "paired": true,
      "trusted": true,
      "latency": 0,
      "rssi": null
    }
  ]
}
```

- **B5.1** `address` is the only stable identity. Everything else may change.
- **B5.2** `paired` means a block exists in `hcsecd.conf`.
- **B5.3** `type` is derived from the class of device major field: `headset`,
  `headphones`, `speaker`, `keyboard`, `mouse`, `phone`, `computer`, `av`,
  `unknown`.
- **B5.4** `rssi` is `null` unless the device was seen in the current scan.
- **B5.5** `devices` must hold every device in `devices.json` and every device
  with a block in `hcsecd.conf` or `bthidd.conf`, except the `hcsecd.conf`
  default entry (A1.2.1).
- **B5.7** `latency` is the value last stored with `set_latency`, and 0 for a
  device that never had one.
- **B5.8** `discoverable_left` is the number of seconds left, when the event or
  reply was built, until the adapter stops being discoverable on its own. It is
  0 when the adapter is not discoverable or has no timeout. The daemon must not
  send a `state` event only because `discoverable_left` went down.
- **B5.9** `connecting` is true while a `Create_Connection` to the device is
  out, whether a client's `connect` or `pair` or a D1.10 call sent it, and false
  otherwise.
- **B5.10** `connections` must hold one entry per open baseband link: its
  `address`, `handle`, `link` (`acl` or `sco`), `encrypted`, and `role`
  (`master` or `slave`).
- **B5.11** `can_connect` is false for an HID device (E1.3), and true for every
  other device.
- **B5.12** `can_disconnect` is false for an HID device whose `bthidd.conf`
  block has `reconnect_initiate` false, and true for every other device.
- **B5.13** A frontend must offer Connect only when `can_connect` is true, and
  Disconnect only when `can_disconnect` is true.

## B6. Error codes

| Code | Meaning |
|---|---|
| `bad_json` | The request is not valid JSON, or a field is malformed |
| `missing_id` | The request has no valid `id` |
| `missing_cmd` | The request has no `cmd` |
| `not_found` | Unknown request, or unknown address |
| `bad_address` | `address` is not a valid address |
| `not_permitted` | Peer failed the A5.3 check, or `set_trusted` false for an HID device (E1.4) |
| `no_adapter` | No adapter present |
| `powered_off` | The adapter is present but powered off |
| `busy` | Another operation in flight |
| `already_paired` | The device already has a block in `hcsecd.conf` or `bthidd.conf` (A6.7) |
| `pin_required` | Authentication failed with status 0x05, Authentication Failure, or 0x06, PIN or Key Missing |
| `not_in_pairing_mode` | Authentication failed with status 0x18, Pairing Not Allowed, or an inquiry did not find the device |
| `hcsecd_unavailable` | `hcsecd` is not running |
| `hcsecd_config_error` | Pairing could not write or reload the `hcsecd` configuration |
| `stale_link_key` | The device rejected the stored key |
| `alias_too_long` | The alias would exceed A2.3 |
| `audio_unavailable` | `virtual_oss` could not start for the audio device (D1.6) |
| `no_answer` | `connect` failed with status 0x04, Page Timeout |
| `timeout` | The operation timed out |
| `io_error` | Anything else |

- **B6.2** `detail` is for humans and must not be parsed by clients.

## B7. Events

| `event` | When |
|---|---|
| `hello` | Once, on connect (B2) |
| `state` | In answer to `get_state`, and whenever anything changes (A5.4) |
| `device_found` | During a scan, per inquiry result, and again when its name is resolved after the scan (B7.3) |
| `scan_failed` | A scan ended with a controller error (B7.2) |
| `device_added` / `device_removed` | A device enters or leaves the store, with `address` |
| `audio_added` / `audio_removed` | An audio device's `virtual_oss` device appears or goes (D1.7), with `address` and `device` |
| `pairing_progress` | Each A6 step as it starts, with `address` and `step` (1 to 7) |
| `pairing_confirm` | The address and six-digit number to confirm (C5.5) |

- **B7.1** The daemon must not emit a `state` event when nothing changed.
- **B7.2** When the daemon's own scan ends with an `Inquiry_Complete` carrying
  a non-zero status, the daemon must send `scan_failed` with a `detail` naming
  the status. `scanning` must become false either way.
- **B7.3** A device whose name the daemon already has, from an Extended
  Inquiry Result or from an earlier scan, gets `name` in its first
  `device_found`, and the daemon must not send it a `Remote_Name_Request`.
  After a scan ends, the daemon must send `Remote_Name_Request` for each
  other device the scan found, one at a time. When a name arrives, it must
  send `device_found` again for that address, carrying `name`, sanitised per
  B1.4 and A7.5.
  When a request fails or times out, the daemon must ask that device again,
  after the other devices have had their turn, up to three requests per device
  for that scan.

---

# Part C — Platform constraints (normative)

## C1. Privilege

- **C1.1** The daemon must run as root.

## C2. HCI events

- **C2.1** The daemon must drive state from HCI events. The reconcile timer is
  a fallback.
- **C2.2** The daemon must not answer `PIN_Code_Request`, `Link_Key_Request` or
  `Link_Key_Notification`. Those belong to `hcsecd`.

## C3. Hotplug

- **C3.1** The daemon must not create netgraph nodes.
- **C3.3** The reconcile timer must not send HCI commands. The adapter's name,
  class and scan enable must be read from the controller each time its unit
  becomes ready, and again on the daemon's `SIGHUP`. Scan enable written by the
  daemon must be recorded, not read back. These reads must not block the
  daemon.
- **C3.4** The daemon must watch `/var/run/devd.seqpacket.pipe` for `ubt`
  attach and detach. On detach it must drop the adapter kept per A8.5.5. On
  attach it must read the adapter's details again per C3.3. While the socket
  is unavailable the daemon must retry it on each reconcile tick, and each
  time it opens the socket it must do the same as on attach.

## C4. The `bt_devenum()` callback socket

- **C4.1** Code inside a `bt_devenum()` callback that sends an HCI command must
  open its own socket with `bt_devopen()`.
- **C4.2** The daemon must ignore `SIGPIPE`.

## C5. Secure Simple Pairing

- **C5.1** SSP must be a setting, off by default.
- **C5.2** With SSP on, the daemon must send `Write_Simple_Pairing_Mode` and
  answer `IO_Capability_Request` and `User_Confirmation_Request`.
- **C5.3** `hcsecd` must stay running with SSP on.
- **C5.4** The daemon must answer `IO_Capability_Request` with `DisplayYesNo`.
- **C5.5** On `User_Confirmation_Request`, the daemon must send a
  `pairing_confirm` event and wait for `confirm`. It must reply positively only
  to `confirm` with `accept` true. On `accept` false, or if the pairing times
  out first, it must reply negatively.

---

# Part D — Audio

## D1. virtual_oss

- **D1.1** An audio device is one whose `type` is `headset`, `headphones` or
  `speaker`.
- **D1.2** `audio/virtual_oss_bluetooth` is a dependency of BluetoothMgr.
- **D1.3** On `connect` of an audio device, the daemon must start a
  `virtual_oss` for it, playing to `/dev/bluetooth/<alias>` with the alias
  from A2, at 16-bit.
- **D1.4** That `virtual_oss` must create the device `/dev/dsp_<alias>`, and
  the mixer `/dev/mixer_<alias>` for its volume.
- **D1.5** When the audio device disconnects, the daemon must stop its
  `virtual_oss`.
- **D1.6** If `virtual_oss` cannot start, `connect` must fail with
  `audio_unavailable`.
- **D1.7** The daemon must send `audio_added` once `/dev/dsp_<alias>` exists,
  and `audio_removed` once its `virtual_oss` has stopped. A client whose lease
  starts must receive `audio_added` for every device already announced.
- **D1.8** The daemon must start the `virtual_oss` of an audio device with that
  device's `latency` (B5.7) as its extra output delay, the `-y` option.
- **D1.9** When `set_latency` changes the `latency` of a device whose
  `virtual_oss` is running, the daemon must apply the new value to it without
  stopping it.
- **D1.10** When the daemon starts watching an adapter, it must call the
  paired audio devices that are trusted and not connected, as `connect` does, one at a
  time and each once, until one answers or a client sends `connect` or `pair`.
- **D1.11** When the daemon shuts down, it must stop every `virtual_oss` it
  started, and must exit only once each of them has exited.
- **D1.12** On `disconnect` of an audio device whose `virtual_oss` is running,
  the daemon must stop that `virtual_oss` first, so the device receives the
  close of the audio stream. Once it has exited, the daemon must wait 4
  seconds, then send `Disconnect` with reason 0x13 if the link is still up. It
  must not start another `virtual_oss` for that link meanwhile. The reply to
  `disconnect` follows `Disconnection_Complete`, as for any device.
- **D1.13** When a `connect` or a D1.10 call opens the link to an audio
  device, the daemon must send `Authentication_Requested` for it, and must not
  start its `virtual_oss` before `Authentication_Complete` with status 0. This
  holds even when the client that asked has left. On another status, none
  within 10 seconds, or a request that could not be sent, it must drop the
  link. In each case, and when the link is lost before the answer, the
  `connect` must fail with `io_error`.

## D2. Desktop

- **D2.1** The applet must not add, remove or select sound outputs. The sound
  server must find `/dev/dsp_<alias>` and its mixer by itself.

## D3. Service record

- **D3.1** While it runs, the daemon must keep an Audio Source record
  registered with `sdpd`, for every adapter, with L2CAP PSM 25 and AVDTP
  version 1.3.
- **D3.2** If the record cannot be registered, the daemon must keep running
  without it.

---

# Part E — Input devices

## E1. bthidd

- **E1.1** An HID device is a device with a block in `bthidd.conf`. During
  pairing, a device is an HID device when `bthidcontrol -a <address> query`
  prints a block (A6.9).
- **E1.2** `disconnect` for an HID device must send the same HCI command as for
  any other device. It must not change `bthidd.conf` or restart `bthidd`.
- **E1.3** The daemon must not send `Create_Connection` for an HID device.
- **E1.4** `set_trusted` with `trusted` false for an HID device must be refused
  with `not_permitted`.
