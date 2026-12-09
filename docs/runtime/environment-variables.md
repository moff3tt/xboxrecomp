# Environment Variables

> Every `RECOMP_*` switch the runtime and tools read, what it does, and what it defaults to.
>
> **Read this when:** a title needs a bring-up switch, a log is asking you to set one, or you want to know what a variable you found in a script does.
>
> Part of the [Documentation Index](../INDEX.md)

Almost everything here is **off by default**. A switch that changes behaviour is a per-title opt-in: set it for the title that needs it and leave it unset for the rest, so one title's fix never moves another's output. Debug switches only print or dump; they never change what the title does.

How to read the tables:

- **Default** is what happens with the variable unset. "off" means the variable has to be present (or non-zero, where the entry says so). "on" means it is active until you set `0`.
- **Where** is the source file that reads it, so the code is one search away.
- Values are text. A flag is "set" when the variable exists, unless the entry says `1` or non-zero is required.

## Settings file

A shipped title should not need a script to set these. `src/platform/recomp_config.h` lets a game's `main()` turn an INI file into the same variables before anything reads them, in three layers, strongest first:

1. The environment the process started with (testing, run scripts).
2. The INI file: player settings, and what a launcher edits. Its path is `$RECOMP_CONFIG`, or a name the game picks in the working directory (JSRF: `jsrf.ini`, written with commented defaults on the first run).
3. The game's own defaults (`recomp_config_defaults`): the switches the title needs to run at all, which are not a player's choice.

The standard keys (`recomp_config_std_keys`) are shared by every title; a game can add its own table.

| Key | Values | Sets |
|-----|--------|------|
| `[graphics] renderer` | `gpu`, `cpu` | `RECOMP_GPU` (`d3d11`, `cpu`) |
| `[graphics] gpu` | default, high (high_performance), low (power_saving) | `RECOMP_GPU_ADAPTER` |
| `[graphics] resolution_scale` | 1-8, auto | `RECOMP_GPU_SCALE` |
| `[graphics] anisotropic_filtering` | 0-16 | `RECOMP_GPU_ANISO` |
| `[graphics] anti_aliasing` | off, smaa, post, msaa2, msaa4, msaa8, msaaN+smaa, msaaN+post | `RECOMP_GPU_AA` |
| `[graphics] vsync` | on/off | `RECOMP_PRESENT_VSYNC` |
| `[graphics] sharpening` | 0-100 (0 = off) | `RECOMP_GPU_SHARPEN` |
| `[graphics] crt_filter` | off, flat (on), curved | `RECOMP_GPU_CRT` |
| `[graphics] texture_pack` | folder (empty: none) | `RECOMP_GPU_TEX_PACK` |
| `[graphics] texture_dump` | folder (empty: none) | `RECOMP_GPU_TEX_DUMP` |
| `[display] mode` | windowed, borderless, exclusive | `RECOMP_DISPLAY_MODE` |
| `[display] resolution` | WxH, desktop | `RECOMP_DISPLAY_RESOLUTION` |
| `[display] refresh_rate` | Hz, 0 = the desktop's | `RECOMP_DISPLAY_REFRESH` |
| `[display] monitor` | 0 = primary, 1-16 | `RECOMP_DISPLAY_MONITOR` |
| `[display] fullscreen` | on/off (older; on = borderless) | `RECOMP_FULLSCREEN` |
| `[display] window_scale` | 1-8 | `RECOMP_WINDOW_SCALE` |
| `[display] widescreen` | on/off | `RECOMP_VIDEO_WIDESCREEN` |
| `[display] hor_plus` | on/off | `RECOMP_VIDEO_HOR_PLUS` |
| `[display] hdr` | on/off | `RECOMP_GPU_HDR` |
| `[display] hdr_paper_white` | nits, 80-1000 | `RECOMP_GPU_HDR_PAPER_WHITE` |
| `[display] hdr_peak` | nits, 0 = from the display | `RECOMP_GPU_HDR_PEAK` |
| `[input] keyboard` | on/off | `RECOMP_KEYBOARD` |
| `[input] keyboard_mouse` | on/off | `RECOMP_MKB` |
| `[mouse] look_hold` | a key or button name (`mouse3`); empty: always | `RECOMP_MKB_LOOK_HOLD` |
| `[mouse] sensitivity` | 0.1-100 (1 = default) | `RECOMP_MKB_SENS` |
| `[mouse] invert_y` | on/off | `RECOMP_MKB_INVERT_Y` |
| `[mouse] smoothing` | 0-500 ms | `RECOMP_MKB_SMOOTH` |
| `[controls] a`, `b`, ... (each control: `dpad_up` ... `right_stick_right`), `walk` | key names, comma separated: `space, mouse1`; `none` | `RECOMP_KEY_A` ... `RECOMP_KEY_WALK` |
| `[controls] walk_scale` | 0-1 | `RECOMP_KEY_WALK_SCALE` |
| `[controls] diagonal` | round/full | `RECOMP_KEY_DIAGONAL` |
| `[debug] log_file` | file (empty: none) | `RECOMP_LOG_FILE` |
| `[debug] screenshot_dir` | folder (empty: none) | `RECOMP_SCREENSHOT_DIR` |
| `[debug] hitch_ms` | 0-10000 (0: off) | `RECOMP_HITCH_MS` |
| `[debug] hang_dump` | 0-3600 s (0: off) | `RECOMP_HANG_DUMP` |
| `[env] NAME` | any | `NAME` as written |

On/off also accepts true/false, yes/no and 1/0. Numbers outside the range are clamped. Unknown keys and invalid values are logged (`[CONFIG]` lines on stderr) and ignored. An empty value keeps the default. When a later feature needs a player setting (anti-aliasing, texture packs), it gets a key here rather than a hardcoded value.

## Bring-up and diagnostics

