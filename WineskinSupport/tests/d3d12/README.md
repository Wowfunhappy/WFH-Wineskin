# Experimental D3D12 OpenGL/OpenCL frontend

A D3D12 frontend draws through the existing D3D11/WineD3D OpenGL and OpenCL
implementation. It is selected by `WINESKIN_D3D12_GL=1`, which the test scripts
use, or by WineD3D's `MaxDirectXVersion` set to 12 or more, which a wrapper's
"Maximum supported DirectX: DirectX 12" writes. Otherwise D3D12 uses
vkd3d/Vulkan, which this host cannot provide. Pipelines and command lists
that the tailored paths written for Penny's Big Breakaway accept run there;
everything else runs on the general path (gl_general.c and the general
executor in gl_queue.c), which translates shaders with vkd3d-shader to
shader model 5.0 and binds descriptors per draw.

## Build and test isolation

An existing configured Wine build and staged engine are required:

```sh
bash WineskinSupport/tests/d3d12/run-queue.sh --experimental queue
bash WineskinSupport/tests/d3d12/run-sm51-parser.sh
bash WineskinSupport/tests/d3d12/run-flat-specialize.sh
```

`run-queue.sh --experimental <probe>` builds D3D12, D3D11 and WineD3D, copies the
staged engine into `/Users/Jonathan/WineskinTests/d3d12/engine`, and atomically
replaces that copy's x86_64 `d3d12.dll`, `d3d11.dll` and `wined3d.dll`. Existing
wrappers and the main staged engine are not updated. Binaries, logs, and isolated
`gl-prefix`/`staged-prefix` live under the same test directory.
`WINESKIN_TEST_ROOT` overrides the root; it must contain the existing
`bin/libcache` helper. The `present` probe also uses `perf/guilock.sh` to
serialize GUI tests. `--reuse-experimental` runs a probe against the installed
isolated engine without rebuilding; it does not prove that engine matches the
source tree. Without either option, probes use the original staged engine, where
D3D12 device creation fails with `0x80004005`.

## Runtime probes

| Probe | What it verifies |
| --- | --- |
| `queue` | Device/Device1/Device2 COM identity, command lifecycle, real GPU completion, CPU/queue fence events and allocator reuse |
| `features` | Device creation succeeds for a minimum level of 11_0 only; `CheckFeatureSupport` reports feature level 11_0, shader model 5.1, root signature 1.1, tier 1 binding, tier 2 heaps, multisampling, per-format support, and rejects wrong sizes and unknown features |
| `clear` | RGBA8 clear/readback, CPU RTV descriptor snapshots, submission order distinct from recording order |
| `triangle` | SM5.0 shader drawing over a clear, checked by pixel readback |
| `textured` | SM5.0 sampling; shader-visible descriptors populated after recording and resolved during execution |
| `depth` | D32 depth clear/write/LESS occlusion and clearing depth for a subsequent draw |
| `constants` | SM5.0 and SM5.1 root constants/CBV b5, relative CB indexing, post-recording upload writes, unused root arguments |
| `indexed` | SM5.1 vertex inputs, byte offsets, start index/base vertex and late vertex/index writes |
| `nonuniform` | Penny's actual first shader pair, three different flat texture IDs in one original draw; upload/GPU geometry and OpenCL-modified IDs |
| `arrays` | Penny's actual array-texture shader pair, descriptor selection, layer selection and compute-modified IDs |
| `sdffont` | Penny's actual SDF/color arithmetic shader and its descriptor-zero behavior |
| `multisample` | Actual PS23 flat, literal and CBV-selected texture paths; six CPU/GPU geometry checks, including b5 and descriptors changed after recording |
| `vertex-fetch` | Actual skinned VS38: two uniform array loads, vertex-ID coordinates, layer selection, morph guards, and late CBV writes; six CPU/GPU geometry checks |
| `cube` | Six actual cubemap faces plus retained cube/default-array views after updates, with CPU/GPU geometry; eighteen pixel checks |
| `instanced` | Actual instance-ID shader preserves two instance matrices and draw offsets |
| `depth-only` | No-PS depth/stencil writes, D32S8/D16 and typeless 19 storage with typed 20 DSV/typed 21 SRV update visibility |
| `formats` | BGRA8, B4G4R4A4, RG8 and BC7 sampled channels, block/mip footprints, raw roundtrips and retained BC7 alias/update contents; unknown compressed contents fail |
| `null-descriptors` | Null R32_FLOAT SRV/all-zero mapping, zero sampled RGBA, null DSV write discard and healthy subsequent fence creation |
| `primitives` | Line-list and point-list pixel coverage |
| `restart` | Native D3D11 triangle-list index 65535, strip cut and switching back to list topology |
| `compute` | OpenCL root-UAV dispatch/readback, separate dispatch and readback fences, narrower aliases sharing an address |
| `heap` | CPU/GPU placed-buffer aliases, lifetime, unaligned logical sizes, offset copies and same-backing GPU copies |
| `texture-heap` | Patterned upload/readback, matching texture aliases, persistent heap slots after wrapper recreation, and a different description aliasing an occupied range |
| `mips` | Full mip-chain normalization, multi-layer footprints and nonzero layer/mip upload/readback |
| `removal` | Pending fence events and blocking waits wake on device failure; later waits fail immediately |
| `present` | Windowed RGBA8 flip presentation, backbuffer identity/index rotation, PRESENT_TEST and tearing opt-in/invalid-call validation |

