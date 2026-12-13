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
- [ ] `set_trusted` command
- [ ] `set_alias` command, with the `alias_too_long` refusal bounded by A2.3
- [ ] The `stale_link_key` code
- [x] `remove` command
- [x] `remove` with `force` for a block BluetoothMgr did not write (B4.10)
- [ ] `adopt` request (B4.11)
- [ ] List devices that only have an `hcsecd.conf` block, with `managed` (B5.5, B5.6)
- [ ] Call `hcsecd_dedupe()` when loading `hcsecd.conf` (A1.2.2)
- [ ] Populate the `devices` array: `paired`, `type`, `class`, `connected`, `trusted` (B5.2, B5.3)
- [ ] List every stored device, not only the first `BTMGR_MAX_DEVICES`, without a line past the B1.3 limit
- [ ] `rssi`, null unless the device was seen in the current scan (B5.4)
- [ ] `device_added` and `device_removed` events on store changes (B7)
- [ ] `pairing_progress` events for the A6 stage transitions (B7)
- [x] Decode `devices` in `proto_parse_msg()`, as `connections` and `adapter` already are
- [ ] A per-uid client cap, since the A5.1 socket mode lets any local user fill the global o
- [ ] Manual test by maintainer

## M4: Audio integration

- [x] Test whether the per-link `Authentication_Requested` of A6.5 is enough for `virtual_oss` before adding any adapter-wide toggle
- [x] Start a `virtual_oss` per audio device on `connect`, and stop it on disconnect (D1.3 to D1.5)
- [x] `audio_unavailable` when `virtual_oss` cannot start (D1.6)
- [x] `audio_added` and `audio_removed` events (D1.7)
- [x] `virtual_oss -T` creates `/dev/mixer_<alias>` for the speaker's volume (D1.4)
- [x] Applet: no PulseAudio code, the sound server handles audio devices (D2.1)
- [x] Register an Audio Source record with `sdpd` at start (D3.1, D3.2)
- [ ] ghostbsd-src `virtual_oss`: `-y` takes negative values, so the user latency can go both ways
- [ ] `set_latency` request, stored per device and shown in the state object (B4.12, B5.7)
- [ ] Start `virtual_oss` with the device's `latency`, and change it live (D1.8, D1.9)
- [ ] ghostbsd-ports `audio/pulseaudio`: load `/dev/dsp_<alias>` with its mixer, and switch to new devices
- [ ] AVRCP absolute volume, so the desktop volume follows the speaker's buttons
- [ ] Revisit the system `rc.d/virtual_oss` service once the desktop has its own sound library
- [ ] Verified: the whole audio journey reproduced with no manual steps
- [ ] Manual test by maintainer

## M5: SSP, experimental

Per `SPEC.md` C5. Behind a setting.

- [ ] Keep `hcsecd` running with SSP on
- [ ] `Write_Simple_Pairing_Mode` to enable SSP
- [ ] Answer `IO_Capability_Request` and `User_Confirmation_Request`
- [ ] `pairing_confirm` event and `confirm` request (C5.5)
- [ ] Verified: pair a device that has no PIN at all
- [ ] Manual test by maintainer

## M6: MATE panel applet

- [x] `common/ipc_client.c`, the client half of the protocol, with `common/linebuf.c` underneath it
- [x] A5.3 and A9: refuse every command unless the peer is root or its process belongs to a GUI session, from `getsockopt(LOCAL_PEERCRED)` and `getutxent()`. Replaces the socket-group check M3a built
- [x] Verified on hardware: a GUI terminal as an ordinary user is served, the same user over `ssh` and console login is refused with `not_permitted` and gets no `state` event, root is served from anywhere
- [x] Decode `connections` and `adapter` in `proto_parse_msg()`, so a frontend can name the adapter and list its links (B5)
- [x] Applet skeleton: an in-process module the panel loads, sized from the panel
- [x] Icon states: absent, off, on, connected, driven by the `state` event
- [x] Reconnect when the daemon restarts under it, with a tooltip saying why when it cannot
- [x] Verified on hardware: the applet loads, A5.3 admits it, and the icon follows the adapter
- [ ] Popup: the adapter, a discoverable toggle, and the device list
- [ ] Show and hide driven by `adapter_present`
- [ ] Verified: hotplug the dongle and watch the applet appear and disappear
- [ ] Manual test by maintainer

## M7: Settings window

- [ ] Pairing wizard driving the A6 sequence
- [ ] Device list: rename, remove, trust
- [ ] For an unmanaged device, offer "Manage with BluetoothMgr" (`adopt`) and "Remove" (`remove` with `force`)
- [ ] Strip bidi overrides and C1 controls from device names before displaying them
- [ ] Alias editing in the UI
- [ ] Latency setting for an audio device (`set_latency`)
- [ ] One-click stale key recovery, offering the M3c path
- [ ] `.desktop` entry for the Administration menu
- [ ] Manual test by maintainer

## M8: AppIndicator/SNI frontend

- [ ] SNI frontend against the same daemon and protocol, reusing `common/`
- [ ] `ACTIVE` / `PASSIVE` on adapter presence
- [ ] Verified on at least one non-MATE desktop
- [ ] Manual test by maintainer
