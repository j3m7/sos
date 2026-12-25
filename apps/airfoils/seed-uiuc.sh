#!/bin/sh
# seed-uiuc.sh: fills the workstation's airfoil database with the UIUC Airfoil Coordinates
# Database (Michael Selig, University of Illinois), in its Selig-format archive.
#
#   airfoils/seed-uiuc.sh
#
# The database is $SOS_AIRFOILS, else ~/.local/share/airfoils (airfoils/DESIGN.md). Running it
# again imports what UIUC added since; an airfoil UIUC has changed since is refused, not
# replaced (entries never change: import it with import.lua --replace if wanted). NACA 4- and
# 5-digit sections are skipped: they are generated, not stored. Workstation only (curl, unzip).

set -eu

URL=https://m-selig.ae.illinois.edu/ads/archives/coord_seligFmt.zip
here=$(cd "$(dirname "$0")" && pwd)

for tool in curl unzip lua; do
  command -v "$tool" >/dev/null || { echo "seed-uiuc: needs $tool" >&2; exit 2; }
done

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/unpacked"

echo "fetching $URL"
curl -fsSL -o "$work/coord_seligFmt.zip" "$URL"
unzip -q "$work/coord_seligFmt.zip" -d "$work/unpacked"

# The archive holds coord_seligFmt/<name>.dat; import every .dat in it, wherever it is.
set +e
find "$work/unpacked" -type f -iname '*.dat' | sort | lua "$here/import.lua" -
status=$?
set -e

# import.lua exits 1 when some file was refused: the archive has a few that aren't one airfoil
# in Selig order (multi-element sets, a cowl). Those are listed above; the rest are in.
case $status in
  0|1) exit 0 ;;
  *) exit "$status" ;;
esac