The runtime host is OS X 10.9.5 with a GeForce GTX TITAN Black. Runtime probes
use x86_64. `nonuniform`, `arrays`, `sdffont`, `multisample`, `vertex-fetch`,
`cube` and `instanced` load shader bytes from the user-supplied game executable
by fingerprint; no proprietary shader bytes are stored in this repository.
`WINESKIN_PENNY_EXE` selects another extracted executable path.

`run-sm51-parser.sh` and `run-flat-specialize.sh` are CPU-only: they exercise the
SM5.1 parser and the shader specialization on accepted, malformed and
unsupported shaders, including every pairing of the executable's 22 vertex and
22 pixel shaders.

## How descriptor arrays are drawn

The host's OpenGL has no bindless textures, so an SM5.1 shader that indexes a
descriptor array is rewritten to singleton bindings, and the frontend binds the
descriptors each draw selects. An index must be a literal, a constant-buffer
word, or an integer vertex attribute:

- A pixel shader's index may be a flat input that the vertex shader copies from
  a vertex attribute, optionally masked or shifted right by a literal. Up to
  four such selectors are supported per pipeline.
- A vertex shader may load or sample (`sample_l`) 2D textures and 2D arrays
  indexed by a constant-buffer word, a literal, or a vertex attribute.
- A selector attribute may be per-vertex or per-instance.

Other index forms, more than 16 texture bindings in one shader, and comparison
samplers reject the pipeline.

Per-vertex selectors are read from the vertex buffers on the CPU. A draw whose
triangles use several selector tuples is drawn as runs. Where blending makes
primitive order matter, runs follow the draw's own triangle order. Otherwise
the triangles are regrouped by tuple into a second index buffer, so the draw
costs one native draw per tuple. The runs and regrouped indices of a draw are
cached for GPU buffers until a write touches the byte ranges they were read
from; draws from CPU-visible memory are recomputed. Per-instance selectors
split a draw into runs of consecutive instances. A draw that needs both kinds of
split fails.

GPU buffer reads go through a sparse cache shared by a physical backing and its
placed aliases (512 MiB per device by default; `WINESKIN_D3D12_BUFFER_CACHE_MB=0`
disables it). Executed upload copies and known GPU copies populate it, GPU
writes invalidate it, and missing data is read back through a staging buffer.

## Other behavior worth knowing

- Shader resource views with a component mapping set a texture swizzle in
  WineD3D (`wined3d_shader_resource_view_set_component_mapping`), passed through
  a D3D11 private-data GUID. Two views of one texture with different mappings
  bound for the same draw both read as the one bound last.
- Textures: the uncompressed and BC1-BC7 formats listed in
  `texture_block_geometry()`. BC7 keeps its encoded blocks on the CPU for
  readback. Typeless depth storage (R16, R24G8, R32, R32G8X24) has one
  depth-stencil format and one shader-readable format. A shader resource view
  must use its resource's own format.
- Up to eight render targets of any uncompressed format.
- The device is created for a minimum feature level of 11_0 only, and
  `CheckFeatureSupport` reports what the frontend does: feature level 11_0,
  shader model 5.1, root signature 1.0, resource binding and heap tier 1, no
  multisampling, and for each format the uses that both the frontend and the
  D3D11 device underneath handle. Capability structures it has nothing for are
  all zeroes.
- A placed texture keeps its contents when the same description is placed at the
  same heap offset again. A different description over the range gets new
  storage.
- `ID3D12CommandQueue::Signal` returns at once; a worker thread signals the
  fence when the GPU has finished the work submitted before it. Command list
  execution itself is synchronous with the calling thread.
