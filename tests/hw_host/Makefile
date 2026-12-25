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

#
# The Metal renderer has two lanes of its own, check-metal and
# check-metal-mac: see there.

CORE   ?= ../../vecx_libretro.so
CFLAGS ?= -O1 -g -Wall -W -Wno-unused-parameter
CFLAGS += -I../../libretro-common/include
ifneq ($(SAN),)
CFLAGS += -fsanitize=$(SAN) -fno-omit-frame-pointer
endif
LVP    ?= /usr/share/vulkan/icd.d/lvp_icd.json
# the title, the game's start, play
PLAY   ?= frames=1000 press=200 dump=101,303,604,703,804,993 vecx_res_hw=434x540
# one picture of play at every resolution the option has
SIZES  ?= 515x640 580x720 618x768 824x1024 845x1050 869x1080 966x1200 1159x1440 1648x2048
SIZE   ?= frames=805 press=200 dump=804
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
	for n in 1 3; do run $$h $(PLAY) out=check_run$$n vecx_renderer=es3 again=$$n; grep ' pictures in ' check.txt > check_run$$n.txt; done; \
	run $$h $(PLAY) out=check_st vecx_renderer=es3 save=350 load=650; \
	for s in $(SIZES); do run $$h $(SIZE) out=check_$$s vecx_res_hw=$$s vecx_renderer=es3; done; \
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

vecx_deko3d.so: FORCE
	$(CC) -shared -fPIC -O2 -g -std=gnu11 $(if $(SAN),-fsanitize=$(SAN)) -D__LIBRETRO__ -DINLINE=inline -DHAVE_STDINT_H -DHAVE_STRINGS_H \
	   -DHAVE_INTTYPES_H -DHAVE_HW_RENDER -DHAVE_HW_GL -DHAVE_HW_DEKO3D -I../.. -I../../libretro-common/include \
	   -I$(DEKO3D)/include -o $@ $(addprefix ../../,e6809.c vecx_psg.c libretro.c vecx.c hw/hw_main.c hw/hw_gl.c hw/hw_dk.c) -lm

check-deko3d: hw_host hw_host_dk vecx_deko3d.so
	@test -f check_es3_0993.ppm || { echo "run check first: its pictures are what these are held up against"; exit 1; }; \
	$(RUN); h="./hw_host_dk ./vecx_deko3d.so"; \
	run $$h $(PLAY) out=check_cmp driver=deko3d against=check_es3 expect="deko3d renderer"; \
	echo "deko3d: $$(grep -c '^against' check.txt) pictures like OpenGL's"; \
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

