#!/bin/sh
# build.sh: devkitPro's deko3d, with its checks on, as a library for this
# machine: libdeko3d_host.a beside hw_host.  The functions hw_host_dk.c
# stands in front of are there as real_*.
#
#   DEKO3D=<deko3d's sources> DEKOTOOLS=<where dekodef and dekomme are> deko3d/build.sh
#
# Both are at github.com/devkitPro; nothing of theirs is in this tree.
set -e
here=$(cd "$(dirname "$0")" && pwd)
src="${DEKO3D:?set DEKO3D to the sources of deko3d}/source"
tools="${DEKOTOOLS:+$DEKOTOOLS/}"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for d in "$src"/maxwell/*.def; do
	n=$(basename "$d" .def)
	case $n in
		*_3d) "${tools}dekodef" -h "$tmp/$n.h" -m "$tmp/$n.mme" "$d" ;;
		*)    "${tools}dekodef" -h "$tmp/$n.h" "$d" ;;
	esac
done
"${tools}dekomme" -o "$tmp/mme_macros.h" "$tmp/engine_3d.mme" "$src"/maxwell/*.mme
sed -n 's/^.*real_\(dk[A-Za-z]*\)(.*;.*REAL.*$/\1 real_\1/p' "$here/../hw_host_dk.c" > "$tmp/names"
for f in "$src"/*.cpp "$src"/maxwell/*.cpp; do
	n=$(basename "$f" .cpp)
	# a window's, and what is written in the Switch's own assembly
	case $n in dk_swapchain|dk_variable) continue ;; esac
	${CXX:-g++} -std=gnu++17 -O1 -g -w -fno-rtti -fno-exceptions -DDEBUG -D__DK_INTERNAL__ \
		-I"$here" -I"$tmp" -I"$src" -I"$src/maxwell" -I"$DEKO3D/include" -c "$f" -o "$tmp/$n.o"
	objcopy --redefine-syms="$tmp/names" "$tmp/$n.o"
done
rm -f "$here/../libdeko3d_host.a"
ar rcs "$here/../libdeko3d_host.a" "$tmp"/*.o