- CPU-visible memory bound as a vertex or index buffer is mirrored in a native
  buffer kept for that address; each executed list uploads the byte range its
  draws read.
- A draw that binds the same constants or the same textures as the one before
  uploads and binds nothing.
- A root constant buffer the application leaves unbound keeps the pipeline's
  previous contents; unset root constants read as zero.
- Unimplemented command-list methods: `ClearState`, `CopyTiles`,
  `ResolveSubresource`, `OMSetBlendFactor`, `ExecuteBundle`, compute root
  constants/CBV/SRV, graphics root SRV/UAV, `SOSetTargets`,
  `ClearUnorderedAccessView*`, `DiscardResource`, queries, predication and
  `ExecuteIndirect`. Recording one fails the list. Compute dispatch is limited
  to one raw root UAV. Copies between textures support whole resources
  (`CopyResource`) and upload/readback footprints without offsets or boxes.
- Presentation is flip presentation of RGBA8 backbuffers to a window, which
  may cover the screen; resizing buffers and exclusive fullscreen are not
  implemented.

## Running the game

The test copy is `WineskinTests/d3d12/penny`, with `Pack` linked to the existing
extraction and its own windowed `Settings.cfg`. `run-penny.sh <label>` launches
it in the isolated prefix, keeps shell-folder writes inside that prefix, and
logs to `penny-<label>.log`. With that `Settings.cfg` the swapchain it creates
is 960x540; with `"fullscreen": true` and a zero size it is a borderless window
of the display's size.

`penny-window.py --pid <pid> list|capture` lists and captures only the game's
own window. Its `key` action needs `CGEventPostToPid`, which OS X 10.9 lacks.
`sendkey.c` builds a program that runs inside the game's prefix and sends keys
with `SendInput`, which works whichever Mac application is frontmost:

```sh
wine sendkey.exe Breakaway 0x0D 100     # window title substring, virtual key, hold ms
```

Measured on this host: the title screen, main menu, save select, opening
cutscene and the first level (Vanillatown 1-0) render correctly. In a
three-minute playthrough of the first level from a wrapper, borderless full
screen at 1920x1080 on a 120 Hz display, with
`WINEDEBUG=err+all,warn+d3d12,+d3d12_perf,+frametime`, every one-second report
from 70 s to 184 s shows 116 to 121 frames per second, with up to about 740
native draws a frame and about 1.5 ms of each frame spent executing command
lists. These are present-to-present intervals of one stretch of one level, not
scanout measurements.

`frame-stats.py` summarizes elapsed-seconds-prefixed `+frametime` records over
fixed windows and rejects incomplete coverage:

```sh
python WineskinSupport/tests/d3d12/frame-stats.py timestamped-penny.log --start 120
```

## Diagnostics

- `WINEDEBUG=warn+d3d12` reports every rejected pipeline (with shader hashes and
  input layout), failed resource or view creation, rejected draw (with the
  validation stage), failed command, and the function that first marks the
  device removed.
- `WINEDEBUG=+d3d12_cmd` traces executed commands: pipelines with their state,
  render targets and bound textures by native texture, draws, selector runs,
  buffer binds, copies and presents.
- `WINEDEBUG=+d3d12_perf` prints a report about once a second: frame rate and
  frame times, time spent executing command lists, application draws against
  native draws, selector runs and the worst draw, run-cache hits and rebuilds,
  buffer reads and staging readbacks, texture and constant-buffer traffic,
  resources created, and fence latency. A submission that takes more than 12 ms
  gets a line of its own. Each report starts with the seconds since the first
  present, so it lines up with `+frametime` and with what was on screen.
- `WINESKIN_D3D12_DUMP_SHADERS` names an existing Windows-path directory that
  receives each pipeline's shaders as `<stage>-<fnv1a64>.dxbc`, matching the
  hashes in the logs.
- `WINESKIN_D3D12_DUMP_TARGETS` names an existing Windows-path directory. While
  a file named `trigger` exists there, the first RGBA8 color target is written
  as a BMP after every draw and clear of one frame, and the trigger is removed.

## Remaining work

Only startup through the first level of one game has been exercised. Known gaps:
the unimplemented methods above; resize, exclusive fullscreen and other
backbuffer formats; views in a format other than the resource's (including sRGB views of
typeless or UNORM storage); comparison samplers; index forms outside the proven
set; draws that vary both per-vertex and per-instance selectors; blended draws
with many selector runs, which stay split in draw order; i386 has build coverage
only. The game-specific probes and scripts name the bring-up game; the
implementation under `dlls/d3d12` does not.
