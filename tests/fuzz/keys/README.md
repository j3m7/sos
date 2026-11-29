# Test user keys for the SSH fuzz targets

`user-INSECURE-ed25519` and `user-INSECURE-ecdsa` are SSH user keys whose private halves are
public in this repository on purpose. The fuzz targets' server (`tests/fuzz/ssh_server.c`) trusts
them, and `tests/fuzz/record-ssh.sh` logs in with them to record the `fuzz_ssh` seeds.

They open nothing else. Never add them to a board's `authorized_keys`, and never use them
anywhere a key has to keep anything out.

The server holds their public halves (`*.pub`) as base64 constants. If you replace a key, update
`trusted_b64` in `tests/fuzz/sshd_harness.c` and run `tests/fuzz/record-ssh.sh` and
`tests/fuzz/record-sshd.sh` again.