# Metal, without a Mac: Metal and the Objective-C runtime are a stand-in
# (metal/mtlsim.h) that holds the renderer to Metal's rules and draws by
# running the shaders: metal/air_native.py makes this machine's code of the
# AIR in hw/air, the bytes the core hands to Metal.  The frontend goes
# about frames as RetroArch's Metal driver does (hw_host_mtl.c), and what is
# drawn is held up against what OpenGL drew in check.  The core has Metal
# and no other renderer, which has to link too.  Fails on a rule broken, a
# picture that is not OpenGL's, one drawn into while the frontend still
# reads it, a frame dropped with the GPU no further behind than the
# frontend's indices, and no way on where there is no memory.  x86-64 only;
# needs clang and llvm-dis (LLVM 14 to 18).
#
#   make -C tests/hw_host check check-metal
CLANG     ?= clang
CORE_MTL  ?= ./vecx_metal.so
AIR_SRC    = $(wildcard ../../hw/air/*.h)
AIR_OBJ    = $(patsubst ../../hw/air/%.h,metal/native/%.o,$(AIR_SRC))
# where the frontend has one to four indices, the index stands still for a
# fast-forward, and the GPU is late, or later than the renderer has slots
MTL_PACES ?= FRAMES=1 FRAMES=2 FRAMES=4 SKIP=4 SKIP=50 LAG=0 LAG=3 LAG=9 "SKIP=3 HOST_MTL_LAG=9" \
             "THROTTLE=1 HOST_MTL_LAG=9"
# and where the frontend draws from a picture only when its index has come
# round again: every frame is looked at, and has to be what was handed over
MTL_LATE  ?= LATE=1 "LATE=1 HOST_MTL_FRAMES=1" "LATE=1 HOST_MTL_FRAMES=4 HOST_MTL_SKIP=3" "LATE=1 HOST_MTL_LAG=9"
CHANGES    = set=vecx_res_hw:1648x2048@100 set=vecx_line_width:9@200 set=vecx_res_hw:434x540@250

metal/native/air_native.c: metal/air_native.py $(AIR_SRC)
	@mkdir -p metal/native
	python3 metal/air_native.py metal/native $(AIR_SRC)

metal/native/%.o: metal/native/air_native.c
	$(CLANG) -O2 -w -c -x ir metal/native/$*.ll -o $@

hw_host_mtl: hw_host.c hw_host_mtl.c hw_host.h metal/mtlsim.c metal/mtlsim.h metal/native/air_native.c $(AIR_OBJ)
	$(CC) $(CFLAGS) -O3 -DHOST_METAL -DHOST_MTLSIM -isystem metal -Imetal -rdynamic -o $@ \
	   hw_host.c hw_host_mtl.c metal/mtlsim.c metal/native/air_native.c $(AIR_OBJ) -ldl -lm

# vecx_metal_few.so: hardly any room for vertices, which has to grow, and
# few to a draw, so that a frame takes many
vecx_metal_few.so: MTL_DEFINES = -DMTL_QUADS=1u -DVHW_QUADS_PER_DRAW=16u
vecx_metal.so vecx_metal_few.so: FORCE
	$(CC) -shared -fPIC -O2 -g $(if $(SAN),-fsanitize=$(SAN) -fno-omit-frame-pointer) -D__LIBRETRO__ -DINLINE=inline \
	   -DHAVE_STDINT_H -DHAVE_STRINGS_H -DHAVE_INTTYPES_H -DHAVE_HW_RENDER -DHAVE_HW_METAL $(MTL_DEFINES) -I../.. \
	   -I../../libretro-common/include -isystem metal -o $@ \
	   $(addprefix ../../,e6809.c vecx_psg.c libretro.c vecx.c hw/hw_main.c hw/hw_metal.c) -lm

check-metal: hw_host_mtl $(CORE_MTL) vecx_metal_few.so
	@test -f check_es3_0993.ppm || { echo "run check first: its pictures are what these are held up against"; exit 1; }; \
	$(RUN); h="./hw_host_mtl $(CORE_MTL)"; m="$$h $(PLAY) out=check_mtl vecx_renderer=metal expect=Metal"; \
	run $$h $(PLAY) out=check_mtl vecx_renderer=software against=check_s1 near=0; \
	all=$$(grep ' pictures in ' check.txt); \
	every() { grep -q "^$$all$$" check.txt || { cat check.txt; echo "FAILED: Metal drew fewer than $$all: $$1"; exit 1; }; }; \
	run $$m against=check_es3 off=300; every "play"; grep '^metal' check.txt; \
	echo "Metal: $$(grep -c '^against' check.txt) pictures like OpenGL's"; \
	run ./hw_host_mtl ./vecx_metal_few.so $(PLAY) out=check_mtl vecx_renderer=metal against=check_es3 off=300; every "pieces"; \
	grep -q ' [1-9][0-9][0-9]* draws in a frame' check.txt || { cat check.txt; echo "FAILED: a frame in pieces was not"; exit 1; }; \
	run $$m vecx_line_brightness=20 vecx_bloom_width=16x vecx_line_color=Green against=check_br near=6 off=600; \
	run $$m hdr=1 vecx_color_format=hdr10 against=check_hdr off=300; every "HDR"; \
	run $$m hdr=0 vecx_color_format=hdr10 against=check_es3 off=300; \
	for n in 1 3; do \
	   run $$m again=$$n against=check_run$$n off=300; grep ' pictures in ' check.txt | cmp - check_run$$n.txt \
	      || { cat check.txt; echo "FAILED: Metal dropped frames running $$n ahead"; exit 1; }; \
	done; \
	run $$m save=350 load=650 against=check_st off=300; every "states"; \
	run $$m nodupe=1 against=check_es3 off=300; \
	run $$m lose=500 against=check_es3 off=300; \
	run $$m hdr=1 vecx_color_format=hdr10 lose=500 against=check_hdr off=300; \
	echo "Metal: brighter than white, HDR10, run ahead, after a state and after the context went, alike too"; \
	for s in $(SIZES); do \
	   run $$h $(SIZE) out=check_mtl vecx_renderer=metal vecx_res_hw=$$s against=check_$$s off=1200 expect="Metal"; \
	done; echo "Metal: and at every resolution"; \
	for p in $(MTL_PACES); do \
	   run env HOST_MTL_$$p $$m against=check_es3 off=300; \
	   case $$p in FRAMES=*|LAG=[03]|THROTTLE*) every "$$p" ;; esac; \
	   run env HOST_MTL_$$p $$h frames=600 press=200 driver=metal save=150 load=300 again=1 $(CHANGES); \
	   grep -q '^av info' check.txt || { echo "FAILED: Metal grew past what the frontend was told"; exit 1; }; \
	done; \
	for p in $(MTL_LATE); do \
	   run env HOST_MTL_$$p $$h frames=420 press=100 driver=metal lose=300 vecx_res_hw=434x540 set=vecx_res_hw:515x640@200; \
	   grep -q ' [1-9][0-9]* pictures held' check.txt || { echo "FAILED: $$p held no picture to what it was"; exit 1; }; \
	done; echo "Metal: at the frontend's pace and the GPU's, no picture touched that is still read"; \
	for n in $(MTL_NOMEM_INIT); do \
	   run env MTLSIM_NOMEM=$$n $$h $(PLAY) out=check_cmp driver=metal against=check_s1 near=0 expect="could not start"; \
	done; \
	for n in $(MTL_NOMEM_FRAME); do \
	   run env MTLSIM_NOMEM=$$n $$h $(PLAY) out=check_cmp driver=metal against=check_es3 off=300; \
	   run env MTLSIM_NOMEM=$$n $$h $(PLAY) out=check_cmp driver=metal hdr=1 vecx_color_format=hdr10 against=check_hdr off=300; \
	done; \
	run env HOST_MTL_NONE=1 $$h $(PLAY) out=check_cmp driver=metal against=check_s1 near=0 expect="could not start"; \
	run $$h frames=60 driver=metal expect="Metal renderer"; \
	run $$h frames=60 vecx_renderer=vulkan expect="is not available here"; \
	run $$h frames=60 driver=none expect="drawing in software"; \
	echo "Metal: Auto finds it, and software takes over"; \
	echo "hw_host: Metal passed"
# of the buffers and textures, those made in init (one to copy from, the
# dots, the indices, the slots), and those of the first frame, its pictures
MTL_NOMEM_INIT  = 1 2 3 4 5 10
MTL_NOMEM_FRAME = 11 12 15

# the same with the core and the host under sanitizers.  The stand-in keeps
# the memory of what was let go of, to tell a message to the dead, so
# leaks are its own count
MTL_SAN = address,undefined
check-metal-san:
	@rm -f hw_host_mtl
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
	   $(MAKE) check-metal SAN=$(or $(SAN),$(MTL_SAN)); rc=$$?; \
	rm -f hw_host_mtl vecx_metal.so vecx_metal_few.so; exit $$rc

# On a Mac: the same host on Metal itself, with its API validation on,
# which ends the run where the renderer breaks a rule.  This is where it
# shows whether Apple's Metal takes the AIR.  The pictures it is held up
# against are OpenGL's, made by check on Linux and brought here; a GPU puts
# an edge a little beside where another did, so a pixel may be as those
# next to it are.  77: the machine has no Metal device, and nothing was
# drawn.  All is run and what failed is named at the end.
#
#   make -f Makefile.libretro platform=osx
#   make -C tests/hw_host check-metal-mac
CORE_MAC ?= ../../vecx_libretro.dylib
NEAR_MAC ?= close=1 near=16 off=300

hw_host_mtl_mac: hw_host.c hw_host_mtl.c hw_host.h
	$(CC) $(CFLAGS) -DHOST_METAL -o $@ hw_host.c hw_host_mtl.c -framework Metal -framework Foundation -lobjc -lm

check-metal-mac: hw_host_mtl_mac
	@for p in es3 br hdr run1 st s1; do test -f check_$${p}_0993.ppm \
	   || { echo "no pictures to hold these up against: run check on Linux and copy its check_*.ppm here"; exit 1; }; done; \
	bad=; h="./hw_host_mtl_mac $(CORE_MAC)"; m="$$h $(PLAY) vecx_renderer=metal expect=Metal"; \
	try() { \
	   what=$$1; shift; rc=0; \
	   env MTL_DEBUG_LAYER=1 "$$@" >check.txt 2>check.log || rc=$$?; \
	   if [ $$rc = 77 ]; then echo "no Metal device here: nothing was drawn"; exit 77; fi; \
	   if [ $$rc = 0 ]; then echo "$$what: $$(grep '^metal\| pictures in ' check.txt | tr '\n' ' ')"; return 0; fi; \
	   grep '^against\|^FAILED\|^metal' check.txt; tail -n 8 check.log; echo "FAILED ($$rc): $$what"; bad="$$bad [$$what]"; \
	}; \
	try "software" $$h $(PLAY) out=check_mac vecx_renderer=software against=check_s1 near=0; \
	all=$$(grep ' pictures in ' check.txt); \
	try "play" $$m out=check_mac against=check_es3 $(NEAR_MAC); \
	grep -q "^$$all$$" check.txt || { echo "FAILED: Metal drew fewer than $$all"; bad="$$bad [fewer pictures]"; }; \
	try "bright" $$m out=check_macbr vecx_line_brightness=20 vecx_bloom_width=16x vecx_line_color=Green against=check_br $(NEAR_MAC); \
	try "HDR10" $$m out=check_machdr hdr=1 vecx_color_format=hdr10 against=check_hdr $(NEAR_MAC); \
	try "run-ahead" $$m out=check_macrun again=1 against=check_run1 $(NEAR_MAC); \
	try "states" $$m out=check_macst save=350 load=650 against=check_st $(NEAR_MAC); \
	try "the context lost" $$m out=check_macctx lose=500 against=check_es3 $(NEAR_MAC); \
	for s in $(SIZES); do \
	   try "$$s" $$h $(SIZE) out=check_mac$$s vecx_renderer=metal vecx_res_hw=$$s against=check_$$s $(NEAR_MAC); \
	done; \
	for p in SKIP=4 FRAMES=1 LATE=1 "LATE=1 HOST_MTL_FRAMES=1" THROTTLE=0; do \
	   try "HOST_MTL_$$p" env HOST_MTL_$$p $$h frames=600 press=200 driver=metal save=150 load=300 $(CHANGES); \
	done; \
	[ -z "$$bad" ] || { echo "FAILED on Metal:$$bad"; exit 1; }; \
	echo "hw_host: Metal passed, on Metal"

FORCE:

clean:
	rm -rf metal/native
	rm -f hw_host_mtl hw_host_mtl_mac vecx_metal.so vecx_metal_few.so
	rm -f hw_host_dk libdeko3d_host.a vecx_deko3d.so
	rm -f hw_host hw_host_d3d.exe d3d12.dll d3d12core.dll check_*.ppm check_*.txt check.txt check.log vkd3d-proton.cache
	rm -rf check_wine

.PHONY: all check check-d3d check-deko3d check-metal check-metal-san check-metal-mac clean FORCE
