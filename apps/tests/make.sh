#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# make.sh <compiler's directory> <app> <program> <says> [<argument>...]: an app's Makefile, which is for a board, works with the
# files of the source package and no others, and has the files and options of the app's build.sh: compiled together they give
# its program byte for byte. (Compiled one by one they are laid out otherwise.) The program is then started with the arguments
# and has to say <says>. With GNU make, and the PC's build of the compiler in the place of the board's cc; $PYTHON: a Python
# that has the unicorn package.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: make.sh <compiler\'s directory> <app> <program> <says> [<argument>...]}" && pwd)
app=$2 program=$3 says=$4
shift 4
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
"$sos/sdk/tools/libc.sh" "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/want" "$work/src"
"$sos/apps/$app/build.sh" "$tcc" -O2 "$work/want/$program"

read -ra source < <(sed -n 's/^source: //p' "$sos/apps/$app/PKG.in")
for what in "${source[@]}"; do
    [[ $what != *=* ]] || continue
    if [ -e "$sos/.git" ]; then                 # what pack.py takes; root may run this in somebody's checkout
        git -c safe.directory='*' -C "$sos" ls-files -z -- "$what"
    else
        (cd "$sos" && find "$what" -type f ! -name '*.[od]' -print0)
    fi
done | (cd "$sos" && xargs -0 cp --parents -t "$work/src")
if [ -x "$tcc/thumb-tcc" ]; then            # what apps/cc/cc.c adds
    cat > "$work/cc" <<END
#!/usr/bin/env bash
t=$tcc s=$sos/sdk
first=(-B\$t -nostdlib -nostdinc -I\$s/libc/include -I\$s/libc/musl/include -I\$t/include)
case " \$* " in
*' -c '*) exec \$t/thumb-tcc "\${first[@]}" "\$@" ;;
*) exec \$t/thumb-tcc "\${first[@]}" \$s/out/start.o \$s/out/note.o "\$@" \$s/out/libc.a \$t/thumb-libtcc1.a ;;
esac
END
else                                        # the old compiler
cat > "$work/cc" <<END
#!/usr/bin/env bash
t=$tcc s=$sos/sdk
first=(-B\$t/lib -L\$t -L\$t/lib/fp -ccompat -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16
       -nostdlib -nostdinc -I\$s/libc/include -I\$s/libc/musl/include -I\$t/include)
case " \$* " in
*' -c '*) exec \$t/armv8m-tcc "\${first[@]}" "\$@" ;;
*) exec \$t/armv8m-tcc "\${first[@]}" \$s/out/start.o "\$@" \$s/out/libc.a \$s/out/libtcc1.a \$t/lib/fp/libtcc1-fp-vfpv4-sp-armv8m.a ;;
esac
END
fi
chmod +x "$work/cc"
cd "$work/src/apps/$app"
make -r -s -j8 CC="$work/cc"
python3 -I "$sos/sdk/tools/apart.py" "$program" > /dev/null
mkdir -p "$work/root/var/mail"
"${PYTHON:-python3}" "$sos/sdk/tools/run.py" "$sos" "$work/root" "$program" "$@" > "$work/said" 2>&1 || true
grep -q -- "$says" "$work/said" || { cat "$work/said"; exit 1; }
mkdir "$work/once"
sed '/^-M/d' compile.opts > "$work/once.opts"
sed 's/\.o$/.c/' link.opts >> "$work/once.opts"
"$work/cc" @"$work/once.opts" -o "$work/once/$program"
cmp "$work/once/$program" "$work/want/$program"
objs=$(make -r -n -B CC=cc | sed -n 's/.* -c .* -o //p' | sort)
[ "$objs" = "$(grep '\.o$' link.opts | sort)" ] || { echo "OBJS and link.opts differ"; exit 1; }
long=$(make -r -n -B CC=cc | awk 'length > 255 || NF > 32')
[ -z "$long" ] || { echo "too long for SOS's shell: $long"; exit 1; }
[ -z "$(make -r -n CC="$work/cc" "$program" | grep -v 'up to date' || true)" ] || { echo "made again though nothing changed"; exit 1; }
echo "$app's Makefile: passed"
