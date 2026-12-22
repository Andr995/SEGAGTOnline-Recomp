# Debugging

Everything is controlled by environment variables; run from the project folder.

## Headless and scripted runs

| Variable | Effect |
| --- | --- |
| `STW_HEADLESS=1` | no window; the guest runs on the main thread (use with the dump options below) |
| `STW_SCRIPT="30:start;36:a;50:l_up*3"` | scripted pad input: `second:button[*seconds]`. Buttons: `start back a b x y up down left right l_up l_down l_left l_right r_left r_right r_up r_down lt rt white black lclick rclick shift s_up s_down mdx=<px> rx=<n> ry=<n>` |
| `STW_QUITAFTER=<s>` | quit after that many seconds (windowed runs) |
| `STW_NOLAUNCHER=1` | skip the launcher |
| `STW_HOME`, `STW_GAME` | data directory / game folder |

## Looking at output

| Variable | Effect |
| --- | --- |
| `STW_DUMPFRAME=/tmp/f_%03d.ppm` | the shown 1x frame about once a second (`STW_DUMPEVERY=<frames>`, `STW_DUMPFROM=<sec>`) |
| `STW_DUMPFRAME_HI=/tmp/h_%03d.ppm` | the same at the internal resolution |
| `STW_PRESENTDUMP=<n>` | windowed: read back the n-th frame actually presented to the window to `/tmp/stw_present.ppm` |
| `STW_DUMPALL=<sec>` | every known render target to `/tmp/surf_*.ppm` |
| `STW_FILTERDUMP=<n,n,...>` + `STW_FILTERDUMP_PATH=/tmp/f_%d.ppm` | windowed: the n-th presented frame at the internal resolution after the presenter filters |
| `STW_FILTERDUMP_ALL=<n>` | the same frame n through every post filter: `<STW_FILTERDUMP_PATH>_0..3.ppm` = off, FXAA, sharpen 50, both |
| `STW_AASCRIPT="5399:3;5410:0"` / `STW_BLOOMSCRIPT="5395:0;5402:1"` | change the anti-aliasing mode / bloom smoothing at those presented frames (debug; switching MSAA at run time glitches a frame or two) |
| `STW_PRESENTDUMP_PATH` | where the windowed `STW_PRESENTDUMP` goes (default `/tmp/stw_present.ppm`) |
| `STW_DUMPTEX=<hex format>` | dump decoded textures of that format |
| `tools/montage.py out.png a.ppm b.ppm ...`, `tools/ppm2png.py` | view dumps |
| `STW_FPS=1` | per-second frames, draws, CPU, GPU waits (`STW_HEAPLOG=1` adds guest heap use, `STW_POLLSTAT=1` pad polls) |
| `STW_FRAME_TIMES=1` | Windows race timing in milliseconds. `[frame]` measures guest flips and `[present]` measures calls to DXGI Present. Disable image dumps for timing runs to avoid file I/O stalls. |
| `STW_AUDIO_TEST_MUTE=1` | Windows device test. Submit silence to waveOut and log queue exhaustion every five seconds. `STW_AUDIODUMP` still receives the game mix. Leave `STW_NOAUDIO` and `STW_HEADLESS` unset. |

## Renderer

Set `STW_DX12=1` or `STW_DX12=0` to override the saved `dx12` choice for one run. The `[host12]` log entries identify the direct queue and the wrapped swap chain. The DXR switch is independent of this choice. To test presentation, GPU fence completion and resizing in a hidden window, run

```powershell
gcc -O2 tools/test_host12.c -o build/test_host12.exe -ld3d11 -ldxgi -luuid
& .\build\test_host12.exe
```

The Windows build embeds `runtime/dxr_shader.h`. To regenerate it after changing `runtime/dxr.hlsl`, run

```powershell
dxc.exe -T cs_6_5 -E trace -O3 -Qstrip_debug -Qstrip_reflect -Fh runtime/dxr_shader.h -Vn dxr_shader runtime/dxr.hlsl
gcc -O2 tools/test_dxr.c -o build/test_dxr.exe -ld3d11 -ldxgi -luuid
& .\build\test_dxr.exe
```

The seven-frame smoke test checks the shared D3D12 and D3D11 resources. A neutral control scene measures shadow coverage. An alternating blue and red wall must change the indirect light on a separate floor region. The test counts reflected hits at all three sampling budgets and checks for stronger sky reflections at grazing angles on a glossy panel. Inactive texture stages must leave the panel unmarked.

Frames 3 and 5 use the same red wall and two initial samples. Enabling another bounce must increase the measured red contribution on the floor. The upper half of the shared texture holds lighting and depth. The corresponding texels in the lower half store specular hit distance for Ray Reconstruction.

### DLSS on Windows

