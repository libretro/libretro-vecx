#!/bin/sh
# compile.sh: the hardware renderers' shader bytecode, from one source.
#
# The shaders under hw/shaders are written once, in Vulkan's GLSL, and
# every renderer that takes bytecode carries what this makes of them:
#
#   SPIR-V  hw/spirv/*.h   Vulkan       glslangValidator
#   DXBC    hw/dxbc/*.h    Direct3D 11  vkd3d-compiler (1.10 or later), or fxc
#   DXIL    hw/dxil/*.h    Direct3D 12  dxc
#   DKSH    hw/dksh/*.h    deko3d       uam (devkitPro's); left as it is without one
#           hw/dksh2/*.h   the Switch 2's, uam2 (ouncebrew's); the same
#   AIR     hw/air/*.h     Metal        gen_air.py here, with spirv-opt and the
#                                       opt of LLVM 3.5 (see gen_air.py); the same
#
# hw_gl.c and hw_d3d9.c have their GLSL and HLSL in themselves.  This is a
# developer's tool: no build runs it, and the core links nothing of it, no
# glslang, SPIRV-Cross or HLSL compiler.  Metal's AIR is made from the
# SPIR-V directly: there is no Metal source at all.  What passes between
# the tools is in a temporary directory that is deleted on exit.  Run it
# after changing a shader and commit the headers; check.sh fails a tree
# whose headers are older than their sources.
#
#   ./compile.sh         from tools/hw_shaders
#   VKD3D=<path> DXC=<path> UAM=<path> UAM2=<path> OPT=<path> ./compile.sh
#   ONLY=air OPT=<path> ./compile.sh     the AIR alone, without the others' tools
set -e
here=$(cd "$(dirname "$0")" && pwd)
src="$here/../../hw/shaders"
out="$here/../../hw"
VKD3D=${VKD3D:-vkd3d-compiler}
DXC=${DXC:-dxc}
UAM=${UAM:-uam}
UAM2=${UAM2:-uam2}

have() { command -v "$1" > /dev/null 2>&1; }
have glslangValidator || { echo "glslangValidator not found (glslang-tools)" >&2; exit 1; }
if [ -n "$OPT" ] && have "$OPT" && have spirv-opt && have python3; then
	air=1
	export OPT
else
	air=
	echo "note: spirv-opt, python3 or the opt of LLVM 3.5 not found (set OPT=, see gen_air.py), AIR not built" >&2
fi
case $ONLY in
	'') ;;
	air) [ -n "$air" ] || exit 1 ;;
	*) echo "ONLY=$ONLY: there is ONLY=air" >&2; exit 1 ;;
esac
if [ -z "$ONLY" ]; then
have spirv-cross     || { echo "spirv-cross not found" >&2; exit 1; }
have "$VKD3D" && "$VKD3D" --print-source-types 2>/dev/null | grep -q '^ *hlsl ' \
	|| { echo "an HLSL-capable vkd3d-compiler not found (set VKD3D=)" >&2; exit 1; }
have "$DXC" || { echo "dxc not found (set DXC=)" >&2; exit 1; }
have "$UAM" || echo "note: uam not found (set UAM=), DKSH not built" >&2
have "$UAM2" || echo "note: uam2 not found (set UAM2=), the Switch 2's DKSH not built" >&2
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# name  source  stage  profile  define
variants="
line_vert line.vert vert vs
line_frag line.frag frag ps
motion_vert line.vert vert vs -DMOTION
motion_frag motion.frag frag ps
screen_vert screen.vert vert vs
encode_frag encode.frag frag ps
"

emit() {
	# emit <file> <symbol> <out.h> <source> <built by>
	{
		echo "/* $4 - made by tools/hw_shaders/compile.sh, do not edit"
		echo " * built by: $5"
		echo " * source-sha256: $(sha256sum "$src/$4" | cut -d' ' -f1)"
		echo " */"
		echo "static const unsigned char $2[] = {"
		od -An -tx1 -v -w16 "$1" | sed 's/ \([0-9a-f][0-9a-f]\)/ 0x\1,/g'
		echo "};"
	} > "$3"
}

mkdir -p "$out/spirv" "$out/dxbc" "$out/dxil" "$out/dksh" "$out/dksh2" "$out/air"
glslang_by=$(glslangValidator --version | head -n 1)
vkd3d_by=$("$VKD3D" --version 2>/dev/null | head -n 1)
dxc_by=$("$DXC" --version 2>/dev/null | head -n 1)
uam_by=$("$UAM" --version 2>&1 | head -n 1 | sed 's/ - Built on.*//' || true)
uam2_by=$("$UAM2" --version 2>&1 | head -n 1 | sed 's/ Built on.*//' || true)

