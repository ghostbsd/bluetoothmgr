# BluetoothMgr: implementation plan

Behavior is defined in `SPEC.md`. This file covers how it is built and in what
order. Tick items as they are completed.

## Toolchain

C, built with Clang, the FreeBSD base compiler. BSD make with `bsd.prog.mk` and
`bsd.lib.mk`, so the tree builds with nothing but base.

`make tidy` runs clang-tidy with `WarningsAsErrors` set and is the gate before a
commit. It compiles without linking, so `make` must pass separately: tidy cannot
see an undefined symbol. `make memcheck` rebuilds the daemon with an allocation
tracker that reports anything still live at exit. Each harness under `tools/`
exits non-zero on a failed check.

HCI access goes through `libbluetooth`, never a hand-rolled raw socket.
`bt_devopen`, `bt_devreq`, `bt_devenum` and `bt_devinquiry` already wrap the
netgraph ioctls, with the one trap in `SPEC.md` C4.

## Dependencies

`libbluetooth` and netgraph from base, `jansson`, plus `gtk+-3.0` and
`libmatepanelapplet-4.0` for the applet (M6) and the settings window (M7).

jansson rather than json-glib, because it is plain C: `common/` links into the
GLib-free daemon and the GTK clients alike. The daemon has no GLib and no
GObject types, and its event loop is raw `kqueue`.

## Module layout

| Module | Role |
|---|---|
| `lib/libbtmgr/adapter.c` | Adapter enumeration, name, scan state, class |
| `lib/libbtmgr/conn.c` | Connection list |
| `lib/libbtmgr/scan.c` | Inquiry and remote name resolution |
| `lib/libbtmgr/class.c` | Class-of-device decode to the `SPEC.md` B5.3 vocabulary |
| `lib/libbtmgr/ops.c` | Privileged HCI: connect, disconnect, scan enable, authenticate |
| `common/proto.c` | JSON encode and decode of every IPC message (B1 to B7) |
| `common/ipc_client.c` | The client half: connect, request, dispatch, reconnect |
| `common/linebuf.c` | Buffered line I/O over one non-blocking fd |
| `common/safefile.c` | The A0 write discipline: in-place edit, one `.bak` |
| `common/hcsecd.c` | `hcsecd.conf` parse and whole-file regenerate (A1) |
| `common/hosts.c` | `/etc/bluetooth/hosts` read and write, alias generation (A2) |
| `common/store.c` | `/var/db/bluetoothmgr/devices.json`, our own metadata (A4) |
| `common/sanitise.c` | Device-supplied strings made safe (A7, B1.4) |
| `common/hcsecdctl.c` | `hcsecd` process lookup and `SIGHUP` (A8.1) |
| `common/pairing.c` | The A6 ordering as a parked state machine |
| `common/paths.c` | Path construction |
| `daemon/src/main.c` | Signals, `kqueue` loop, command dispatch, authorization |
| `daemon/src/ipc.c` | Unix socket server (A5) |
| `daemon/src/listen.c` | Passive HCI event listener (C2) |
| `daemon/src/inflight.c` | In-flight table for commands answered by a later event |
| `daemon/src/state.c` | Snapshot of the world, plus field-wise diff for coalescing |
| `tools/btmgr-probe/` | Read-only CLI, no daemon, no root for the read half |
| `tools/btmgr-*test/` | Unit harnesses, no root and no hardware |

The daemon exists to hold root, serialise config writes, own the single event
listener, and give every client one consistent view of state. `lib/libbtmgr` is
an `INTERNALLIB`, a `.a` linked into each consumer and never installed, built
`-fPIC` so it links into a PIE. It is a build boundary, not a privilege one.

`common/` is shared rather than copied per frontend, because three copies of a
protocol parser drift.

### API conventions

Fixed in M1 and followed by every module since.

- **The caller provides the array.** Every list has a hard kernel-side bound
  (`HCI_DEVMAX`, `NG_HCI_MAX_CON_NUM`, our own scan cap), so functions take
  `(struct T *out, int *n)` with `*n` capacity in, count out, matching the
  ioctls themselves.
