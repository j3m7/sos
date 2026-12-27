# vpnconf: a WireGuard file from what a VPN provider gives

SOS sets its tunnel up from a standard WireGuard file (`wg import`, `man wg`). **If your provider lets you
download one, you don't need this.** Look in your account first: NordVPN is reported to have begun offering
them too. For a provider that gives the same settings in another form, this makes the file.

```
vpnconf <provider> <key file> <servers file> <out file>
```

## NordVPN

On a computer, with an access token from the account's page for manual setup:

```
read -rs TOKEN; printf 'user = "token:%s"\n' "$TOKEN" | curl -K - -o key.json https://api.nordvpn.com/v1/users/services/credentials
curl -g -o servers.json 'https://api.nordvpn.com/v1/servers/recommendations?filters[servers_technologies][identifier]=wireguard_udp&limit=1'
scp key.json servers.json <user>@<board>:
```

`&filters[country_id]=228` takes a server in one country (228: the United States; `/v1/servers/countries` has the
numbers). Then on the board:

```
vpnconf nordvpn key.json servers.json nord.conf      # says to 'chmod 600 nord.conf' the first time
fw policy wg closed                                  # as root, from here on: nobody comes in through the provider
wg import nord.conf
wg on
route add default wg
rm key.json servers.json nord.conf
```

- **Tried:** the servers file, with a real answer of 2026-12-27. **Not tried:** the key file and a connection, for
  want of an account. The address (10.5.0.2), the DNS servers (103.86.96.100, 103.86.99.100) and the port (51820)
  aren't in the answers: they are the ones other programs for NordVPN use.
- **One server:** when it is taken out of service the tunnel stops, and what the route sends there is lost, not sent over Wi-Fi. Do it again
  with another one.

## Another provider

A function in [providers.lua](providers.lua) that finds the settings in the provider's text, and a test with a
real answer whose keys are replaced.
