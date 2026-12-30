# Security policy

## Reporting a vulnerability

Please report a vulnerability privately: on the repository's **Security** tab, choose
**Report a vulnerability**
([direct link](https://github.com/j3m7/sos/security/advisories/new)). Don't open a public
issue, pull request or discussion about it.

Include what you can: the SOS version (`version` on the console), the board, what you did and
what happened. A report stays private until a fix is released.

There is no bug bounty.

## Root over SSH

A key listed for root is root, with nothing else asked. For two factors, list the key for an
ordinary user and mark it `+sudo` (`key add alice,+sudo`): it can't log in as root, and `sudo` asks
for the console password, and not again in that session for a minute after each use
([man/sudo.txt](man/sudo.txt); what this protects and what it doesn't:
[docs/design/sudo.md](docs/design/sudo.md) §7).