- **Our structs, not `libbluetooth`'s.** `struct btmgr_adapter` and
  `struct btmgr_device` mirror `SPEC.md` B5, so the wire protocol is not
  hostage to a kernel header.
- **Return `int`, 0 on success, -1 with `errno`.** Matches `libbluetooth`, so
  our code composes with it without translation.

### The device model

The daemon merges five sources into one list, keyed by BD_ADDR throughout.

| Source | Contributes | Privilege |
|---|---|---|
| `SIOC_HCI_RAW_NODE_GET_CON_LIST` | who is connected now, handle, role, encryption | none |
| `hcsecd.conf` | who is paired, and whether a key is stored | root |
| `/etc/bluetooth/hosts` | the short alias, within the A2.3 budget | none |
| `common/store.c` | type, user-visible name, last seen, auto-connect | root |
| live inquiry | who is nearby but unknown, class of device, RSSI | none |

## M1: libbtmgr and a read-only CLI

- [x] `lib/libbtmgr` as `INTERNALLIB`, built `-fPIC` so it links into a PIE
- [x] `adapter.c`, `conn.c`, `scan.c`, `class.c`
- [x] `btmgr-probe` with `adapter` / `conn` / `scan` views
- [x] Clean under `-Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wpointer-arith -Wcast-qual -Wwrite-strings`
- [x] Verified on hardware: adapter state, connection list, live scan
- [x] Verified on hardware: class decode on two devices, covering a specific mapping and the fallback
- [x] Verified: the privilege boundary of C1, every read-side call as an ordinary user and the first `EPERM`

## M2: Daemon core

- [x] `kqueue` loop over `EVFILT_READ`, `WRITE`, `SIGNAL`, `TIMER`
- [x] `listen.c`, passive HCI listener that never replies (C2)
- [x] `ipc.c`, line framing, non-blocking both directions, drop-on-overflow
- [x] `proto.c` over jansson, shared by daemon and clients
- [x] `state.c`, snapshot plus field-wise diff for coalescing (B7.1)
- [x] rc.d script, and `-f` / `-s` flags for unprivileged development
- [x] `SIGPIPE` ignored at startup (C4.2)
- [x] Verified synthetically: split lines, batched lines, 70 KiB oversized line, 40 rapid reconnects, `SIGHUP`, `SIGTERM`, multiple clients
- [x] Verified under AddressSanitizer: no memory errors
- [x] Verified on hardware: `Connection_Complete` and `Disconnection_Complete` each drive an immediate `state` event, cross-checked against `hccontrol`, with no spurious broadcast across several timer ticks
- [x] Leak check: `make memcheck`, 117 allocations across every path, 0 live at exit, the tracker itself validated with a deliberate leak

## M3a: Privileged HCI operations

- [x] `btmgr_connect_start`, `btmgr_disconnect_start`, `btmgr_set_scan` in `lib/libbtmgr`, so they are testable from the CLI with no daemon
- [x] `btmgr-probe connect|disconnect|discoverable`
- [x] `listen.c` parses the `Connection_Complete` payload for bdaddr and status
- [x] In-flight table: bounded at 8, per-entry deadline on the existing tick, `busy` when full, `timeout` on expiry, entries dropped when their client disconnects
- [x] Async `connect`: the reply arrives on completion, not on send
- [x] `set_discoverable` reverts via a one-shot `EVFILT_TIMER`
- [x] Verified on hardware: a failed connect reports a usable status and the right bdaddr. An absent address returned `io_error`, page timeout, at 5.14s
- [x] Verified on hardware: connect and disconnect through IPC as root, 0.21s and 0.29s, the `state` event ~0.04s later, `disconnect` resolving the address against it in 0.08s
- [x] Verified on hardware: the in-flight timeout fires when the controller never answers, provoked with a controller reset, `timeout` at 19.57s
- [x] Verified unprivileged: every state-changing verb reaches the HCI layer and fails with `EPERM` there, rather than being refused by our own check. Predates A5.3, which will refuse them earlier
- [x] Clean under the strict warning set, the static analyzer, and `memcheck`: 86 allocations, 0 live