The optional bridge uses MSVC x64 and the [NVIDIA SDK](https://github.com/NVIDIA/DLSS/tree/9981c6350dc58c0ce21f024fd65e31e851c31689). For a clean build, put the SDK headers, `lib/Windows_x86_64/x64/nvsdk_ngx_d.lib`, both release DLLs from `lib/Windows_x86_64/rel` (dlss and dlssd) and LICENSE.txt directly under `build/ngx`. From an x64 Visual Studio developer shell with the Windows SDK and GCC on PATH, run

```powershell
& .\scripts\build-ngx.ps1
& .\build.ps1
gcc -O2 tools/test_ngx.c runtime/d3d12_host.c -o build/test_ngx.exe -ld3d11 -ldxgi -luuid
& .\build\test_ngx.exe
& .\build\test_ngx.exe dx12
```

The script also recognizes the local build tools under `build/ngx/msvc` and `build/ngx/kit`. The bridge and both signed release DLLs belong beside the executable. The regular runtime build has no hard dependency on NGX. The smoke test evaluates eight frames per selection, resets history and reads the centre pixel back after the input changes. DX12 tests both models. DX11 tests Super Resolution and the fallback from RR to Super Resolution. The DX11 path explicitly disables RR because driver 621.24 reported support and created the feature but crashed on evaluation in the isolated test.

Use `STW_DLSS=0/1/2/3` for off, Quality, Quality with RR or Performance with RR, `STW_PATH=0/1` for hybrid path tracing and `STW_DXR=1` to enable the DXR passes. With `STW_NGX_TRACE=1`, check for successful evaluations, matched draw counts and history resets at camera cuts. In DX12 mode the bridge unwraps the camera resources, executes NGX on the native direct queue and returns each texture in COMMON state with a completion fence. The console draw matrices give unjittered current-to-previous motion in render pixels. Camera-space normals come from depth and roughness and albedo are estimates. Check both the forward view and chase view. The mirror should reflect the rear scene with no history from the forward camera.

### Race lighting diagnostics

With conventional rendering, the mirror view lights the first framebuffer feedback pass. With DLSS, the forward camera waits for the mirror clear or first mirror draw so late geometry is included. The chase camera uses the resolved scene just before HUD compositing. Switch views during a race and check that dispatches continue in both cameras. The sign bit of the positive half-depth in the DXR surface stores the reflective material flag. Mask it out before decoding depth.

Use `STW_DXR=1` to override the initial switch and `STW_DXR_TRACE=1` for geometry, material and diffuse sample counts. With `STW_DXR_DEBUG=1`, green shows matching primary depth and red shows contact shading. With `STW_GI_DEBUG=1`, the main view shows only the incoming indirect light before surface modulation. For hidden benchmarks only, `STW_DXR_AB=1` posts F11 twice in a race. Use a disposable `STW_HOME` because F11 saves settings.

For Windows race lighting, set `STW_RACE_FX` to a sum of the desired switches
(1 reflections, 2 ambient occlusion, 4 bloom, 8 paint, 16 contact shadows).
`STW_RACE_QUALITY=0|1|2` selects low, medium or high sampling independently of MSAA.
`STW_TEXTRACE=1` logs the active lighting settings and camera parameters.
`STW_FX_DEBUG=1` visualizes the contribution of shading in red, reflections in
green and bloom in blue. The rear-view pass and instruments follow this pass.

`STW_RES=0..4` (0 original, 1 720p, 2 1080p, 3 1440p, 4 2160p; the old `STW_SCALE=1..4` still works as whole multiples of 480 lines), `STW_ANISO=1..16`, `STW_AA=0..3` (off / FXAA / MSAA 2x / 4x), `STW_MSAA=2|4`, `STW_SHARPEN=0..100`, `STW_BLOOMHQ=0|1`,
`STW_MSDEBUG=1` (log multisampled targets), `STW_NODEPTH`, `STW_NOBLOOM`, `STW_NOCLAMP`, `STW_DRAWTRACE=1..4`, `STW_MODES`, `STW_METHODS`,
`STW_STENCILSTAT`, `STW_SHADERLOG=<stage program hex>`, `STW_DUMPSHADER`, `STW_TEXTRACE`, `STW_ATTRS`, `STW_GPUTRACE=1|2`.

## Kernel and CPU

`STW_TRACE` (kernel calls), `STW_FILETRACE`, `STW_LIBTRACE`, `STW_INTTRACE`, `STW_MMIOTRACE`, `STW_PORTTRACE`, `STW_FNTRACE=1|ring` with
`STW_DUMPAFTER=<s>`, `STW_TRACEFN=<addr>`, `STW_WATCH=<guest addr>`, `STW_PROTECT=<addr>`, `STW_STALLDUMP` (what every thread waits on when
frames stop). `tools/gdis.py <addr> [n]` disassembles guest code.

## Controllers

`STW_FAKEPAD=<n>` starts with n fake controllers (the only way to test a pad in headless runs); `STW_FAKEPAD_SCRIPT="2:plug;5:a=1,lt=0.6,lx=0.8;6:a=0;9:unplug"` is
a time line in seconds (`p1.` prefix = second pad; names `a b x y lb rb lt rt menu options home ls rs dup ddown dleft dright paddle1-4 touchpad`, sticks `lx ly rx ry`),
`STW_PADLOG=1` prints connections and the device changes the game is told about, `STW_RUMBLETRACE=1` prints the game's rumble requests and what is sent to the pad,
`STW_REALPAD=1` uses real controllers in headless runs.

## Audio, input

`STW_AUDIODUMP=<file.wav>`, `STW_AUDIOTRACE`, `STW_AUDIOSAVE`, `STW_NOAUDIO`, `STW_INPUTLOG` (and `/tmp/stw_input.log` for windowed runs).

## Method for performance or timing changes

1. Run the same `STW_SCRIPT` several times with the old and the new binary, alternating.
2. Check frames by *looking* (`STW_DUMPFRAME` and a windowed `STW_PRESENTDUMP`), not only fps.
3. Run 5-minute soaks and look for seconds at 0 fps (`STW_STALLDUMP=1` explains a freeze).
