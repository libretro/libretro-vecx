# Regression lane: every renderer draws the same picture, and draws it
# without asking the GPU for anything.
#
# hw_host is a headless frontend: OpenGL of every flavour through EGL on
# Mesa's software rasterizer, Vulkan on lavapipe under the validation
# layer, and with check-d3d Direct3D under Wine.  It plays the game in the
# console's own ROM, so no content is needed.  check fails when
#   - the software picture is not the same drawn into memory the frontend
#     lends, whatever its rows' length, or in another pixel format
#   - a renderer falls back to software, raises an error, asks the context
#     for its state while drawing, or draws another picture than ES3; one
#     whose first row is the top one may differ by the pixels an edge goes
#     right through the middle of
#   - Auto does not follow the frontend's video driver
#   - a frame reaches the upscaler without depth and motion, or following
#     the motion back does not find the last picture
#   - an option changed while playing gives a frame larger than the
#     frontend was told of
#
#   make -f Makefile.libretro
#   make -C tests/hw_host check
#
# Needs Mesa's EGL and Vulkan software drivers and the validation layer
# (libegl1-mesa-dev, mesa-vulkan-drivers, libvulkan-dev,
# vulkan-validationlayers).  SAN= builds the host under a sanitizer, to be
# paired with a core built the same way.

CORE   ?= ../../vecx_libretro.so
CFLAGS ?= -O1 -g -Wall -W -Wno-unused-parameter
CFLAGS += -I../../libretro-common/include
ifneq ($(SAN),)
CFLAGS += -fsanitize=$(SAN) -fno-omit-frame-pointer
endif
LVP    ?= /usr/share/vulkan/icd.d/lvp_icd.json
# the title, the game's start, play
PLAY   ?= frames=1000 press=200 dump=101,303,604,703,804,993 vecx_res_hw=434x540
UPSCALE ?= frames=1000 press=200 follow=700 upscale=412x512
RUN     = run() { "$$@" >check.txt 2>check.log || { cat check.txt check.log; echo "FAILED: $$*"; exit 1; }; }

all: hw_host

hw_host: hw_host.c hw_host_vk.c hw_host.h
	$(CC) $(CFLAGS) -o $@ hw_host.c hw_host_vk.c -ldl -lEGL -lvulkan -lm

