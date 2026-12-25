# BluetoothMgr

Native Bluetooth manager for GhostBSD. A C daemon with a MATE panel applet, a
notification area icon and a standalone settings window. The icon appears only
when a Bluetooth adapter is detected.

> **Status: in development.**
> The daemon, the applet, the status icon and the settings window build and run
> on hardware: scan, pair, connect, disconnect, remove, adapter power, and audio
> through `virtual_oss`. Keyboards and mice, Secure Simple Pairing and Bluetooth
> Low Energy are not done. There is no release and no port yet.
> [`PLAN.md`](PLAN.md) is the checklist of what is finished and what is not.

## Why

FreeBSD's Bluetooth stack works, but it has no equivalent of BlueZ's central
object model. Pairing state is spread across `hcsecd.conf`, `/etc/bluetooth/hosts`,
`bthidd.conf` and `/var/db/hcsecd.keys`, with no device database, no event
interface, and a pairing flow that means hand-editing a file with a strict
grammar and poor error messages.

The concrete problem that motivates the project: `hcsecd` discards the link key
for any device that does not already have an exact `bdaddr` block in
`hcsecd.conf`. Its `Link_Key_Notification` handler matches exactly, while the
PIN and link-key *request* handlers fall back to the default entry. So pairing
an unlisted device appears to succeed, then silently fails to persist, and the
device needs full re-pairing on every connection. The only evidence is one line
in syslog.

That is invisible from the command line and it is deterministic, not flaky.
Getting the ordering right automatically is the single most useful thing this
project does. Reproduced on hardware. The ordering is `SPEC.md` A6.

## Components

| Directory | Builds | Role |
|---|---|---|
| `daemon/` | `bluetoothmgrd` | Runs as root. Owns the config files, the HCI event listener and the socket at `/var/run/bluetoothmgr.sock` |
| `applet/` | `libbluetoothmgr-applet.so` | MATE panel applet, loaded in-process by the panel |
| `statusicon/` | `bluetoothmgr-status-icon` | Notification area icon, started at login from an xdg autostart file |
| `settings/` | `bluetoothmgr-settings` | Settings window: scan, pair, connect, remove |
| `lib/libbtmgr/` | `libbtmgr.a` | The HCI layer over `libbluetooth`. Static, linked into each consumer, never installed |
| `common/` | | Protocol, config file handling and the client half of the IPC, shared by the daemon and every frontend |
| `tools/` | `btmgr-probe`, `btmgr-*test` | A read-only CLI and the unit harnesses |

The applet and the status icon share one copy of the icon and menu code. The
frontends talk to the daemon over line-delimited JSON, and the daemon serves
only root and processes that belong to a GUI session (`SPEC.md` A5 and A9).

## Documents

| File | Contents |
|---|---|
| [`PLAN.md`](PLAN.md) | Toolchain, dependencies, module layout, and the build order as a checklist |
| [`SPEC.md`](SPEC.md) | The contract. Parts A (files and ordering), B (IPC protocol) and C (platform constraints) are normative; D (audio) and E (input devices) are drafts |

Read `SPEC.md` Part C first. It is the constraints of the base Bluetooth stack,
and several of them invalidate assumptions that seem reasonable from the
outside.

## Building

The base system on GhostBSD is packaged, and the headers are split out from the
libraries. A desktop install has `libbluetooth.so.4` but not `bluetooth.h`, so
`make` stops with `'bluetooth.h' file not found` until the development packages
are installed.

From base:

| Package | Provides |
|---|---|
| `GhostBSD-bluetooth-dev` | `bluetooth.h`, `sdp.h`, and the `libbluetooth.so` link |
| `GhostBSD-clibs-dev` | libc headers |
| `GhostBSD-runtime-dev` | `libutil.h` |
| `GhostBSD-clang` | `cc` |
| `GhostBSD-bmake` | `make` and the `bsd.*.mk` files |

From ports:

| Package | Provides |
|---|---|
| `jansson` | JSON for the IPC protocol |
| `gtk3` | `gtk+-3.0`, for the settings window and status icon |
| `mate-panel` | `libmatepanelapplet-4.0`, for the applet |
| `pkgconf` | `pkg-config`, used by the Makefiles to find GTK and the applet library |

