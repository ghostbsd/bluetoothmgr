# Next PR

- [ ] Rename the `addr` field to a descriptive name, in SPEC Part B and in the code.
- [ ] Remove `has_key` from the code: `hcsecd_has_key()`, the protocol and the clients (B5.2).
- [ ] Answer `powered_off` instead of `no_adapter` when the adapter is present but powered off (B6).
- [ ] Resolve the device name in A6 step 1 when `pair` has no `name`: the last scan first, then
  `Remote_Name_Request`, then a name made from the address.
- [ ] Lower the alias limit in the code from 16 to 11 characters (A2.3).
- [ ] Remove `common/keys.c`, `common/keys.h` and `tools/btmgr-keystest`, since the daemon must not read
  `hcsecd.keys` (A3.1).
- [ ] Remove `p->keys`, `BTMGR_HCSECD_KEYS` and its `mkparent()` call from `common/paths.c` and `common/paths.h`.
- [ ] Update the comments and test messages that cite removed SPEC items (A8.3, A3.4, A1.3.1, A1.2.3, A2.6, A9.1)
  in `pairing.c`, `pairing.h`, `hcsecd.c`, `session.c`, `listen.c` and the tests.
- [ ] Drop the obsolete `config_readable` comment in `daemon/src/state.h`, which still describes M2 running
  unprivileged.
- [ ] Close the rollback window: a pairing rollback can overwrite an admin's edit made during pairing.
- [ ] Decide whether the daemon may ever create `/etc/bluetooth/hosts` and `hcsecd.conf`, which `safefile_write`
  opens with `O_CREAT`.