check: all
	@$(RUN); export VK_ICD_FILENAMES=$(LVP) HOST_VK_VALIDATE=1; h="./hw_host $(CORE)"; \
	for m in 1 4; do \
	   run $$h $(PLAY) out=check_s$$m vecx_renderer=software vecx_res_multi=$$m; \
	   for how in lend=0 lend=37 no565=1 nodupe=1; do \
	      run $$h $(PLAY) out=check_cmp vecx_renderer=software vecx_res_multi=$$m $$how against=check_s$$m near=0; \
	   done; \
	done; echo "software: the same picture lent, padded and in either format"; \
	run $$h $(PLAY) out=check_es3 vecx_renderer=es3 expect="drawing as ES3"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=gl1 against=check_es3 expect="drawing as OpenGL 1.x"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=arb2 against=check_es3 expect="drawing as ARB2"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=es2 against=check_es3 expect="drawing as ES2"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=es31 against=check_es3 expect="persistent stream"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=vulkan against=check_es3 off=300 expect="Vulkan renderer"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=es31 without=glBufferStorage against=check_es3 expect="mapped stream"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=es31 without=glMapBufferRange expect="could not start"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=es2 without=glMapBuffer against=check_es3 expect="drawing as ES2"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=es2 without=glCreateShader against=check_es3 expect="drawing as ARB2"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=es2 without=glGenBuffers against=check_es3 expect="drawing as OpenGL 1.x"; \
	echo "hardware: OpenGL 1.x to 4.x and Vulkan draw one picture"; \
	run $$h $(PLAY) out=check_br vecx_renderer=es3 vecx_line_brightness=20 vecx_bloom_width=16x vecx_line_color=Green; \
	for r in gl1 arb2 vulkan; do \
	   run $$h $(PLAY) out=check_cmp vecx_renderer=$$r vecx_line_brightness=20 vecx_bloom_width=16x \
	      vecx_line_color=Green against=check_br near=6 off=600; \
	done; \
	run $$h $(PLAY) out=check_hdr hdr=1 vecx_renderer=es3 vecx_color_format=hdr10; \
	for r in es31 vulkan; do \
	   run $$h $(PLAY) out=check_cmp hdr=1 vecx_renderer=$$r vecx_color_format=hdr10 against=check_hdr off=300; \
	done; \
	run $$h $(PLAY) out=check_cmp hdr=0 vecx_renderer=es3 vecx_color_format=hdr10 against=check_es3; \
	echo "brighter than white, and as HDR10, alike too"; \
	run $$h frames=60 driver=none expect="drawing in software"; \
	run $$h frames=60 driver=gl expect="drawing as ES2"; \
	run $$h frames=60 driver=core expect="drawing as ES3.1"; \
	run $$h frames=60 driver=vulkan expect="Vulkan renderer"; \
	run $$h frames=60 driver=vulkan vecx_renderer=es3 expect="is not available here"; \
	run $$h frames=60 vecx_renderer=es3 without=glDrawElements expect="could not start"; \
	run $$h $(PLAY) out=check_cmp vecx_renderer=es3 without=glDrawElements against=check_s1 near=0; \
	echo "Auto follows the driver, and software takes over"; \
	run $$h $(UPSCALE) vecx_renderer=vulkan; \
	grep -q '^option vecx_res_hw hidden' check.txt \
	   || { echo "FAILED: the resolution stayed on show under the upscaler"; exit 1; }; grep '^upscaler' check.txt; \
	run $$h $(UPSCALE) vecx_renderer=vulkan hdr=1 vecx_color_format=hdr10; \
	for r in es3 es31 vulkan software; do \
	   run $$h frames=400 vecx_renderer=$$r set=vecx_res_hw:1648x2048@100 set=vecx_res_multi:4@100 \
	      set=vecx_line_width:9@200 set=vecx_res_hw:434x540@250 save=150 load=300; \
	   grep -q '^av info' check.txt || { echo "FAILED: $$r grew past what the frontend was told"; exit 1; }; \
	done; \
	for n in 4 50; do HOST_VK_SKIP=$$n run $$h frames=400 vecx_renderer=vulkan; done; \
	run $$h frames=600 press=200 unread=1 vecx_renderer=es31; \
	echo "hw_host: passed"

# The Direct3D renderers, with the Windows core under Wine: wined3d for 9
# and 11, vkd3d-proton for 12, whose two DLLs are looked for in VKD3D (what
# Wine 9 has of its own does not take DXIL).  Needs a display (xvfb-run).
#
#   make -f Makefile.libretro platform=win CC=x86_64-w64-mingw32-gcc
#   xvfb-run make -C tests/hw_host check-d3d VKD3D=/path/to/vkd3d-proton/x64
MINGW  ?= x86_64-w64-mingw32-gcc
DLL    ?= ../../vecx_libretro.dll
VKD3D  ?= .
WINE   ?= env -i HOME="$$HOME" PATH="$$PATH" DISPLAY="$$DISPLAY" XAUTHORITY="$$XAUTHORITY" WINEPREFIX="$(abspath .)/check_wine" \
	WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml=;d3d12,d3d12core=n,b" VK_ICD_FILENAMES=$(LVP)
D3DHOST = $(WINE) wine hw_host_d3d.exe $(DLL)

hw_host_d3d.exe: hw_host.c hw_host_d3d.c hw_host.h
	$(MINGW) -O1 -g -Wall -W -Wno-unused-parameter -DHOST_D3D -I../../libretro-common/include \
	   -o $@ hw_host.c hw_host_d3d.c -ld3d9 -ld3d11 -ld3d12 -ldxguid -static-libgcc