Start here when a title does not run. See [Step 6: Iterative Debugging](../pipeline/06-debugging.md) for the workflow these belong to.

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_WATCHDOG_SECS=N` | off | Dumps registers, PUT/GET and the guest stack when the title stops making progress for N seconds. | `xbox_memory_layout.c` |
| `RECOMP_WATCH=<va>` | off | Names the guest code that writes a value at an address (a callback slot, a "ready" flag). Wrap the address in `[` `]` to watch the word it points to. | `xbox_memory_layout.c` |
| `RECOMP_WATCH_LEN` | off | Length in bytes of the watched range. | `xbox_memory_layout.c` |
| `RECOMP_WAIT_LOG=1` | off | One `[WAIT]` line for each single-object wait that timed out or lasted 500 ms or more. | `kernel_sync.c` |
| `RECOMP_WATCH_DEPTH` | 14 | Frames printed per watch hit; identical consecutive return addresses are folded. | `xbox_memory_layout.c` |
| `RECOMP_WATCH_RAW` | off | Also prints the raw stack frame, to see which object the writer was working on. | `xbox_memory_layout.c` |
| `RECOMP_KERNEL_WATCH=<va>` | off | Reports a guest address whenever a kernel bridge call changes it. | `kernel_bridge.c` |
| `RECOMP_KERNEL_WATCH_ALL` | off | With the above: prints every sample, so a value that was already wrong at the first call shows. | `kernel_bridge.c` |
| `RECOMP_KERNEL_LOG_BUDGET=N` | 200 | Number of kernel-call log lines kept before the log goes quiet. | `kernel_bridge.c` |
| `RECOMP_IRQL_TRACE` | off | Prints the first IRQL transitions; a lower from a level the raise did not set is a calling-convention bug. | `kernel_hal.c` |
| `RECOMP_UNIMPL_TRAP=1` | off | Stops at the first untranslated instruction that is actually reached, instead of logging it. | `templates/new-game/src/recomp_manual.c` |
| `RECOMP_STUB_LOG=1` | off | Prints each unresolved stub the first time it runs, with return address and `esp`. Read by the generated stubs file. | `tools/recomp/translator.py` |
| `RECOMP_TRACE_BUDGET=N` | 400000 | Lines of the call trace kept; a larger file is better than a hole. | `recomp_trace.c` |
| `RECOMP_TRACE_PROFILE=N` | 20000000 | Prints the call profile every N calls (and at exit). | `recomp_trace.c` |
| `RECOMP_TRACE_ARGS=N` | off | Adds N stack arguments to each trace line. | `recomp_trace.c` |
| `RECOMP_TRACE_DEREF` | off | Follows pointer arguments one level in the trace. | `recomp_trace.c` |
| `RECOMP_CS_TRACE_CRT[=all]` | off | Traces critical-section activity (CRT sections only, or all). | `kernel_rtl.c` |
| `RECOMP_CS_WATCH=<va>` | off | Traces one critical section by address. | `kernel_rtl.c` |
| `RECOMP_POKE=va[:val][,...]` | off | Holds guest globals at a value. A bring-up probe, not a fix. | `xbox_memory_layout.c` |
| `RECOMP_PEEK=<va>[,...]` | off | Prints guest words at each report, both as a number and as a pointer. | `nv2a_pb_exec.c` |
| `RECOMP_PEEK_CHAIN` | off | Follows a pointer chain level by level and says where a null breaks it. | `nv2a_pb_exec.c` |
| `RECOMP_TRAP_NULL` | off | Protects the null page so a null dereference faults. | `xbox_memory_layout.c` |
| `RECOMP_FORCE_RETURN` | off | Turns on the early return of functions generated with `--force-return`; without it they behave normally. | `xbox_memory_layout.c` |
| `RECOMP_MISSING_FILES` | list | `0` turns the missing-file report off, `all` lists every miss, otherwise the default report. | `kernel_missing.c` |
| `RECOMP_MISSING_FILES_LIST=<path>` | off | Writes the missing-file list to that path on exit. | `kernel_missing.c` |
| `RECOMP_CMDLINE=<text>` | off | Command line handed to the title, as a launcher would (`+map intro`). | `kernel_bridge.c` |

## Memory and kernel

Opt-ins that change how the kernel layer behaves. Each fixes a class of titles; none is a default. See [Xbox Kernel Replacement](../technical/kernel-replacement.md) and [Memory Layout Reproduction](../technical/memory-layout.md).

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_SAVE_DIR=<dir>` | off | Root for the title's `UDATA`, `TDATA` and cache folders; created if missing. Absolute. Saves left in the game folder are then not used. | `kernel_path.c` |
| `RECOMP_HEAP_RECLAIM` | off | Gives freed guest heap back. | `xbox_memory_layout.c` |
| `RECOMP_HEAP_SPLIT=0` | on | Hands a freed heap block over whole on reuse instead of splitting one with 64 KB or more to spare. | `xbox_memory_layout.c` |
| `RECOMP_PHYS_RAM_ALIAS=0` | on | `MmGetPhysicalAddress` names a heap page below 64 MB by its own address again, instead of its alias in the first RAM mirror. | `xbox_memory_layout.c` |
| `RECOMP_EXT_VMA` | off | Extended virtual-memory areas above the mirrors. | `guest_vmem.c`, `xbox_memory_layout.c` |
| `RECOMP_CONTIG_AVOID_IMAGE=1` | off | Keeps contiguous allocations out of the image range. | `xbox_memory_layout.c` |
| `RECOMP_GUEST_READONLY=1` | off | Applies a title's `PAGE_READONLY` (`NtProtectVirtualMemory`, `MmSetAddressProtect`, allocations) to the host pages. Off, such pages stay writable, as stores to them succeed on the console. Turn it on to find who writes a page a title protected. | `kernel_memory.c` |
| `RECOMP_WIN_PLACEHOLDER` | off | Reserves the guest window with placeholders on Windows hosts where fixed bases are taken. | `xbox_memory_layout.c` |
| `RECOMP_TITLE_KEVENTS=1` | off | Host events for events a title builds inline instead of through `KeInitializeEvent`. | `kernel_bridge.c` |
| `RECOMP_GUEST_LOCK=1` | off | Only one guest thread runs guest code at a time. | `kernel_guest_cpu.c` |
| `RECOMP_GUEST_QUANTUM=ms` | 4 | With the lock: milliseconds before the lock is handed over (0 = at every call). | `kernel_guest_cpu.c` |
| `RECOMP_GUEST_CPU_TRACE[=ms]` | off | With the lock: periodic trace of who holds it. | `kernel_guest_cpu.c` |
| `RECOMP_GUEST_CPUS` | all | `all`, or a core number: pin the title's threads to one core. | `kernel_thread.c` |
| `RECOMP_CS_MODE=single` | per-section | Backs every critical section with one host lock. | `kernel_rtl.c` |
| `RECOMP_CS_MODE=guest` | per-section | Runs critical sections on the guest's own structure (state at +0x10), falling back to the shadow for ones that don't read as critical sections. | `kernel_rtl.c` |
| `RECOMP_WORKERS` | off | Runs requests of the title's worker threads inline. A bisecting tool for concurrency bugs. | `kernel_bridge.c` |
| `RECOMP_ASYNC_IO` | off | Reports a read on an asynchronous handle as still in flight. The data is read synchronously either way. | `kernel_bridge.c` |
| `RECOMP_DISPATCH_GATE=1` | off | The one-CPU gate: guest code runs only at safe points while interrupts are delivered. | `kernel_hal.c` |
| `RECOMP_IRQ_SAFE_POINTS` | on with the gate | `0` disables safe-point delivery under the gate. | `kernel_hal.c` |
| `RECOMP_IRQ_SAFE_FORCE` | off | Forces delivery at a safe point. | `kernel_hal.c` |
| `RECOMP_IRQ_SAFE_MS=N` | 250 | Milliseconds the gate waits for a safe point. | `kernel_hal.c` |
| `RECOMP_DPC_ON_RAISE` | on with the gate | `0` stops DPCs running when IRQL is raised. | `kernel_hal.c` |
| `RECOMP_DPC_TRACE=1` | off | Logs `[DPC]` lines for a DPC that waited in the queue over 15 ms or ran over 5 ms, a timer-thread pass over 8 ms, and a timer-thread sleep that overshot by over 8 ms, in host ms (the clock of the APU's "no frame" lines). | `kernel_bridge.c` |
| `RECOMP_CPUID_NO_SIMD` | off | Hides SIMD from `cpuid`. | `kernel_hal.c` |
| `RECOMP_AC97_READY=1` | off | Reports the AC'97 codec ready and routes the APU aperture to the emulated APU. | `xbox_memory_layout.c`, `templates/new-game/src/main.c` |
| `RECOMP_DSP_ACK=va[,...]` | off | Guest addresses to acknowledge as the DSP's doorbell. | `xbox_memory_layout.c` |

## Graphics: pushbuffer executor

The executor is itself opt-in: set `RECOMP_PB_EXEC=1` to execute the pushbuffer. See [Pushbuffer Executor](../technical/pushbuffer-executor.md).

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_PB_EXEC` | off | Executes the title's pushbuffer. | `nv2a_pb_scan.c`, `xbox_memory_layout.c` |
| `RECOMP_PB_SCAN` | off | Read-only survey of the pushbuffer; ranks what is not implemented. | `nv2a_pb_scan.c`, `xbox_memory_layout.c` |
| `RECOMP_PB_WALK=dma` | off | Walks the pushbuffer as the DMA engine does, which delivers D3D's software-method interrupt. | `nv2a_pb_scan.c` |
| `RECOMP_NV2A_TRACE` | off | Shows whether `DMA_PUT` moves at all. | `xbox_memory_layout.c` |
| `RECOMP_PB_REPORT_MS=N` | 10000 | Milliseconds between `[GPU]` reports (minimum 100). | `xbox_memory_layout.c` |
| `RECOMP_PB_EXEC_VERBOSE` | off | Per-batch trace, and a `[GPU] draw #n` progress line every 200 draws. | `nv2a_pb_exec.c` |
| `RECOMP_PB_UNHANDLED_ALL` | top 10 | Lists every method the executor does not model, not only the top ten. | `nv2a_pb_exec.c` |
| `RECOMP_VBLANK[=paced]` | no vblanks | Raises vblanks: a ~50 Hz tick, or `paced` for the 60 Hz schedule. `0` or empty is off. | `kernel_bridge.c` |
| `RECOMP_FLIP_PACING[=edge]` | off | Holds each flip to the vblank count. | `nv2a_pb_exec.c` |
| `RECOMP_FFP_FLIP_NORMALS` | off | Lights the side of a fixed-function mesh that faces the viewer. Not hardware behaviour. | `nv2a_pb_exec.c` |
| `RECOMP_CLIP_NEAR_Z` | on | `0` turns off the near-plane clip. | `nv2a_pb_exec.c` |
| `RECOMP_SWIZZLED_RT` | on | `0` stops rendering into swizzled render targets. | `nv2a_pb_exec.c` |
| `RECOMP_NO_COMBINERS` | off | Skips the register combiners. | `nv2a_pb_exec.c` |
| `RECOMP_NO_VSH` | off | Skips vertex programs. | `nv2a_pb_exec.c` |
| `RECOMP_RASTER_THREADS=N` | auto | Worker threads for the software rasteriser, on Windows and POSIX. | `nv2a_pb_exec.c` |
| `RECOMP_TEX_BILINEAR=1` | off | CPU rasteriser blends the four nearest texels instead of taking the nearest. | `nv2a_pb_exec.c` |
| `RECOMP_TEX_ANISO=8\|16` | off | Anisotropic filtering on the CPU rasteriser; implies `RECOMP_TEX_BILINEAR`. Slower. | `nv2a_pb_exec.c` |
| `RECOMP_STRIP_ALT_WINDING=0` | on | Stops odd triangles of a strip keeping the strip's winding (hardware behaviour, which the D3D11 back end's culling relies on). | `nv2a_pb_exec.c` |
| `RECOMP_PB_CONST_FAST=0` | on | Sends every `SET_TRANSFORM_CONSTANT` word through the general dispatcher. | `nv2a_pb_exec.c` |
| `RECOMP_RASTER_TEST` | off | Bring-up aid: draws a magenta triangle after every clear, to prove the rasteriser and presenter work. | `nv2a_pb_exec.c` |
| `RECOMP_FFP_TRACE` | off | Matrix and first vertices of the first fixed-function batches. | `nv2a_pb_exec.c` |
| `RECOMP_VSH_TRACE=N` | 0 | Prints N vertex-program batches. | `nv2a_pb_exec.c` |
| `RECOMP_VSH_DUMP` | off | Vertex-program constant traffic. | `nv2a_vsh_interp.c` |
| `RECOMP_FRAME_TRACE` | off | Traces one frame in detail. | `nv2a_pb_exec.c` |
| `RECOMP_FRAME_TRACE_METHODS` | off | With the above: every method of the traced frame, less the bulk uploads. | `nv2a_pb_exec.c` |
| `RECOMP_TEX_STATE` | off | Texture state per report. | `nv2a_pb_exec.c` |
| `RECOMP_TEX_DUMP=<prefix>` | off | Writes each distinct texture as a BMP, first use only. | `nv2a_pb_exec.c` |
| `RECOMP_TEX_DUMP_EVERY=N` | 0 | Dumps every Nth texture bind instead. | `nv2a_pb_exec.c` |
| `RECOMP_FB_DUMP=<prefix>` | off | Writes the draw surface as a BMP at each report. | `nv2a_pb_exec.c`, `fb_present.c` |
| `RECOMP_FB_DUMP_FLIPS` | off | `1` dumps every flip; any other value names a file whose existence turns dumping on. | `nv2a_pb_exec.c` |
| `RECOMP_FIND_NAN` | off | Scans for NaN matrices at every report. | `nv2a_pb_exec.c` |
| `RECOMP_FIND_QUAD` | off | Scans once for quad vertices. | `nv2a_pb_exec.c` |