```sh
pkg install GhostBSD-bluetooth-dev GhostBSD-clibs-dev GhostBSD-runtime-dev \
    GhostBSD-clang GhostBSD-bmake jansson gtk3 mate-panel pkgconf
make
```

| Target | Does |
|---|---|
| `make` | Builds everything |
| `make clean` | Removes build products |
| `make tidy` | The gate before a commit: clang-tidy with warnings as errors. Needs `clang-tidy19`, which is not in base |
| `make memcheck` | Rebuilds the daemon with an allocation tracker that reports leaks at exit |

`make tidy` compiles without linking, so `make` has to pass separately.

## Running

The `-dev` packages, the compiler, `bmake` and `pkgconf` are build-only. At run
time the binaries need the libraries and the base daemons they drive.

From base:

| Package | Needed for |
|---|---|
| `GhostBSD-bluetooth-lib` | `libbluetooth.so.4` and `libsdp.so.4` |
| `GhostBSD-bluetooth` | `hcsecd`, `sdpd` and `bthidd`, which the rc script depends on |
| `GhostBSD-sound` | `/usr/sbin/virtual_oss`, which the daemon starts for audio devices |
| `GhostBSD-devd` | `devd`, the daemon listens on its socket for adapter events |
| `GhostBSD-rc` | `service`, used to power the adapter on and off |

From ports:

| Package | Needed for |
|---|---|
| `jansson` | `libjansson.so.4`, linked by the daemon and every client |
| `gtk3` | The settings window, the status icon and the applet |
| `mate-panel` | `libmate-panel-applet-4.so.1`, for the applet only |
| `virtual_oss_bluetooth` | `voss_bt.so`, the Bluetooth backend `virtual_oss` loads for `/dev/bluetooth/*` |

```sh
pkg install GhostBSD-bluetooth GhostBSD-bluetooth-lib GhostBSD-sound \
    GhostBSD-devd GhostBSD-rc jansson gtk3 mate-panel virtual_oss_bluetooth
```

The base packages in this list are part of a normal GhostBSD desktop install.
`virtual_oss_bluetooth` is the one most likely to be missing, and without it
pairing and HID still work but audio devices do not.

Install and start the daemon as root:

```sh
make install
sysrc bluetoothmgrd_enable=YES
service bluetoothmgrd start
```

Everything installs under `/usr/local`. The rc script starts `hcsecd`, `sdpd`
and `bthidd` first. The status icon starts at the next login, and the applet
can be added to a panel from "Add to Panel".

For development the daemon runs from the build tree, still as root:

```sh
daemon/bluetoothmgrd -f      # stay in the foreground
daemon/bluetoothmgrd -f -n   # dry run: report what would be written, write nothing
```

## Tools

`tools/btmgr-probe` is a CLI over `libbtmgr` that needs no daemon. The read
half needs no root.

```sh
tools/btmgr-probe/btmgr-probe adapter
tools/btmgr-probe/btmgr-probe conn
tools/btmgr-probe/btmgr-probe scan 10
```

`connect`, `disconnect` and `discoverable` are the same calls the daemon makes,
and need root.

The `tools/btmgr-*test` programs are the unit harnesses. They need no root and
no hardware, and each exits non-zero on a failed check.

`tools/probe` holds the three programs used to measure the base stack before
the plan was written. They are kept as the record of that measurement and are
not part of the main build.

```sh
make -C tools/probe
./tools/probe/probe1-enum        # HCI nodes, adapter info, connection list
./tools/probe/probe2-privilege   # unprivileged/root boundary, plus an inquiry
./tools/probe/probe3-adapter     # local name, scan enable, class of device
```

Run them as an ordinary user. All three are expected to work without root. The
one exception is `SIOC_HCI_RAW_NODE_SET_DEBUG` in `probe2`, which must fail with
`EPERM`, because that is the boundary being measured.

## Target

GhostBSD, on its packaged FreeBSD 15 base. Requires the Netgraph Bluetooth
stack (`ng_ubt`, `ng_hci`, `ng_bluetooth`, `ng_l2cap`, `ng_btsocket`), which
GhostBSD loads automatically. Classic Bluetooth only, with legacy PIN pairing.

## Naming

Matches the existing GhostBSD convention, alongside NetworkMgr.

## License

BSD 3-Clause. See [`LICENSE`](LICENSE).