check-d3d: hw_host_d3d.exe
	@for f in d3d12.dll d3d12core.dll; do [ $(VKD3D)/$$f -ef $$f ] || cp $(VKD3D)/$$f . || exit 1; done; \
	test -f check_es3_0993.ppm || { echo "run check first: its pictures are what these are held up against"; exit 1; }; \
	$(RUN); \
	run $(D3DHOST) $(PLAY) out=check_cmp vecx_renderer=software against=check_s1 near=0; \
	for r in d3d9 d3d11 d3d12; do \
	   run $(D3DHOST) $(PLAY) out=check_cmp driver=$$r against=check_es3 off=300 expect="Direct3D"; \
	   echo "$$r: $$(grep -c '^against' check.txt) pictures like OpenGL's"; \
	   run $(D3DHOST) $(PLAY) out=check_cmp driver=$$r vecx_line_brightness=20 vecx_bloom_width=16x \
	      vecx_line_color=Green against=check_br near=6 off=600; \
	   run $(D3DHOST) frames=400 driver=$$r set=vecx_res_hw:1648x2048@100 set=vecx_res_hw:434x540@250; \
	done; \
	for r in d3d11 d3d12; do \
	   run $(D3DHOST) $(PLAY) out=check_cmp driver=$$r hdr=1 vecx_color_format=hdr10 against=check_hdr off=300; \
	   run $(WINE) HOST_D3D_V1=1 wine hw_host_d3d.exe $(DLL) $(PLAY) out=check_cmp driver=$$r \
	      against=check_es3 off=300 expect="interface version 1"; \
	done; \
	run $(D3DHOST) $(UPSCALE) driver=d3d12; grep '^upscaler' check.txt; \
	echo "hw_host: Direct3D passed"

# The deko3d renderer, against devkitPro's own library: its sources are
# built for this machine with its checks on, over a stand-in for libnx
# (deko3d/), and what it lets through OpenGL draws, a frame behind
# (hw_host_dk.c).  Fails on a call the library would refuse, a wait for
# the GPU, memory written or given back that the GPU has still to use, no
# way on where there is no memory, and a picture that is not ES3's, on the
# Switch's device or the Switch 2's.  Where the frontend has no deko3d
# linked in, the same core has to load and software to take over.
#
#   git clone https://github.com/devkitPro/deko3d
#   git clone https://github.com/devkitPro/dekotools   (built with meson)
#   make -C tests/hw_host check-deko3d DEKO3D=/path/to/deko3d DEKOTOOLS=/path/to/dekotools/build
DEKO3D    ?= deko3d-sources
DEKOTOOLS ?=
DKFLAGS    = -Ideko3d -I$(DEKO3D)/include -DHOST_DEKO3D

libdeko3d_host.a: deko3d/build.sh deko3d/switch.h hw_host_dk.c
	DEKO3D=$(DEKO3D) DEKOTOOLS=$(DEKOTOOLS) deko3d/build.sh

hw_host_dk: hw_host.c hw_host_vk.c hw_host_dk.c hw_host.h libdeko3d_host.a
	$(CC) $(CFLAGS) $(DKFLAGS) -rdynamic -o $@ hw_host.c hw_host_vk.c hw_host_dk.c \
	   -Wl,--whole-archive libdeko3d_host.a -Wl,--no-whole-archive -lstdc++ -ldl -lEGL -lGL -lvulkan -lm

# the Switch 2's library is deko3d under another name
s2/drako3d.h:
	@mkdir -p s2; echo '#include <deko3d.h>' > $@

hw_host_dk_s2: hw_host.c hw_host_vk.c hw_host_dk.c hw_host.h libdeko3d_host.a s2/drako3d.h
	$(CC) $(CFLAGS) -D__SWITCH2__ -Is2 $(DKFLAGS) -rdynamic -o $@ hw_host.c hw_host_vk.c hw_host_dk.c \
	   -Wl,--whole-archive libdeko3d_host.a -Wl,--no-whole-archive -lstdc++ -ldl -lEGL -lGL -lvulkan -lm

