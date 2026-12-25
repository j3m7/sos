#!/bin/sh
# install.sh: installs geom, foil, vlm and the airfoil tools in a user's home on an SOS board.
#
#   ./install.sh [<user>@]<host>
#
# Over SFTP, as that user: the programs go to ~/apps, a directory each as here, and their launchers (<app>/bin)
# to ~/bin, marked to run, so its name starts it (SOS docs/lua.md, "Running by name"). Run it
# again to update. It touches only its own files; ~/airfoils, the airfoil database, is left alone.
# The programs need an SOS with lfs: a board that says it has none is left as it is. $SFTP and $SSH are
# the sftp and ssh commands (tests).

set -eu
[ $# -eq 1 ] || { echo "usage: ./install.sh [<user>@]<host>" >&2; exit 2; }
target=$1
cd "$(dirname "$0")"
sftp=${SFTP:-sftp}
ssh=${SSH:-ssh}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# Where the login lands, and any launchers already there. Root starts at /, and its scripts run as
# "nobody", who can't write a home: refused.
{
  echo pwd
  for f in */bin/*; do echo "-get bin/${f##*/} $work/${f##*/}"; done
} > "$work/look"
$sftp -q -b "$work/look" "$target" > "$work/out" 2> "$work/err" ||
  { cat "$work/err" >&2; exit 1; }
home=$(sed -n 's/^Remote working directory: //p' "$work/out")
case $home in
  /home/?*) ;;
  *) echo "install.sh: $target starts at '$home', not in a home: log in as an ordinary user" >&2
     exit 1 ;;
esac
for f in */bin/*; do
  old=$work/${f##*/}
  if [ -e "$old" ] && ! grep -q 'installed by install.sh' "$old"; then
    echo "install.sh: $home/bin/${f##*/} is another program; nothing installed" >&2
    exit 1
  fi
done

# An older SOS would be left with programs that only say it is too old. BatchMode: no second question for
# a password; a board that gives no answer is installed on.
echo "The programs need an SOS with lfs (sos #1765)."
if printf '%s\n' "lua -e 'print(pcall(require, \"lfs\"))'" exit |
   $ssh -T -o BatchMode=yes -o ConnectTimeout=15 "$target" 2> /dev/null | grep -q "module 'lfs' not found"; then
  echo "install.sh: $target has an older one; nothing installed. Update its image first" >&2
  exit 1
fi

{
  echo "-mkdir bin"
  echo "-mkdir apps"
  for d in files geom tui foil vlm airfoils mailfilter web; do
    echo "-mkdir apps/$d"
    for f in "$d"/*.lua; do
      case $f in
        */demo.lua|*/tui_ansi.lua|*/hostjson.lua|*/hostlfs.lua|*/labench.lua|*/boardprof.lua|web/host.lua) continue ;;
      esac
      echo "put $f apps/$f"
    done
  done
  # From before files/fs.lua.
  echo "-rm apps/foil/files.lua"
  echo "-rm apps/vlm/files.lua"
  # The launchers last: a name works only once its program is all there.
  for f in */bin/*; do
    echo "put $f bin/${f##*/}"
    echo "chmod 755 bin/${f##*/}"
  done
} > "$work/batch"
$sftp -q -b "$work/batch" "$target" > "$work/out" 2> "$work/err" ||
  { cat "$work/err" >&2; echo "install.sh: stopped; run it again to finish" >&2; exit 1; }
echo "installed in $home:$(for f in */bin/*; do printf ' %s' "${f##*/}"; done)"