## Video output

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_FB_WINDOW` | off | Opens a window showing the frame buffer. | `fb_present.c`, `fb_present_sdl.c` |
| `RECOMP_FB_VA=<va>` | follows the draw surface | Pins the window to one guest address. | `fb_present.c` |
| `RECOMP_FB_WINDOW_DUMP_EVERY=N` | 0 | With `RECOMP_FB_DUMP`: dumps what the window shows every N frames. | `fb_present.c` |
| `RECOMP_DISPLAY_MODE` | `windowed` | `windowed`; `borderless` (a window covering the monitor at the desktop's mode); `exclusive` (the monitor switches to `RECOMP_DISPLAY_RESOLUTION` while the window is in front, under a borderless window, and back on Alt+Tab or exit). F11 or Alt+Enter toggles between the mode's fullscreen and a window. Windows only. | `fb_present.c` |
| `RECOMP_DISPLAY_RESOLUTION=WxH` | desktop | Windowed: the client area (shrunk to fit the desktop). Exclusive: the display mode. Ignored by borderless. | `fb_present.c` |
| `RECOMP_DISPLAY_REFRESH=Hz` | the desktop's | Exclusive: the refresh rate; the driver's choice when that size has no such rate. | `fb_present.c` |
| `RECOMP_DISPLAY_MONITOR=N` | primary | Opens on the N-th display attached to the desktop, in the order Windows lists them. | `fb_present.c` |
| `RECOMP_WINDOW_SCALE=1..8` | 2 | Client-area scale, when `RECOMP_DISPLAY_RESOLUTION` is not set. | `fb_present.c`, `fb_present_sdl.c` |
| `RECOMP_FULLSCREEN` | off | Starts fullscreen (Win32: borderless, as `RECOMP_DISPLAY_MODE=borderless`; also the SDL presenter). | `fb_present.c`, `fb_present_sdl.c` |
| `RECOMP_HEADLESS` | off | No window and a dummy audio driver. | `fb_present_sdl.c`, `apu_sdl2.c` |
| `RECOMP_CLOSE_KEEPS_RUNNING=1` | off | Closing the window only closes it instead of exiting the process. | `fb_present.c` |
| `RECOMP_D3D_PRESENT` | off | Presents through a D3D11 swap chain. | `gpu_present.c` |
| `RECOMP_PRESENT_VSYNC` | on | `0` turns vsync off. | `gpu_present.c`, `fb_present_sdl.c` |
| `RECOMP_PRESENT_FILTER` | default | Sampler filter for the D3D11 present. | `gpu_present.c` |
| `RECOMP_GPU=d3d11` | off | Draws the NV2A pushbuffers on the host GPU (D3D11 back end) instead of the CPU rasteriser, presenting into the `RECOMP_FB_WINDOW` window. The game calls `nv2a_d3d11_install()`. | `nv2a_d3d11.c` |
| `RECOMP_GPU_SCALE=1..8` | 1 | Internal resolution multiplier for the D3D11 back end. `auto`: the smallest that covers the output's height (the window, or the screen or display mode when fullscreen), up to 4; chosen once at start-up. | `nv2a_d3d11.c` |
| `RECOMP_GPU_FILTER=point\|aniso` | the title's | Overrides texture filtering in the D3D11 back end for every texture, 2D art included. | `nv2a_d3d11.c` |
| `RECOMP_GPU_AA=<mode>` | off | Anti-aliasing in the D3D11 back end. `msaa2`/`msaa4`/`msaa8`: every render target and depth buffer is multisampled, and resolved when something reads it (a texture stage, the present, a readback); falls back to fewer samples where the card lacks them. `smaa`: SMAA 1x (high preset, `src/video/smaa/`, MIT) on the presented image at the internal resolution, before it is scaled to the window. `post`: a lighter edge pass of our own (Sobel direction, blends along clean edges only). `msaa4+smaa` combines MSAA with SMAA. Alpha-tested cut-outs (fences, foliage) get no MSAA; `smaa`/`post` help there. The present itself is a box-filtered downsample whatever the mode, so high `RECOMP_GPU_SCALE` supersamples. Settings file: `[graphics] anti_aliasing`. | `nv2a_d3d11.c` |
| `RECOMP_GPU_ADAPTER=<which>` | default | Which graphics card the D3D11 back end draws on. `high`: the one Windows ranks fastest (a gaming laptop's own GPU); `low`: the most power-saving (its integrated GPU); `default`: the card driving the main display, which on many laptops is the integrated one, so the game would draw there. The log names the card (`[GPU-D3D11] adapter:`). Settings file: `[graphics] gpu`. | `nv2a_d3d11.c` |
| `RECOMP_GPU_ANISO=<n>` | 16 | Anisotropic filtering (2-16; 0 off) for the textures the title mipmaps with a linear minify filter, which are 3D surfaces. 2D art has no mips and keeps the title's filter. The title's mip LOD bias (`SET_TEXTURE_FILTER`) applies either way. | `nv2a_d3d11.c` |
| `RECOMP_GPU_SHARPEN=<0-100>` | 0 | Contrast-adaptive sharpening (after AMD FidelityFX CAS) of the picture as shown on the window, after scaling: edges and texture detail firm up without halos. 50-70 suits resolution scale 2-4 with anti-aliasing. Not applied with `RECOMP_GPU_CRT`. Settings file: `[graphics] sharpening`. | `nv2a_d3d11.c` |
| `RECOMP_GPU_CRT=<mode>` | off | A CRT look, for art made on and for one. `flat` (or `on`): every one of the title's lines (480) is a scanline whose height grows with its brightness, seen through an aperture grille (RGB stripes one window pixel wide) with a little glow; `curved` adds a curved, vignetted tube. The grille's darkening is made up, fully with HDR, partly in SDR. Best at 2 or more window pixels per line (a window 960 or more pixels tall). Settings file: `[graphics] crt_filter`. | `nv2a_d3d11.c` |
| `RECOMP_GPU_HDR=1` | off | HDR output: a half-float scRGB swap chain, when the window's display is in HDR mode in Windows (otherwise SDR, said in the log). The picture keeps its SDR look at `RECOMP_GPU_HDR_PAPER_WHITE` nits (default 200); above a knee its brightest parts rise smoothly to `RECOMP_GPU_HDR_PEAK` nits (default: the display's peak, but at most three times paper white). F9 replay frames are not kept with HDR. Settings file: `[display] hdr`, `hdr_paper_white`, `hdr_peak`. | `nv2a_d3d11.c` |
| `RECOMP_GPU_SPRITE_CLAMP=0` | on | Lets 2D sprites sample past their edges. By default, a triangle drawn flat to the screen with its texture axis-aligned (half of a 2D quad), from a texture without mips or a render target, keeps its samples half a texel inside its own coordinate box (a geometry shader finds the box). At a scale above 1 the pixels along a sprite's edges otherwise blend in the texel beyond it, a wrapped edge or an atlas neighbour, which showed as faint lines along JSRF's menu art and title text. | `nv2a_d3d11.c` |
| `RECOMP_GPU_TEX_DUMP=<dir>` | off | Writes every texture the title uploads to `<dir>` (created if missing) as `<w>x<h>_<key>.png`, once per image; files already there are not rewritten, so dumps add up across runs. The key is a hash of the decoded image and its size, so the same picture gets the same name in every run whatever its address, format or palette. A texture the title rewrites often (movies, dynamic maps) stops being dumped after its first versions. Cube maps are skipped. | `tex_pack.c` |
| `RECOMP_GPU_TEX_PACK=<dir>` | off | Texture pack: draws `<dir>`'s PNGs in place of the textures whose keys their names end with (`..._<16 hex digits>.png`, any subfolder, so a pack can be sorted and renamed by hand). A replacement can be any size, normally an upscale of the dump; it gets a mip chain, and anisotropic filtering where the title mipmaps. Images are decoded, given their mip chain and made into GPU textures on two background threads: a texture's first frames show the title's own image, and the pack's swaps in when it is ready (a few frames later), so new scenery never waits for a PNG. Decoded images stay on the GPU, shared by every texture that shows them. Settings file: `[graphics] texture_pack`. | `tex_pack.c`, `nv2a_d3d11.c` |
| `RECOMP_GPU_TEX_PACK_MB=N` | 2048 | Video memory kept for decoded pack images; past it, the least recently drawn are freed (and decoded again if they come back). | `nv2a_d3d11.c` |
| `RECOMP_GPU_REPLAY=<dir>` | off | Keeps the last `RECOMP_GPU_REPLAY_FRAMES` (default 30, at most 120) frames exactly as presented, on the GPU; F9 in the window writes them to `<dir>` as `<set>_<n>_f<frame>.png`, oldest first. For glitches that come and go: press F9 just after seeing one. Saving pauses the game for a second or two; the frames cost video memory (about 6.5 MB each at 1707x960). | `nv2a_d3d11.c`, `fb_present.c` |
| `RECOMP_GPU_REPLAY_LOG=1` | off | With `RECOMP_GPU_REPLAY`: every frame's draws are logged as `RECOMP_GPU_SHOT_LOG` would (`[DRAW]` lines; screen boxes need `RECOMP_GPU_VSH=0`), and F9 writes each frame's lines to a `.txt` beside its image. Costs the executor about a millisecond a frame. | `nv2a_d3d11.c` |
| `RECOMP_GPU_REPLAY_LOG=2` | off | As `=1`, plus each frame's CPU-transformed vertices in a `.bin` beside its image (per draw: render state and texture offsets, then x, y, z, rhw, every stage's s, t, r, q, both colours and fog per vertex; layout in `nv2a_d3d11.c` rbin_draw), and F9 also writes every texture drawn in those frames as `tex_<offset>_<w>x<h>.png`. Use with `RECOMP_GPU_VSH=0`. |  `nv2a_d3d11.c` |
| `RECOMP_GPU_SHOT=<file>` | off | Screenshot at the internal resolution: while `<file>` exists, the next presented frame is written to `<file>-<n>.bmp` and `<file>` is deleted. `RECOMP_FB_DUMP` shows only the native-size copy in guest memory. | `nv2a_d3d11.c` |
| `RECOMP_GPU_SHOT_LOG=1` | off | With `RECOMP_GPU_SHOT`: logs every draw of the frame the screenshot shows (`[DRAW]` lines: surface, vertex count, screen box and per texture stage its shape, wrap modes, filter and coordinate range; the box and range only for batches transformed on the CPU, `RECOMP_GPU_VSH=0`). | `nv2a_d3d11.c` |
| `RECOMP_HANG_DUMP=<seconds>` | off | When the D3D11 back end has presented no frame for that long, prints every thread's host call stack as `[HANG]` lines (generated functions are named `sub_<guest address>`, so each guest call chain reads off them; needs the exe's PDB beside it). Fires once per freeze, again only after frames resume. For freezes that come after minutes of play. | `nv2a_d3d11.c` |
| `RECOMP_STACK_DUMP=<file>` | off | Whenever `<file>` appears, prints every thread's host call stack as `RECOMP_HANG_DUMP` does and deletes `<file>`: what busy threads are doing. | `nv2a_d3d11.c` |
| `RECOMP_PAD_MERGE=1` | off | Every connected XInput controller drives port 0, for a single-player title: buttons and triggers combine, each stick comes from the controller pushing it furthest. A remapper's virtual pad (DS4Windows, Steam Input, the ViGEm bus) or Windows' slot order otherwise left the held pad unread. Empty slots are re-checked once a second. | `xinput_device.c` |
| `RECOMP_LOG_FILE=<path>` | off | When the process has no stderr of its own (a GUI program started from Explorer), stdout and stderr go to `<path>`; the previous run's log is kept as `<name>.prev.log`. A run whose output is already redirected keeps it. INI `[debug] log_file`. Needs the title to call `recomp_config_open_log()`. | `recomp_config.c` |
| `RECOMP_SCREENSHOT_DIR=<dir>` | off | F12 always writes `[MARK] n` with the time and frame to the log; with this set it also saves the frame, at the internal resolution, as `<dir>/mark-<date>-<n>.png`. INI `[debug] screenshot_dir`. | `nv2a_d3d11.c`, `fb_present.c` |
| `RECOMP_HITCH_MS=<ms>` | 0 | Prints `[HITCH]` with the length, time and frame for every flip that comes this long or more after the one before, so a stutter seen while playing can be found in the log. The line splits the gap into `work` (from the last Present's return to this flip: the title and the executor) and `present` (how long that Present blocked: a GPU behind, or the vsync wait), and counts the render targets, depth buffers and same-target snapshot copies made since the flip before. INI `[debug] hitch_ms`. | `nv2a_d3d11.c` |
| `RECOMP_GPU_POLY_OFFSET=0` | on | Ignores the title's polygon offset (SET_POLY_OFFSET_FILL_ENABLE, SET_POLYGON_OFFSET_SCALE_FACTOR/BIAS): units move the depth in the vertex shader, the slope factor is the rasteriser's slope-scaled bias. |  `nv2a_d3d11.c` |
| `RECOMP_GPU_BLEND_ZBIAS=<units>` | 0 | Moves blended draws that test depth that many depth-buffer units toward the eye. For a title whose blended layers (grime, shadows) lie closer over a surface than its float vertex math resolves: JSRF's Benten-cho grime, ~6 units over its walls, lost to them now and then as the camera swayed (JSRF sets 8). Depth units are perspective, so a few are a fraction of a world unit far off and next to nothing up close. | `nv2a_d3d11.c` |
| `RECOMP_GPU_VOLUME_ZBIAS=<units>` | 0 | Moves stencil shadow volumes (depth test on, depth writes off, a stencil op that writes) that many depth-buffer units in the direction that passes their depth test. A volume face lying on the caster's own surface ties with it, and with float depth the tie flipped from frame to frame: JSRF's title flythrough draws its volumes with GEQUAL, and the stair shadows blinked (JSRF sets 4). These draws are left out of `RECOMP_GPU_BLEND_ZBIAS`, which moved them the losing way. | `nv2a_d3d11.c` |
| `RECOMP_GPU_SCREEN_OFFSET=<px>` | 0 | The title's screen-space offset: the Xbox D3D runtime adds 0.53125 to its screen coordinates, so that pixel i samples at D3D x = i on the NV2A's grid. D3D11's pixel centres sit at +0.5, so without this a full-screen quad drawn from 0.53125 misses the first row and column (at scale N, part of N). With it the back end takes the offset back off: without MSAA all but 0.5/N, which keeps the console's sample point (exact at scale 1); with MSAA all of it, so 2D edges land on pixel boundaries. JSRF sets 0.53125. | `nv2a_d3d11.c`, `nv2a_vsh_hlsl.c` |
| `RECOMP_GPU_WINDOW_CLIP=0` | on | Ignores the title's window clip (SET_WINDOW_CLIP_TYPE, region 0 of SET_WINDOW_CLIP_HORIZONTAL/VERTICAL) in the D3D11 back end. Only an inclusive clip smaller than the surface clip is applied, as a scissor; under Hor+ it is pressed like the draws it confines, and one the size of the 4:3 screen is left out so it doesn't cut the widened view back. | `nv2a_d3d11.c` |
| `RECOMP_GPU_PICK=x,y[,w,h]\|black` | unset | Debug, with `RECOMP_GPU_SHOT_LOG`: each logged draw also reports how many samples it covers at render-target pixel x,y, or in the w x h box from there (as the screenshot counts them), and how many pass the depth and stencil test, with its depth and stencil state, as a `[PICK]` line. Shows which draws fight over a pixel. `black`: an F12 mark aims a 64x64 box at the pure-black pixels (where nothing drew) in the lower two thirds of the frame on screen, for a hole that comes and goes. | `nv2a_d3d11.c` |
| `RECOMP_GPU_CULL=0` | on | Ignores the title's face culling in the D3D11 back end (the CPU path never culls). Cel-shaded titles such as JSRF need culling: their outline shells cover the models without it. | `nv2a_d3d11.c` |
| `RECOMP_GPU_UBERSHADER=1` | off | Draws everything with the D3D11 back end's uber pixel shader, which interprets the register combiners per pixel. By default each combiner setup gets the same shader specialised to it (~20-100 instructions instead of ~1200), compiled on a background thread; until a variant is ready its draws use the uber shader, so a new setup never stalls a frame. | `nv2a_d3d11.c` |
| `RECOMP_GPU_SHADER_SYNC=1` | off | Compiles specialised pixel shaders on the draw that first needs them instead of in the background, so frames don't depend on compile timing. | `nv2a_d3d11.c` |
| `RECOMP_GPU_SHADER_CACHE=<dir>` | off | Keeps compiled specialised pixel shaders in `<dir>` (created if missing), so later runs load them instead of compiling (~0.3 ms against ~25 ms each). Entries are tied to the shader source; stale ones are ignored. | `nv2a_d3d11.c` |
| `RECOMP_GPU_SHADER_LOG=1` | off | Logs each specialised pixel shader as it becomes ready, with its compile or load time. | `nv2a_d3d11.c` |
| `RECOMP_GPU_SHADER_CHECK=1` | off | Validates specialised pixel shaders: draws each one's first batches (up to 40, or 50k pixels) with both it and the uber shader into float targets, compares them on the CPU and logs one line per variant, plus a `MISMATCH` line for any batch that differs. Slow (synchronous readback). | `nv2a_d3d11.c` |
| `RECOMP_GPU_VSH=0` | on | Transforms vertices on the CPU. By default the D3D11 back end runs vertex programs and the fixed-function transform and lighting on the host GPU: each program (or fixed-function setup) and its input formats become an HLSL vertex shader that reads the guest's vertex bytes directly, compiled on the shader thread and kept in `RECOMP_GPU_SHADER_CACHE`. Until a shader is ready, and for batches that write c[], the executor transforms on the CPU as before. | `nv2a_d3d11.c`, `nv2a_vsh_hlsl.c` |
| `RECOMP_GPU_VSH_CHECK=1` | off | Validates the GPU transform: for 1 batch in 128, for the whole run, reads back the vertex shader's outputs for the first 64 vertices, compares them with the CPU transform and logs a running `[VSH-GPU-CHECK]` total and the worst difference. Slow (synchronous readback). | `nv2a_pb_exec.c` |
| `RECOMP_GPU_VSH_LOG=1` | off | Logs each vertex shader as it becomes ready, with its compile or load time. | `nv2a_d3d11.c` |
| `RECOMP_GPU_READBACK=1` | off | Copies each presented frame back to guest memory. On by itself when `RECOMP_FB_DUMP` or `RECOMP_FB_DUMP_FLIPS` is set, so dumps keep working. | `nv2a_d3d11.c` |
| `RECOMP_GPU_DEBUG=1` | off | Creates the D3D11 device with the debug layer (needs the Graphics Tools optional feature). | `nv2a_d3d11.c` |
| `RECOMP_PRESENT_VSYNC=1` (D3D11 back end) | off | The back end presents without waiting for vblank unless this is `1`: the executor's flip hold already paces the title. | `nv2a_d3d11.c` |
| `RECOMP_VIDEO_WIDESCREEN=1` | off | Advertises the widescreen EEPROM flag to the title. A title that supports it then draws anamorphic: a 16:9 view squeezed into its 4:3 surface. The framebuffer window then opens at 16:9, and the D3D11 back end presents the frame at 16:9 and renders 4/3 more pixels across (`RECOMP_GPU_SCALE` 3 gives 4x3: 2560x1440), so the stretched picture keeps square pixels. A title without widescreen support just looks stretched (JSRF is one: it ignores the flag); leave it off for those, or see `RECOMP_VIDEO_HOR_PLUS`. Settings file: `[display] widescreen`. | `kernel_xbox.c`, `nv2a_d3d11.c`, `fb_present.c` |
| `RECOMP_VIDEO_HOR_PLUS=1` | off | With `RECOMP_VIDEO_WIDESCREEN=1`: Hor+ widescreen for a title that draws only 4:3. Every draw into a 4:3 surface is pressed to 3/4 of its width about the centre (quads across the whole width excepted: fades, tints, frame copies), and the 16:9 present stretches it back: 3D shows what the camera projects past the old left and right edges, 2D keeps its shape as a 4:3 block in the middle. The title's own culling must be widened to match, or objects past the old edges are missing: a title-side patch (JSRF: `jsrf_overrides.c` `jsrf_hor_plus_planes`). Settings file: `[display] hor_plus`. | `nv2a_d3d11.c` (`hor_plus_squeeze`), `nv2a_pb_exec.c` (`Nv2aVshBatch.box`) |
| `RECOMP_VIDEO_HOR_PLUS_FRAME=0` | on | Under Hor+, a pressed flat draw (one w at every corner, at most 8 vertices) that spans the whole height of the 4:3 surface is kept to the 4:3 frame with a scissor: screen furniture such as a curtain or a column of a title-screen pattern, which on the console never showed past the frame edges (JSRF's title stripes, parked off screen, showed as dark bars in the side areas). `0` lets such draws into the side areas again. | `nv2a_d3d11.c` (`hor_plus_frame_only`) |
| `RECOMP_VIDEO_480P=1` | off | Advertises the 480p EEPROM flag to the title. This does not change host presentation by itself. | `kernel_xbox.c` |
| `RECOMP_FMV_HOST` | off | Plays a movie through the host player when the title asks to. A substitute for the title's own output. | `kernel_bridge.c` |
| `RECOMP_FMV_DUMP=<prefix>` | off | Writes two frames of a movie as BMP evidence. | `video_pump.c` |

## Audio

See the [APU](../../src/apu/README.md) and [DirectSound](../../src/audio/README.md) module references.

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_APU_TRACE` | off | Voice statistics and host playback accounting. | `apu_core.c`, `apu_vp.c`, `apu_mmio_hook.c` |
| `RECOMP_APU_SSL_TICK=0` | on | Stops the periodic SSL (sample-limit) interrupt. XDK 5849 DirectSound needs it to finish initialising; older DirectSound (JSRF) uses SSL as a DSP watchdog and resets both DSPs, with a 10 ms stall, every time it fires. | `apu_core.c` |
| `RECOMP_AUDIO_HOST` | off | Host playback accounting without the rest of the trace. | `apu_core.c` |
| `RECOMP_APU_RING` | off | Ring monitor: finds a streaming writer that falls behind the play cursor. | `apu_vp.c` |
| `RECOMP_APU_SOLO=<voice>` | off | Mutes every other voice, to find where a sound comes from. | `apu_core.c` |
| `RECOMP_APU_VOICE_DUMP=<voice\|all>` | off | Dumps voices as raw PCM to `RECOMP_APU_VOICE_DUMP_FILE`. | `apu_vp.c` |
| `RECOMP_APU_SSL_ADVANCE` | off | `1`: a stream voice goes on through an empty segment list to the other one, and does not replay a list it has played (xemu does both). DirectSound refills the list that finished, so under xemu's rule one late packet put its lists out of step for the rest of the stream. | `apu_vp.c` |
| `RECOMP_APU_PACE_FRAMES` | on | The frame thread paces each 32-sample voice-processor frame (0.67 ms apart, as the hardware runs them), with the device queue setting the rate. `0`: one 256-sample period at a time, with the eight frames back to back, so a title waiting for a voice to stop (DirectSound's StopEx, then GetStatus) waits up to a period for the next bunch. | `apu_core.c` |
| `RECOMP_AUDIO_WAV=<path>` | off | Records exactly what the device is given. | `apu_core.c` |
| `RECOMP_AUDIO_WAV_SECS=N` | unlimited | Caps the recording. | `apu_core.c` |
| `RECOMP_APU_ORPHANS=0` | on | Leaves out voices that fell out of their voice list. DirectSound's idle-voice routine unlinks by its own list order, which runs ahead of the hardware's while the front end is trapped (a new voice's VOICE_ON waits in the queue); it could cut the voices after the one it removed out of the list, where they were never processed, never went idle and never trapped, and a title waiting on one of them froze (JSRF, after minutes of play). A voice the walk saw in a list, missing for two frames while the front end runs, not removed by DirectSound (which links every voice it takes out to itself, active ones too), and still active (a chain of idle voices is a stopped sound that another DirectSound version may unlink without self-linking, and stays out; a chain with any active voice goes back whole) is put back at the end of its list, a lost chain whole and in its own link order, with an `[APU] ... fell out of the list` line (first 20). | `apu_vp.c` |
| `RECOMP_APU_HRTF` | on | `0` turns HRTF for 3D voices off. | `apu_vp.c` |
| `RECOMP_APU_RESAMPLER=<linear\|sinc>` | `linear` | How a voice is resampled from its pitch to the 48 kHz frame rate. `sinc`: a 16-tap Kaiser-windowed sinc (stretched for a voice pitched up, to two octaves), which keeps the source's images about 80 dB down and the top octave flat, where linear interpolation leaves a 15 kHz tone's alias 15 dB down and the tone 3.4 dB low. About ten times the multiply-adds per output; plays 31 source frames (0.7 ms) later. | `apu_vp.c` |
| `RECOMP_APU_MIXDOWN_ALL` | on | `0` limits the mixdown. | `apu_dsp.c` |
| `RECOMP_APU_MIXDOWN_SENDS=0` | on | Leaves the effect sends (mixbin 10, the I3DL2 reverb send, and up) out of the mixdown. While the GP is a stub, a send mixed dry plays its voice twice, on the left only. | `apu_dsp.c` |
| `RECOMP_APU_REVERB` | off | `1`: the I3DL2 listener reverb of the XDK effects image runs on the host. It reads mixbin 10 and adds into bins 6..9, with the parameters the title sends to the GP; it switches itself on only for the program it was written from. Needs the `auto` doorbell ack. | `apu_dsp.c`, `apu_reverb.c` |
| `RECOMP_APU_DSP_ACK` | auto | DSP doorbell acknowledgement: `auto` derives it, `0`/`off` disables, or a list of addresses. | `apu_dsp.c` |
| `RECOMP_AUDIO_BUF_COUNT`, `RECOMP_AUDIO_BUF_SAMPLES` | built-in | Device buffer count and size. | `apu_sdl2.c`, `apu_xaudio2.c` |

## Input

See [xbox_input](../../src/input/README.md).

| Variable | Default | What it does | Where |
|---|---|---|---|
| `RECOMP_KEYBOARD` | off | Keyboard acts as a controller. | `keyboard.c`, `usb_gamepad.c` |
| `RECOMP_MKB` | off | Keyboard-and-mouse layer; tuned by `RECOMP_MKB_SENS`, `_DZ`, `_ACC`, `_FULL`, `_INVERT_Y`, `_SWAP_STICKS` or an `RECOMP_MKB_INI` file. `RECOMP_MKB_KEYS=0` leaves keys and mouse buttons to `RECOMP_KEYBOARD`'s bindings and only aims; `RECOMP_MKB_LOOK_HOLD=<key>` (e.g. `mouse3`) aims only while that key or button is held, dropping movement made without it, and hides and holds the pointer only then. `RECOMP_MKB_SMOOTH=<ms>` averages the aim over that window, so a slow mouse gives a steady push rather than one that flickers to rest between reports. `RECOMP_MKB_TRACE=1` logs what the first 200 active polls drained. | `mkb_input.c` |
| `RECOMP_KEY_TRACE` | off | Prints the first 40 key-downs. | `keyboard_sdl.c`, `fb_present.c` |
| `RECOMP_CLOSE_CONFIRM` | off | `1`: closing the window or Alt+F4 asks "Quit the game?" first, and holding Esc, or Back+Start on a pad, for a second asks too (a tap still reaches the game). | `fb_present.c`, `xinput_device.c` |
| `RECOMP_KEY_<CONTROL>` | the map | Rebinds one control of the keyboard pad: `RECOMP_KEY_A=space, mouse1`. Controls: `DPAD_UP` ... `RIGHT_THUMB`, `A` `B` `X` `Y` `BLACK` `WHITE`, `LEFT_TRIGGER`, `RIGHT_TRIGGER`, `LEFT_STICK_UP` ... `RIGHT_STICK_RIGHT`; `none` unbinds. A key named here leaves the control the map gave it. Also `RECOMP_KEY_WALK` (keys that hold the left stick at `RECOMP_KEY_WALK_SCALE`, default 0.5, of full throw) and `RECOMP_KEY_DIAGONAL` (`full` or `round`). | `keyboard.c` |
| `RECOMP_INPUT_DIAG` | off | Reports whether the input chain is wired. | `usb_gamepad.c` |
| `RECOMP_RUMBLE` | on | `0` turns rumble off. | `ohci.c` |
| `RECOMP_USB` | off | Enables the USB controller model. | `ohci.c` |
| `RECOMP_USB_PADS=1..4` | 1 | Number of pads plugged. | `ohci.c` |
| `RECOMP_USB_PORT=0..3` | 2 with four ports | Root port the pad appears on. | `ohci.c` |
| `RECOMP_USB_HC`, `RECOMP_USB_NDP` | model default | Host-controller selection and port count. | `ohci.c` |
| `RECOMP_USB_TRACE`, `RECOMP_USB_STATS` | off | Controller trace; completions every 5 s. | `ohci.c` |
| `RECOMP_PAD_LIVE=<file>`, `RECOMP_PAD_SCRIPT`, `RECOMP_PAD_PRESS` | off | Test input: a file read live, a script, or a periodic press. | `usb_gamepad.c` |
| `RECOMP_PAD_RECORD=<file>` | off | Records every pad's report as a pad movie (`src/usb/pad_movie.h`), each change stamped with the title's flip count. F8 writes a checkpoint (`wait cp<n>`) and F7 a mark (`mark m<n>`); so does creating `<file>.wait` or `<file>.mark` (named by its first word, if any; deleted once read), for a script driving the recording. With `RECOMP_GPU_SHOT` set, both also take a screenshot. | `usb_gamepad.c` |
| `RECOMP_PAD_MOVIE=<file>` | off | Plays a pad movie back in place of the host pad, which works again once the movie ends. Waits, marks and the end are logged as `PAD-MOVIE:` lines with the frame; a mark takes a `RECOMP_GPU_SHOT` screenshot. | `usb_gamepad.c` |
| `RECOMP_PAD_CLOCK=flips\|time\|reads` | flips with `RECOMP_PB_EXEC`, else time | What pad movie frames count: the title's flips (its own frame count, through the pushbuffer executor), or host time in 60ths of a second. Both apply the movie on the USB thread, so a change reaches the title a frame early or late by host timing and a long movie of live play drifts. `reads`: the movie is played and recorded where the title reads the pad, counted in its reads of pad 0, which replays read for read; it needs a title override of XInputGetState that calls `usb_gamepad_title_read`. | `usb_gamepad.c` |
| `RECOMP_PAD_SYNC=<dir>` | off | With `RECOMP_PAD_MOVIE`: a `wait <name>` holds every pad neutral until `<dir>/<name>` exists (a test runner creates it when the screen matches); later frames count from then. Unset, waits are met at once. | `usb_gamepad.c` |
