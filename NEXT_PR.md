# Next PR

- [x] Rename the `addr` field to a descriptive name, in SPEC Part B and in the code.
- [x] Remove `has_key` from the code: `hcsecd_has_key()`, the protocol and the clients (B5.2).
- [x] Answer `powered_off` instead of `no_adapter` when the adapter is present but powered off (B6).
- [x] Resolve the device name in A6 step 1 when `pair` has no `name`: the last scan first, then
  `Remote_Name_Request`, then a name made from the address.
- [x] Lower the alias limit in the code from 16 to 11 characters (A2.3).
- [x] Remove `common/keys.c`, `common/keys.h` and `tools/btmgr-keystest`, since the daemon must not read
  `hcsecd.keys` (A3.1).
- [x] Remove `p->keys`, `BTMGR_HCSECD_KEYS` and its `mkparent()` call from `common/paths.c` and `common/paths.h`.
- [x] Update the comments and test messages that cite removed SPEC items (A8.3, A3.4, A1.3.1, A1.2.3, A2.6, A9.1)
  in `pairing.c`, `pairing.h`, `hcsecd.c`, `session.c`, `listen.c` and the tests.
- [x] Remove the `config_readable` field, which the daemon never set and the SPEC does not have.
- [x] Close the rollback window: a pairing rollback can overwrite an admin's edit made during pairing.
- [x] Pairing a device hcsecd already has a key for never finishes: the link authenticates with the old key, no
  `Link_Key_Notification` arrives, and the request ends in `timeout`.
- [x] Verify on hardware that `pair` without `name` uses the scan's name or asks the device, once `remove` exists.
- [x] Decide whether the daemon may ever create `/etc/bluetooth/hosts` and `hcsecd.conf`, which `safefile_write`
  opens with `O_CREAT`.
