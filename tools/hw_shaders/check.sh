#!/bin/sh
# check.sh: the shader bytecode in the tree was made from the shaders in
# the tree.  Every header compile.sh writes records the hash of its
# source; a shader changed without a rebuild fails here.  Needs nothing
# but sha256sum, so it runs anywhere.
here=$(cd "$(dirname "$0")" && pwd)
src="$here/../../hw/shaders"
out="$here/../../hw"
fail=0
n=0
for h in "$out"/spirv/*.h "$out"/dxbc/*.h "$out"/dxil/*.h "$out"/dksh/*.h "$out"/dksh2/*.h "$out"/air/*.h; do
	[ -f "$h" ] || continue
	file=$(sed -n '1s|^/\* \([^ ]*\) - made by.*|\1|p' "$h")
	want=$(sed -n 's|^ \* source-sha256: ||p' "$h")
	have=$(sha256sum "$src/$file" 2>/dev/null | cut -d' ' -f1)
	n=$((n + 1))
	if [ -z "$file" ] || [ "$want" != "$have" ]; then
		echo "STALE  ${h#$out/}: $file changed since it was built; run tools/hw_shaders/compile.sh"
		fail=1
	fi
done
# every renderer has what it includes
for need in spirv/line_vert.h spirv/line_frag.h spirv/motion_vert.h spirv/motion_frag.h \
            spirv/screen_vert.h spirv/encode_frag.h \
            dxbc/line_vert.h dxbc/line_frag.h dxbc/screen_vert.h dxbc/encode_frag.h \
            dxil/line_vert.h dxil/line_frag.h dxil/motion_vert.h dxil/motion_frag.h \
            dxil/screen_vert.h dxil/encode_frag.h \
            dksh/line_vert.h dksh/line_frag.h dksh2/line_vert.h dksh2/line_frag.h \
            air/line_vert.h air/line_frag.h air/screen_vert.h air/encode_frag.h; do
	[ -f "$out/$need" ] || { echo "MISSING  $need"; fail=1; }
done
# and nothing of the toolchain's intermediate language is in the tree
if find "$out" -name '*.hlsl' | grep -q .; then
	echo "HLSL in the tree: Direct3D 11 and 12 carry bytecode only"
	fail=1
fi
if find "$out" -name '*.metal' | grep -q .; then
	echo "Metal source in the tree: the Metal renderer carries AIR only"
	fail=1
fi
[ $fail = 0 ] && echo "hw_shaders: $n bytecode headers match their sources"
exit $fail