## M3b: Config ownership

- [x] `hosts.c`: parse, generate aliases within the 16 character budget (A2.3), collision suffixes, preserve records we did not write
- [x] `hcsecd.c`: parse the lex/yacc grammar, regenerate whole, preserve the default entry and every block we did not author (A1)
- [x] `keys.c`: read `/var/db/hcsecd.keys`, delete a record, never log or transmit key material (A3)
- [x] `store.c`: `/var/db/bluetoothmgr/devices.json`, no secrets (A4)
- [x] A0 write discipline in `common/safefile.c`: atomic rename, one `.bak` per boot, never edit in place, never write unchanged content
- [x] A6 ordering as a module, `common/pairing.c`, a parked state machine spanning the asynchronous gap
- [x] A8.1 and A8.2 service control in `common/hcsecdctl.c`
- [x] A6 wired into the daemon: the `pair` command, the parked state with a timeout, per-link authentication (A6.5), and B4.7
- [x] A7 sanitisation of every device-supplied string, `common/sanitise.c`
- [x] B1.4: invalid UTF-8 in a reported name replaced rather than fatal
- [x] `--dry-run` and a config-directory override, so the whole thing runs against copies before it touches `/etc`
- [x] Verified on hardware: A3.4 reproduced, pairing a device with no `hcsecd.conf` block discards the key
- [x] Verified on hardware: a device paired through the daemon survives a reboot without re-pairing

## M3c: The rest of the command set and the device model

Every frontend sits on this, so the backend finishes before any GUI starts.

- [x] `scan` as an IPC command, asynchronous inquiry driven from the event loop, idempotent per B4.2, results as `device_found` events
- [x] `set_power` command (A8.5)
- [x] Wire `common/store.c` into the daemon, so A4 metadata reaches clients
- [ ] `set_trusted` command, with `trusted` kept in `devices.json`; false for an HID device is refused (E1.4)
- [ ] `pair` stores an audio or HID device as trusted (A6.8)
- [ ] D1.10 calls only trusted audio devices, with a missing `trusted` counting as true (A4.5)
- [ ] `set_alias` command, with the `alias_too_long` refusal bounded by A2.3
- [ ] The `stale_link_key` code
- [x] `remove` command
- [x] `remove` with `force` for a block BluetoothMgr did not write (B4.10)
- [ ] Import every device found in `hcsecd.conf` or `bthidd.conf` with no `devices.json` entry, as trusted (A4.4)
- [ ] Drop `force` from `remove`: it works on every device, and its block in `bthidd.conf` goes too (A10.3)
- [ ] Call `hcsecd_dedupe()` when loading `hcsecd.conf` (A1.2.2)
- [ ] Populate the `devices` array: `paired`, `type`, `class`, `connected`, `trusted` (B5.2, B5.3)
- [ ] Send `discoverable_left` in the state, from the discoverable timer; a drop alone is no change (B5.8, B7.1)
- [ ] Send `connecting` for each device, from the in-flight table and the D1.10 call (B5.9)
- [ ] Send `can_connect` and `can_disconnect` for each device, from `bthidd.conf` (B5.11, B5.12)
- [ ] List every stored device, not only the first `BTMGR_MAX_DEVICES`, without a line past the B1.3 limit
- [ ] `rssi`, null unless the device was seen in the current scan (B5.4)
- [ ] `device_added` and `device_removed` events on store changes (B7)
- [ ] `pairing_progress` events for each A6 step (B7)
- [ ] Decode `pairing_progress` (`address`, `step`) in `proto_parse_msg()`, for M7 (B7)
- [x] Decode `devices` in `proto_parse_msg()`, as `connections` and `adapter` already are
- [ ] A per-uid client cap, since the A5.1 socket mode lets any local user fill the global cap of 32 (`MAX_CLIENTS`) and lock out the applet

## M4: Audio integration

