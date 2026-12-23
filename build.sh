#!/bin/sh
# Compile only. Module flags are those of /var/sysgen/Makefile.kernloadio, IP35.
cd `dirname $0` || exit 1
CPUBOARD=IP35; export CPUBOARD
rm -f umidi.o umiditool
smake -f /var/sysgen/Makefile.kernloadio umidi.o || exit 1
cc -n32 -mips3 -fullwarn -woff 1209,1174 -o umiditool umiditool.c || exit 1
nm -B umidi.o | awk '$2 == "U" { print $3 }' | sort -u > undef.txt
nm -B /unix | awk 'NF == 3 && $2 != "U" && $2 ~ /[A-Z]/ { print $3 }' > unix.txt
echo "undefined in module:" `cat undef.txt`
echo "of those, not global in /unix:"
for s in `cat undef.txt`; do fgrep -x "$s" unix.txt > /dev/null || echo "  $s"; done
echo "(end)"
nm -B umidi.o | egrep ' [A-TV-Z] '
rm -f unix.txt
ls -l umidi.o umiditool; file umidi.o umiditool; sum -r umidi.o
