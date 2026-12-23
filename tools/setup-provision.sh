#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Write a provisioning file by asking questions: the Wi-Fi networks, the hostname, the SSH keys
# to trust, for root and an everyday user (offering the public keys in ~/.ssh), the console password, the time zone, and, if
# wanted, the optional settings. The fields and their limits are those of provision.conf.example
# and tools/host/mkconfig.c; what is left blank is left out of the file and gets the board's
# default. The file holds passwords: it is written readable by you alone (mode 600), whole or
# not at all, and an existing file is replaced only after a yes.
#
#   tools/setup-provision.sh [provision.conf]    default: provision.conf in the source tree
#
# Then `just provision-check <preset>` builds the record from the file and `just provision
# <preset>` writes it to a board (docs/configuration.md, "Provisioning"). Needs a terminal.

set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-$root/provision.conf}
[[ $# -le 1 ]] || { sed -n '12p' "$0" >&2; exit 2; }
[[ -t 0 ]] || { echo "setup-provision: needs a terminal to ask its questions" >&2; exit 2; }

lines=()         # the file's "name = value" lines, in order
ssid='' pw='' host='' pick='' cpw='' tz='' v='' euser=''     # the answers (ask assigns them by name)
say() { printf '%s\n' "$@"; }
add() { lines+=("$1 = $2"); }

# ask <var> <prompt> [<default>]: a line, edited with readline; empty takes the default.
ask() {
    local -n _v=$1
    local prompt=$2 default=${3:-}
    [[ -z $default ]] || prompt="$prompt [$default]"
    read -rep "$prompt: " _v
    [[ -n $_v ]] || _v=$default
}

# ask_secret <var> <prompt>: typed twice, unseen; empty the first time means none.
ask_secret() {
    local -n _v=$1
    local again
    while :; do
        read -rsp "$2: " _v; echo
        [[ -n $_v ]] || return 0
        read -rsp "Once more: " again; echo
        [[ $_v == "$again" ]] && return 0
        say "They differ; again."
    done
}

yes_no() {          # yes_no <prompt> [y|n default]
    local answer default=${2:-n}
    read -rp "$1 [$( [[ $default == y ]] && echo Y/n || echo y/N)] " answer
    answer=${answer:-$default}
    [[ $answer =~ ^([yY]|[yY][eE][sS])$ ]]
}

say "A provisioning file for an SOS board. Blank answers take the default shown, or leave the" \
    "setting out (the board's default). Ctrl-C leaves no file behind." ""

# Wi-Fi: up to 5 networks, joined in this order.
say "== Wi-Fi (2.4 GHz, WPA2 personal)"
for n in 1 2 3 4 5; do
    if [[ $n == 1 ]]; then ask ssid "Network $n, its SSID (blank: no Wi-Fi)"
    else ask ssid "Network $n, its SSID (blank: no more)"; fi
    [[ -n $ssid ]] || break
    while ((${#ssid} > 32)); do ask ssid "At most 32 characters; the SSID"; done
    while :; do
        ask_secret pw "Its password (blank: an open network)"
        ((${#pw} == 0 || (${#pw} >= 8 && ${#pw} <= 63))) && break
        say "A WPA2 passphrase is 8 to 63 characters."
    done
    add wifi_ssid "$ssid"
    [[ -z $pw ]] || add wifi_password "$pw"
done
echo

# Hostname.
while :; do
    ask host "Hostname (sent with DHCP requests)" sos
    [[ $host =~ ^[A-Za-z0-9]([A-Za-z0-9-]{0,30}[A-Za-z0-9])?$ ]] && break
    say "Letters, digits and hyphens, not at the ends; at most 32."
done
[[ $host == sos ]] || add hostname "$host"
echo

# SSH keys: the public keys in ~/.ssh of a type the board takes, by number, or pasted lines.
# Each is trusted for root and, if one is named, an everyday user: the board's users are root
# and the names in the keys' lines (more can be added on the console with `user add`).
say "== SSH login: the public keys to trust (ssh-ed25519 or ecdsa-sha2-nistp256, up to 8)"
say "Each key logs in as root, and as one everyday user if you name one (a lowercase letter," \
    "then lowercase letters, digits, _ or -; up to 16 characters; not root)."
# The board's rule for a name (config_check_username in src/core/config.c; mkconfig applies it).
user_re='^[a-z][a-z0-9_-]{0,15}$'
user_ok() {
    [[ $1 =~ $user_re && $1 != root && $1 != console && $1 != cron && $1 != lua &&
       ! $1 =~ ^ssh[0-9]*$ && $1 != ssh-* && $1 != ecdsa-sha2-* && $1 != sk-ssh-* &&
       $1 != sk-ecdsa-* ]]
}
default_user=${USER:-${LOGNAME:-}}
user_ok "$default_user" || default_user=
while :; do
    if [[ -n $default_user ]]; then ask euser "Everyday user (- for none: root only)" "$default_user"
    else ask euser "Everyday user (blank: root only)"; fi
    [[ $euser == - ]] && euser=
    [[ -z $euser ]] && break
    user_ok "$euser" && break
    say "Not a name the board takes."
done
key_users=root${euser:+,$euser}
key_re='^(ssh-ed25519|ecdsa-sha2-nistp256) [A-Za-z0-9+/]+=*( .*)?$'
found=() ; shown=()
for f in "$HOME"/.ssh/*.pub; do
    [[ -f $f ]] || continue
    line=$(head -n1 "$f")
    [[ $line =~ $key_re ]] || continue
    found+=("$line"); shown+=("$f")
done
for i in "${!found[@]}"; do
    read -r type _ comment <<<"${found[i]}"
    printf '  %d) %s  (%s%s)\n' "$((i + 1))" "${shown[i]#"$HOME"/}" "$type" "${comment:+, $comment}"
done
keys=()
((${#found[@]} == 0)) || say "Answer with numbers from the list (1 3), or paste an authorized_keys line."
while ((${#keys[@]} < 8)); do
    if ((${#keys[@]} == 0)); then
        if ((${#found[@]} == 1)); then ask pick "Keys to trust" 1
        elif ((${#found[@]} > 1)); then ask pick "Keys to trust (blank: none)"
        else ask pick "No key in ~/.ssh; paste an authorized_keys line (blank: none)"; fi
    else
        ask pick "Another key (blank: done)"
    fi
    [[ -n $pick ]] || break
    if [[ $pick =~ ^[0-9]+([[:space:]]+[0-9]+)*$ ]]; then
        bad=
        for i in $pick; do
            ((i >= 1 && i <= ${#found[@]})) || { say "No key $i in the list."; bad=1; break; }
        done
        [[ -z $bad ]] || continue
        for i in $pick; do keys+=("${found[i - 1]}"); done
    elif [[ $pick =~ $key_re ]]; then
        keys+=("$pick")
    else
        say "Neither numbers from the list nor an ssh-ed25519 or ecdsa-sha2-nistp256 line."
    fi
done
for k in "${keys[@]}"; do add ssh_key "$key_users $k"; done
((${#keys[@]} > 0)) || say "(No key: nobody can log in over SSH; the serial console only.)"
echo

# Console password.
say "== The console password (asked before the serial console takes a command; 8 to 64" \
    "characters). Blank: the board asks whoever first uses its console to choose one."
while :; do
    ask_secret cpw "Console password"
    ((${#cpw} == 0 || (${#cpw} >= 8 && ${#cpw} <= 64))) && break
    say "8 to 64 characters."
done
[[ -z $cpw ]] || add console_password "$cpw"
echo

# Time zone: this machine's, if the bundle knows it.
bundle=$root/tz/zones.bundle
host_tz=$(readlink -f /etc/localtime 2>/dev/null | sed -n 's|.*/zoneinfo/||p')
known_zone() { [[ ! -f $bundle ]] || grep -q "^$1 " "$bundle"; }
[[ -n $host_tz ]] && known_zone "$host_tz" || host_tz=
while :; do
    ask tz "Time zone for local times, by IANA name (utc: none)" "${host_tz:-utc}"
    if [[ $tz == utc || $tz == UTC ]]; then tz=; break; fi
    known_zone "$tz" && break
    say "Not a zone in tz/zones.bundle (try e.g. Europe/Madrid, America/New_York)."
done
[[ -z $tz ]] || add tz "$tz"
echo

# The rest, behind one question.
if yes_no "More settings (Wi-Fi country, power saving, NTS server, DNS, a static address, ...)?"; then
    while :; do
        ask v "Wi-Fi country, two letters (radio rules to follow; blank: worldwide)"
        [[ -z $v || $v =~ ^[A-Za-z][A-Za-z]$ ]] && break
    done
    [[ -z $v ]] || add wifi_country "${v^^}"
    yes_no "Wi-Fi power saving (off unless on)?" && add wifi_powersave on
    while :; do
        ask v "NTS time server (blank: the firmware's default)"
        [[ ${#v} -le 63 && ! $v =~ [[:space:]] ]] && break
    done
    [[ -z $v ]] || add nts_server "$v"
    while :; do
        ask v "Hours between clock syncs, 0 to 720 (blank: 0, off)"
        [[ -z $v || ($v =~ ^[0-9]+$ && v -le 720) ]] && break
    done
    [[ -z $v || $v == 0 ]] || add nts_sync_hours "$v"
    ip4='([0-9]{1,3}\.){3}[0-9]{1,3}'
    while :; do
        ask v "DNS servers instead of the lease's, one or two addresses (blank: auto)"
        [[ -z $v || $v =~ ^$ip4( $ip4)?$ ]] && break
    done
    [[ -z $v ]] || add dns_servers "$v"
    while :; do
        ask v "Static address and gateway, as 192.168.1.50/24 192.168.1.1 (blank: DHCP)"
        [[ -z $v || $v =~ ^$ip4/[0-9]{1,2}\ $ip4$ ]] && break
    done
    [[ -z $v ]] || add ip "$v"
    while :; do
        ask v "Glitch detector: off, 0-3 (armed), or 'watch 0-3' (logged only; blank: armed at 3)"
        [[ -z $v || $v =~ ^(off|[0-3]|watch\ [0-3])$ ]] && break
    done
    [[ -z $v ]] || add glitch_detector "$v"
    while :; do
        ask v "File of trusted TLS roots to approve (\`just bundle-root-certs\` makes one; blank: none)"
        [[ -n $v ]] || break
        # shellcheck disable=SC2088  # a typed ~/, which nothing has expanded
        [[ $v != "~/"* ]] || v=$HOME/${v:2}
        [[ $v == /* ]] || v=$PWD/$v         # not beside the file, where a bare name would mean
        [[ -f $v && -r $v ]] && break
        say "No such file: $v"
    done
    [[ -z $v ]] || add roots_file "$v"
    while :; do
        ask v "RTC calibration in ppm, -64 to 63, negative for slow (blank: 0)"
        [[ -z $v || ($v =~ ^-?[0-9]+$ && v -ge -64 && v -le 63) ]] && break
    done
    [[ -z $v || $v == 0 ]] || add rtc_cal_ppm "$v"
    while :; do
        ask v "GPIO of the SD socket's card-detect switch, 0-29 (15: PiCowbell with SJ1 closed; blank: off)"
        [[ -z $v || ($v =~ ^[0-9]+$ && v -le 29) ]] && break
    done
    [[ -z $v ]] || add sd_card_detect "$v"
    while :; do
        ask v "Degrees added to the chip temperature, -15.0 to 15.0 (blank: 0)"
        [[ -z $v || $v =~ ^-?(1[0-5]|[0-9])(\.[0-9])?$ ]] && break
    done
    [[ -z $v || $v == 0 ]] || add temp_cal "$v"
    echo
fi

# The file.
content=$(
    say "# A board's configuration for tools/provision.sh (\`just provision <preset>\`), written by" \
        "# tools/setup-provision.sh on $(date +%F). It holds passwords: keep it private. Lines are" \
        "# \"name = value\"; what isn't here gets the board's default (provision.conf.example lists all)." ""
    for l in "${lines[@]}"; do say "$l"; done
)
say "== $out"
say "$content" | sed -E 's/^((wifi_|console_)password = ).*/\1(hidden)/'
echo
if [[ -e $out ]]; then
    yes_no "Replace the existing $out?" || { say "nothing written"; exit 1; }
else
    yes_no "Write it?" y || { say "nothing written"; exit 1; }
fi
tmp=$(umask 077 && mktemp "$(dirname "$out")/.provision.XXXXXX")
trap 'rm -f "$tmp"' EXIT
say "$content" > "$tmp"
chmod 600 "$tmp"
mv -f "$tmp" "$out"
trap - EXIT
say "$out written (mode 600). Next: \`just provision-check <preset>\` builds the record from it," \
    "\`just provision <preset>\` writes it to the board."