- [x] Test whether the per-link `Authentication_Requested` of A6.5 is enough for `virtual_oss` before adding any adapter-wide toggle
- [x] Start a `virtual_oss` per audio device on `connect`, and stop it on disconnect (D1.3 to D1.5)
- [x] `audio_unavailable` when `virtual_oss` cannot start (D1.6)
- [x] `audio_added` and `audio_removed` events (D1.7)
- [x] `virtual_oss -T` creates `/dev/mixer_<alias>` for the speaker's volume (D1.4)
- [x] Applet: no PulseAudio code, the sound server handles audio devices (D2.1)
- [x] Register an Audio Source record with `sdpd` at start (D3.1, D3.2)
- [ ] ghostbsd-src `virtual_oss`: `-y` takes negative values and changes while running (ghostbsd/issues#411)
- [ ] ghostbsd-src kernel: page with R2 when the neighbor cache has no entry (ghostbsd/issues#412)
- [ ] ghostbsd-src `virtual_oss`: accept an A2DP stream the speaker starts, then move the Audio Source record to A2DP 1.4 (ghostbsd/issues#413)
- [ ] `set_latency` request, stored per device and shown in the state object (B4.12, B5.7)
- [ ] Start `virtual_oss` with the device's `latency`, and change it live (D1.8, D1.9)
- [ ] ghostbsd-ports `audio/pulseaudio`: load `/dev/dsp_<alias>` with its mixer, and switch to new devices
- [ ] AVRCP absolute volume, so the desktop volume follows the speaker's buttons (ghostbsd/issues#416)
- [ ] Revisit the system `rc.d/virtual_oss` service once the desktop has its own sound library
- [ ] Verified: the whole audio journey reproduced with no manual steps

## M4b: Input devices

- [ ] First, ghostbsd-src `bthidd`: SIGHUP re-reads `bthidd.conf` and keeps the sessions it has, and bthidd starts without the file (ghostbsd/issues#410, parts 1 and 2)
- [ ] `bthidd.conf` read and written per A0, with `remove` dropping the device's block (A10)
- [ ] The `# managed by bluetoothmgr` marker on `bthidd.conf` blocks (A10.4)
- [ ] `pair` runs `bthidcontrol query`, and for an HID device writes the block and sends `bthidd` SIGHUP (A6.9, A8.6)
- [ ] `disconnect` for HID with the plain HCI command, and no `Create_Connection` for HID (E1.2, E1.3)
- [ ] Connect for HID through `bthidd`, once it can be asked to call a device (ghostbsd/issues#410)
- [ ] No Disconnect for a device whose block has `reconnect_initiate` false, since `bthidd` calls it back
- [ ] The rc script starts `bthidd` with `force_depend`, as for `hcsecd` and `sdpd`; `bthidd_evdev_support` is `AUTO` by default and needs nothing
- [ ] Verified on hardware: pair a keyboard and a mouse, and a Disconnect stays down until the device calls again

## M5: SSP, experimental

Per `SPEC.md` C5. Behind a setting.

- [ ] Keep `hcsecd` running with SSP on
- [ ] `Write_Simple_Pairing_Mode` to enable SSP
- [ ] Answer `IO_Capability_Request` and `User_Confirmation_Request`
- [ ] `pairing_confirm` event and `confirm` request (C5.5)
- [ ] Verified: pair a device that has no PIN at all

## M6: Applet

- [x] `common/ipc_client.c`, the client half of the protocol, with `common/linebuf.c` underneath it
- [x] A5.3 and A9: refuse every command unless the peer is root or its process belongs to a GUI session, from `getsockopt(LOCAL_PEERCRED)` and `getutxent()`. Replaces the socket-group check M3a built
- [x] Verified on hardware: a GUI terminal as an ordinary user is served, the same user over `ssh` and console login is refused with `not_permitted` and gets no `state` event, root is served from anywhere
- [x] Decode `connections` and `adapter` in `proto_parse_msg()`, so a frontend can name the adapter and list its links (B5)
- [x] Applet skeleton: an in-process module the panel loads, sized from the panel
- [x] Icon states: absent, off, on, connected, driven by the `state` event
- [x] Reconnect when the daemon restarts under it, with a tooltip saying why when it cannot
- [x] Verified on hardware: the applet loads, A5.3 admits it, and the icon follows the adapter
- [ ] Prerequisite: the M3c `devices` array
- [x] An applet in the notification area, like `mate-volume-control-status-icon`
- [x] Keep the panel applet. Unlike mate-media, which keeps two copies, both front parts share one copy of the daemon, icon and menu code, and each keeps only its icon widget and its menu popup call
- [x] An xdg autostart file, so it starts at login
- [x] Only one status icon runs: a second copy exits with "already running" (`g_application_register`, as mate-media)
- [x] Show the status icon only while `adapter_present` is true
- [x] Icon states: off, on, connected, driven by the `state` event, dimmed the same way in both
- [x] Redraw the icon when the size or the icon theme changes
- [x] Reconnect when the daemon restarts, with a tooltip saying why when it cannot
- [x] Menu: a "Bluetooth" row with an on/off switch (`set_power`); the devices stay listed, greyed, while it is off
- [x] Menu: paired devices, connected first then by name, with type icon and a connect switch that follows the `state` event; a small status line under the name ("Connected", "Paired", "Connecting…", or the error in words, `no_answer` for Page Timeout), and the switch's own waiting state while the call is out; only a click on the switch flips it
- [ ] Menu: the switch only when `can_connect` or `can_disconnect` is true (B5.13), once M3c sends them; until then no connect switch for keyboards and mice (E1.3)
- [ ] Menu: "Make Discoverable" sends `set_discoverable` with a 60 s timeout, and counts down locally from `discoverable_left`
- [ ] Menu: "Bluetooth Settings…" opens M7
- [x] The menu opens from both: `gtk_menu_popup_at_widget` in the applet, `gtk_status_icon_position_menu` on a click on the status icon
- [ ] SPEC: a part for the frontend, what each item sends and shows
- [x] Verified: hotplug the dongle and watch the icon appear and disappear

## M7: Settings window

- [ ] Prerequisite: the M3c items it uses (`set_trusted`, `set_alias`, the import of A4.4, `stale_link_key`, the `devices` array)
- [x] One window only: "Bluetooth Settings…" in the applet brings the open window to the front
- [ ] Adapter: name, address, on/off (`set_power`), "Make Discoverable" with the `discoverable_left` countdown
- [x] Scan: the window scans by itself while open, and lists `device_found` results live with name and type icon
- [x] Scan: a 2 s pause between scans, and a note that paired devices may not reconnect while searching
- [ ] Scan: signal (RSSI) per found device
- [x] A `connect` or a D1.10 call stops a running scan first, and a scan waits for it (B4.13)
- [x] Pairing: a click on a found device pairs it with 0000, with no dialog
- [ ] Pairing: a keyboard gets a random PIN shown to type on it
- [ ] Pairing: the PIN dialog when the guessed PIN fails (B4.4), and `pin_required` or `not_in_pairing_mode` explained in words
- [ ] Pairing: each A6 step from `pairing_progress`
- [x] Device list: remove, after a confirmation
- [x] Device list: Connect or Disconnect switch per B5.13, "Connecting" per B5.9
- [ ] Device list: alias editing (`set_alias`), trust switch (`set_trusted`), shown on and greyed out for HID
- [ ] Latency setting for an audio device (`set_latency`)
- [ ] Stale key recovery in one click, once M3c has `stale_link_key`
- [x] Strip bidi overrides and C1 controls from device names before showing them (A7.5)
- [ ] Every B6 error shown in the window, in words, not only logged
- [ ] `.desktop` entry with `Categories=Settings;HardwareSettings;`
- [ ] Bluetooth Low Energy keyboards and mice (HID over GATT), such as the Keychron K3 Max SE: LE scan, LE pairing, and an input path, as `bthidd` handles only classic devices

## M8: AppIndicator/SNI frontend

- [ ] SNI frontend against the same daemon and protocol, reusing `common/`
- [ ] `ACTIVE` / `PASSIVE` on adapter presence
- [ ] Verified on at least one non-MATE desktop
