#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# make.sh <compiler's directory>: the Makefile, which is for a board, works with the files of the source package and no others, and
# has the files and options of build.sh: compiled together they give its program byte for byte. (Compiled one by one they are
# laid out otherwise.) With GNU make, and the PC's build of the compiler in the place of the board's cc; $PYTHON as in reader.sh.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: make.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
"$sos/sdk/tools/libc.sh" "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/want" "$work/src"
"$sos/apps/mail/build.sh" "$tcc" -O2 "$work/want/pmail"

read -ra source < <(sed -n 's/^source: //p' "$sos/apps/mail/PKG.in")
for what in "${source[@]}"; do
    [[ $what != *=* ]] || continue
    if [ -e "$sos/.git" ]; then                 # what pack.py takes; root may run this in somebody's checkout
        git -c safe.directory='*' -C "$sos" ls-files -z -- "$what"
    else
        (cd "$sos" && find "$what" -type f ! -name '*.[od]' -print0)
    fi
done | (cd "$sos" && xargs -0 cp --parents -t "$work/src")
cat > "$work/cc" <<END                      # what apps/cc/cc.c adds
#!/usr/bin/env bash
t=$tcc s=$sos/sdk
first=(-B\$t/lib -L\$t -L\$t/lib/fp -ccompat -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16
       -nostdlib -nostdinc -I\$s/libc/include -I\$s/libc/yasos -I\$t/include)
case " \$* " in
*' -c '*) exec \$t/armv8m-tcc "\${first[@]}" "\$@" ;;
*) exec \$t/armv8m-tcc "\${first[@]}" \$s/out/sos.o "\$@" \$s/out/libc.a \$s/out/libtcc1.a \$t/lib/fp/libtcc1-fp-vfpv4-sp-armv8m.a ;;
esac
END
chmod +x "$work/cc"
cd "$work/src/apps/mail"
make -r -s -j8 CC="$work/cc"
python3 -I "$sos/sdk/tools/apart.py" pmail > /dev/null
mkdir -p "$work/root/var/mail"
"${PYTHON:-python3}" "$sos/sdk/tools/run.py" "$sos" "$work/root" pmail accounts > "$work/said" 2>&1 || true
grep -q 'no accounts' "$work/said" || { cat "$work/said"; exit 1; }
mkdir "$work/once"
sed '/^-M/d' compile.opts > "$work/once.opts"
sed 's/\.o$/.c/' link.opts >> "$work/once.opts"
"$work/cc" @"$work/once.opts" -o "$work/once/pmail"
cmp "$work/once/pmail" "$work/want/pmail"
objs=$(make -r -n -B CC=cc | sed -n 's/.* -c .* -o //p' | sort)
[ "$objs" = "$(grep '\.o$' link.opts | sort)" ] || { echo "OBJS and link.opts differ"; exit 1; }
long=$(make -r -n -B CC=cc | awk 'length > 255 || NF > 32')
[ -z "$long" ] || { echo "too long for SOS's shell: $long"; exit 1; }
[ -z "$(make -r -n CC="$work/cc" pmail | grep -v 'up to date' || true)" ] || { echo "made again though nothing changed"; exit 1; }
echo "the mail program's Makefile: passed"