vecx_deko3d_s2.so: S2 = -D__SWITCH2__ -Is2
vecx_deko3d_s2.so: s2/drako3d.h
vecx_deko3d.so vecx_deko3d_s2.so: FORCE
	$(CC) $(S2) -shared -fPIC -O2 -g -std=gnu11 $(if $(SAN),-fsanitize=$(SAN)) -D__LIBRETRO__ -DINLINE=inline -DHAVE_STDINT_H -DHAVE_STRINGS_H \
	   -DHAVE_INTTYPES_H -DHAVE_HW_RENDER -DHAVE_HW_GL -DHAVE_HW_DEKO3D -I../.. -I../../libretro-common/include \
	   -I$(DEKO3D)/include -o $@ $(addprefix ../../,e6809.c vecx_psg.c libretro.c vecx.c hw/hw_main.c hw/hw_gl.c hw/hw_dk.c) -lm

check-deko3d: hw_host hw_host_dk hw_host_dk_s2 vecx_deko3d.so vecx_deko3d_s2.so
	@test -f check_es3_0993.ppm || { echo "run check first: its pictures are what these are held up against"; exit 1; }; \
	$(RUN); h="./hw_host_dk ./vecx_deko3d.so"; \
	run $$h $(PLAY) out=check_cmp driver=deko3d against=check_es3 expect="deko3d renderer"; \
	echo "deko3d: $$(grep -c '^against' check.txt) pictures like OpenGL's"; \
	run ./hw_host_dk_s2 ./vecx_deko3d_s2.so $(PLAY) out=check_cmp driver=deko3d against=check_es3 expect="deko3d renderer"; \
	echo "deko3d, the Switch 2's: $$(grep -c '^against' check.txt) pictures like OpenGL's"; \
	run $$h $(PLAY) out=check_cmp driver=deko3d vecx_line_brightness=20 vecx_bloom_width=16x \
	   vecx_line_color=Green against=check_br; \
	run $$h $(PLAY) out=check_cmp driver=deko3d hdr=1 vecx_color_format=hdr10 against=check_es3; \
	for n in 1 3 4 50; do \
	   HOST_DK_SKIP=$$n run $$h frames=600 press=200 driver=deko3d save=150 load=300 \
	      set=vecx_res_hw:1648x2048@100 set=vecx_line_width:9@200 set=vecx_res_hw:434x540@250; \
	   grep -q '^av info' check.txt || { echo "FAILED: deko3d grew past what the frontend was told"; exit 1; }; \
	done; \
	for n in 1 2 4; do \
	   HOST_DK_NOMEM=$$n run $$h $(PLAY) out=check_cmp driver=deko3d against=check_s1 near=0 expect="could not start"; \
	done; \
	for n in 5 6 7 8 9 10 11 12; do \
	   HOST_DK_NOMEM=$$n run $$h $(PLAY) out=check_cmp driver=deko3d against=check_es3; \
	done; \
	run ./hw_host ./vecx_deko3d.so $(PLAY) out=check_cmp driver=deko3d against=check_s1 near=0 \
	   expect="built without deko3d"; \
	run ./hw_host ./vecx_deko3d.so $(PLAY) out=check_cmp driver=core against=check_es3; \
	echo "hw_host: deko3d passed"

FORCE:

clean:
	rm -f hw_host_dk hw_host_dk_s2 libdeko3d_host.a vecx_deko3d.so vecx_deko3d_s2.so
	rm -rf s2
	rm -f hw_host hw_host_d3d.exe d3d12.dll d3d12core.dll check_*.ppm check.txt check.log vkd3d-proton.cache
	rm -rf check_wine

.PHONY: all check check-d3d check-deko3d clean FORCE