echo "$variants" | while read -r name file stage profile define; do
	[ -z "$name" ] && continue
	# Metal's parameters are a buffer, as Direct3D's are, and gen_air.py
	# takes a shader that is one function.  Metal has no upscaler here
	case $name in
		motion_*) ;;
		*) if [ -n "$air" ]; then
			glslangValidator -V --target-env vulkan1.0 $define -S "$stage" -o "$tmp/$name.air.spv" "$src/$file" > "$tmp/log" 2>&1 \
				&& spirv-opt --inline-entry-points-exhaustive --eliminate-dead-functions \
					"$tmp/$name.air.spv" -o "$tmp/$name.one.spv" >> "$tmp/log" 2>&1 \
				|| { echo "$name: GLSL to SPIR-V of one function failed"; cat "$tmp/log"; exit 1; }
			python3 "$here/gen_air.py" "$name" "$src/$file" "$tmp/$name.one.spv" "$out/air/$name.h" \
				|| { echo "$name: SPIR-V to AIR failed"; exit 1; }
			echo "$name: $(stat -c %s "$out/air/$name.h") bytes of AIR's header"
		fi ;;
	esac
	[ "$ONLY" != air ] || continue

	# Vulkan takes a pass's parameters as push constants
	glslangValidator -V --target-env vulkan1.0 -DPUSH $define -S "$stage" -o "$tmp/$name.spv" "$src/$file" > "$tmp/log" 2>&1 \
		|| { echo "$name: GLSL to SPIR-V failed"; cat "$tmp/log"; exit 1; }
	if have spirv-val; then
		spirv-val --target-env vulkan1.0 "$tmp/$name.spv" || { echo "$name: SPIR-V does not validate"; exit 1; }
	fi
	emit "$tmp/$name.spv" "spirv_$name" "$out/spirv/$name.h" "$file" "$glslang_by"

	glslangValidator -V --target-env vulkan1.0 $define -S "$stage" -o "$tmp/$name.d3d.spv" "$src/$file" > "$tmp/log" 2>&1 \
		|| { echo "$name: GLSL to SPIR-V failed"; cat "$tmp/log"; exit 1; }
	for sm in 50 60; do
		spirv-cross --hlsl --shader-model $sm --output "$tmp/$name.sm$sm.hlsl" "$tmp/$name.d3d.spv" > "$tmp/log" 2>&1 \
			|| { echo "$name: SPIR-V to HLSL (SM $sm) failed"; cat "$tmp/log"; exit 1; }
	done

	"$VKD3D" -x hlsl -b dxbc-tpf -p "${profile}_5_0" -e main -o "$tmp/$name.dxbc" "$tmp/$name.sm50.hlsl" > "$tmp/log" 2>&1 \
		|| { echo "$name: HLSL to DXBC failed"; cat "$tmp/log"; exit 1; }
	case $name in
		motion_*) ;;      # Direct3D 11 has no upscaler
		*) emit "$tmp/$name.dxbc" "dxbc_$name" "$out/dxbc/$name.h" "$file" "$vkd3d_by" ;;
	esac

	"$DXC" -nologo -T "${profile}_6_0" -E main -O3 -Fo "$tmp/$name.dxil" "$tmp/$name.sm60.hlsl" > "$tmp/log" 2>&1 \
		|| { echo "$name: HLSL to DXIL failed"; cat "$tmp/log"; exit 1; }
	emit "$tmp/$name.dxil" "dxil_$name" "$out/dxil/$name.h" "$file" "$dxc_by"

	case $name in
		line_*)      # deko3d has no HDR and no upscaler
			# bindings are the stage's own there, with no sets
			sed 's/set = [0-9]*, *//' "$src/$file" > "$tmp/$name.glsl"
			for sw in 1 2; do
				if [ $sw = 1 ]; then cc=$UAM; by=$uam_by; dir=dksh; else cc=$UAM2; by=$uam2_by; dir=dksh2; fi
				have "$cc" || continue
				"$cc" -s "$stage" -o "$tmp/$name.dksh" "$tmp/$name.glsl" > "$tmp/log" 2>&1 \
					|| { echo "$name: GLSL to DKSH failed"; cat "$tmp/log"; exit 1; }
				# a warning from uam is a construct the GPU only approximates
				[ ! -s "$tmp/log" ] || { echo "$name: $cc warned"; cat "$tmp/log"; exit 1; }
				emit "$tmp/$name.dksh" "dksh_$name" "$out/$dir/$name.h" "$file" "$by"
			done ;;
	esac

	[ -n "$KEEP" ] && cp "$tmp/$name.sm50.hlsl" "$KEEP/" 2>/dev/null || true
	echo "$name: $(stat -c %s "$tmp/$name.spv") bytes SPIR-V"
done
echo "done"
