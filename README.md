vecx
====

Compiling
------------
for libretro build, make sure to set -DCMAKE_BUILD_TYPE=Libretro

Requirements
------------
(for standalone port)
* `libsdl`
* `sdl_gfx`
* `sdl_image`

Renderers
---------

The `Renderer` core option picks what draws the picture:

| Value | Draws with |
| --- | --- |
| `Auto` (default) | the GPU, through the frontend's video driver; in software if it cannot |
| `Software` | the classic software renderer |
| `OpenGL 1.x`, `ARB2`, `ES2`, `ES3`, `ES3.1` | OpenGL 1.1 to 4.x, or on OpenGL ES builds 2.0 to 3.1 |
| `Vulkan` | Vulkan 1.0 and up |
| `Direct3D 9`, `11`, `12` | the frontend's Direct3D device (Windows) |
| `deko3d` | the frontend's deko3d device (Nintendo Switch and Switch 2) |
| `Metal` | the frontend's Metal device (macOS 10.11, iOS 9 and tvOS 9 and up) |

With Vulkan and Direct3D 12 the frontend's temporal upscaler (DLSS, FSR,
XeSS) sets the size the core draws at, and gets the depth and motion of
every vector. `Color Format` set to `30-bit (HDR10)` keeps what is brighter
than white, on ES3, ES3.1, Vulkan, Direct3D 11, Direct3D 12 and Metal.

The renderers are in `hw/`, and `hw/hw_rhi.h` is where they meet the rest.
Vulkan, Direct3D 11 and 12, deko3d and Metal carry SPIR-V, DXBC, DXIL, DKSH
and AIR (Apple Intermediate Representation; there is no Metal source), made
from `hw/shaders` by `tools/hw_shaders/compile.sh`; `tools/hw_shaders/check.sh`
tells whether they are up to date. The GLSL and ARB programs in
`hw/hw_gl.c` and the HLSL in `hw/hw_d3d9.c` are kept equal to `hw/shaders`
by hand. `make -C tests/hw_host check` holds all of them to one picture, with
`check-d3d`, `check-deko3d` and `check-metal` for those that need more than
Linux has. `check-metal` draws on a stand-in for Metal that runs the AIR;
`check-metal-mac` draws on Metal itself, on a Mac.

Authors
-------

* Valavan Manohararajah - original author
* "Demeth" - libretro port
* dave j - OpenGL rendering
* Rupert Carmichael - Audio
