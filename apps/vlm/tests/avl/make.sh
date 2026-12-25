#!/bin/sh
# Remakes the reference results from AVL 3.52 (double precision build):
#   sh make.sh [path to avl [path to an avl built with modes.patch]]
# For each case in cases.txt it writes <name>.ft and .st, AVL's machine-readable (MRF) total forces
# and stability derivatives, and the files the "also" column names: fs strip forces, hm hinge
# moments, fb body forces. For each case in modes.txt, with the second AVL, <name>.eg: the run
# cases' parameters, system matrices, eigenvalues and eigenvectors.
AVL=${1:-avl}
cd "$(dirname "$0")" || exit 1
grep -v '^#' cases.txt | while read -r name input also settings; do
  cmds=""
  for s in $settings; do cmds="$cmds$(echo "$s" | sed 's/:/ /;s/=/ /')\n"; done
  outs=""
  rm -f "$name.ft" "$name.st"
  for k in $(echo "$also" | tr ',-' '  '); do
    rm -f "$name.$k"
    outs="$outs$k $name.$k\n"
  done
  # shellcheck disable=SC2059 # the commands hold their \n
  printf "load $input.avl\noper\nmrf\n${cmds}x\nft $name.ft\nst $name.st\n${outs}\nquit\n" \
    | "$AVL" > /dev/null 2>&1
  # AVL's fb takes the titles from a wrong index and writes NULs: blank lines here
  [ ! -f "$name.fb" ] || { tr -d '\0' < "$name.fb" > "$name.tmp" && mv "$name.tmp" "$name.fb"; }
  [ -f "$name.ft" ] || echo "$name: AVL wrote nothing"
done

[ -n "$2" ] || exit 0
grep -v '^#' modes.txt | while read -r name input mass run settings; do
  cmds=""
  for s in $settings; do
    case $s in
      m:* | c1:* | c2:*) cmds="$cmds${s%%:*}\n$(echo "${s#*:}" | sed 's/=/ /')\n\n" ;;
      *) cmds="$cmds$(echo "$s" | sed 's/:/ /;s/=/ /')\n" ;;
    esac
  done
  top=""
  [ "$mass" = - ] || top="${top}mass $mass\n"
  [ "$run" = - ] || top="${top}case $run\n"
  [ "$mass" = - ] || top="${top}mset 0\n"
  rm -f modes.out "$name.eg"
  # shellcheck disable=SC2059 # as above
  printf "load $input.avl\n${top}oper\n${cmds}\nmode\nn\n\nquit\n" | "$2" > /dev/null 2>&1
  [ -f modes.out ] && mv modes.out "$name.eg" || echo "$name: AVL wrote nothing"
done
