# Arcturus on the OnePlus 2: what carries over to the Adreno 430 (2026-12-13)

Source read: hakios-xnu-kernel `common` at f6255b62 (2026-12-11), `graphics/arcturus/` (MIT) and its kernel side
`drivers/iokit/BoardGPU.cpp`, checked out locally in `reference/hakios-arcturus` (sparse; `reference/hakios-xnu-kernel`
stays at 02a3784c for the Mesa build). Our side: `userland/OP2Metal/OP2Metal.m`, `userland/op2mtl/op2mtl.c`,
`xnu/.../iokit/Kernel/arm/OP2GPU.cpp` (the 2026-12-09 versions are on the local branch `rescue-20261212`).

## The two stacks

| Layer | Arcturus (HakiOS, Adreno 6xx/7xx, iOS 16.5+) | Ours (Adreno 430, iOS 15.6) |
|---|---|---|
| Metal device for CoreAnimation | `runtime/ArcturusEngineCA.m` (12 k lines): subclasses `_MTLDevice` | `OP2Metal.m`: the same role |
| Shader compiler | AIR -> NIR (HakiOS front end) -> Mesa ir3 (`src/compiler.cpp`) | the same front end and ir3 (op2mtl) |
| Command emission | its own PM4 for A6xx (`render.cpp`, `texture.cpp`, `compute.cpp`, `a6xx.hpp`): GMEM tiling, UBWC, draw-state groups | Mesa's Gallium freedreno **a4xx** driver, driven by op2mtl |
| Submission | `IOConnectCallStructMethod` to `HakiosGPU` (msm-style requests), one submission per command buffer | freedreno -> `hakios-drm` -> `OP2GPU` (msm-style requests) |
| Buffer memory | write-combined from allocation; no cache maintenance at submit | from one cached pool, mapped write-combined into the client, **cleaned in full on every submission** |

The A6xx command layer (`render.cpp`, `texture.cpp`, `compute.cpp`, `pm4.cpp`, `a6xx.hpp`, about 12 k lines) cannot run on
the A430: packets, registers, tiling and formats are a different generation, and freedreno a4xx already does that job for
us. (The 2026-12-12 attempt by another agent ported exactly this layer as an empty skeleton; discarded.)

## What carries over, in order

Each step is one change per boot, behind a boot-arg where possible, so one kernel serves the before/after pair.

### 1. Kernel: no cache cleaning of GPU-own buffers at submit (`OP2GPU.cpp` gemSubmit)

- **Arcturus/HakiOS:** a buffer is write-combined from the start (BoardGPU.cpp: "what the program writes goes to memory,
  where the GPU reads it, and not into this processor's cache, as Linux maps them for freedreno"). Nothing is cleaned at
  submit. IOSurfaces (ordinary cached memory) are pushed out of the cache only when their seed changed or 16 ms passed
  (`GPU_PUSH_AGAIN_MS`), at most once per submission.
- **Ours:** buffers come from `gPool` (cached kernel mapping `gPoolKaddr`), are mapped into the client with
  `kIOMapWriteCombineCache`, and gemSubmit cleans every owned, client-mapped buffer in full each submission (same rule in
  the 8 Dec and 9 Dec kernels). 300-1600 submissions per 5 s were measured on 9 Dec.
- **Why it may be pure overhead:** a client writing through a write-combined mapping leaves no dirty lines. xnu applies
  the mode through `mach_make_memory_entry(MAP_MEM_ONLY | WCOMB)` on the memory object (IOMemoryDescriptor.cpp ~1117),
  which may also switch the kernel's own alias. The 9 Dec "dirty-page" work measured pages *written* (2-30 %), which
  write-combined writes also mark; it did not show dirty cache lines.
- **Step 1a (log only):** at the first client mapping, log the cache attribute of a pool page before and after
  (`pmap_cache_attributes`). If it reads write-combined, the clean is unnecessary.
  **Result (2026-12-13 14:08 boot, logs/usb-20261213-140755.log):** 0 dirty lines in 24 client-mapped buffers the GPU
  was done with (first 64 KB each, flags 0x3/0x7, one with 15,904 words just written), read uncached before and after
  their clean. The pmap's page attribute still reads 0x2 (its per-page record; the client PTE's mode is not kept there).
  The first probe boot (13:59) found no buffer: it asked for read-only ones, and freedreno names every buffer READ|WRITE.
  Cost of the clean on these boots: 0.6-2.9 GB per 512 submissions (1-5.7 MB per submission).
  Round fable-18's hang (gpu_clean skipped for every owned buffer, iOS 12 kernel, metal=12) is the risk 1b checks.
  **Step 1b result (2026-12-13 14:14 boot, logs/usb-20261213-141433.log): gpu_clean=0 HANGS the GPU**, as round fable-18
  did: 0 frames in 4 minutes, fence timeouts 60 s each (RBBM_STATUS 0x800000b1), first commit 2019 ms. So some
  client-mapped buffer does hold dirty lines. The probe never reached one: all 24 probed buffers were under 2 MB, i.e.
  separate IOBufferMemoryDescriptors; buffers of 2 MB or more come from the 512 MB pool (OP2_GPU_POOL_MIN) as
  IOSubMemoryDescriptors of one kernel_task buffer, where the MAP_MEM_ONLY cache-mode change may be refused (only
  asserted) and the client mapping stays cached. (A missing barrier is unlikely: submitPacket's ring clean starts with
  dsb sy before the WPTR write.) Next: probe pool buffers and split the cleaned bytes pool / not pool (log only).
  **Pool probe (2026-12-13 14:24 boot, logs/usb-20261213-142405.log):** no dirty lines in either class: 8 buffers under
  2 MB (whole buffers) and 6 pool buffers (5-24 MB, up to 8 MB each; no more pool buffers came). After start-up the
  pool share of the clean is 0: the steady ~1 GB per 512 submissions (~2 MB each) is all buffers under 2 MB. So the
  probe finds nothing anywhere, yet gpu_clean=0 hangs. Two explanations left: (a) the probe is blind: it reads the
  memory through a second, uncached mapping of cached pages, and ARMv8 leaves such mismatched-attribute reads free to
  hit the cache (ARM ARM "mismatched memory attributes"); (b) the clean matters for something other than dirty lines
  (its time, or its invalidation). Step 2 of gemSubmit writes nothing into buffers. Decisive next check, log only: read
  the PTE attributes (AttrIndx) of every mapping of a buffer page from the pmap's PV list, i.e. whether the client's
  mapping really is write-combined.
  **Page-table check (2026-12-13 14:34 boot, logs/usb-20261213-143449.log): settled.** Every mapping of every probed
  buffer, small and pool, kernel and client, is write-back (cached): `K:wb ... U:wb ...` from the PTEs' AttrIndx (pmap.c
  op2_pmap_page_mappings over the PV list). The kIOMapWriteCombineCache that clientMemoryForType asks for is ignored,
  so the client writes through the cache, the per-submission clean is required, and the dirty-line probe was blind
  (its uncached reads of cached pages were served from the cache). HakiOS gets real write-combining by putting
  kIOMapWriteCombineCache in the ALLOCATION options (BoardGPU.cpp ~1281); IOBufferMemoryDescriptor then keeps the
  mode in the memory's flags (kIOMemoryBufferCacheMask) and every mapping inherits it. Next: allocate gemNew buffers and
  the pool that way (boot-arg), check `U:wc` in the PTE lines, then try gpu_clean=0 again.
  **gpu_wc=1 (2026-12-13 14:41 boot, logs/usb-20261213-144143.log): write-combining works, the frame copy pays.** Every
  mapping is now `K:wc U:wc`, small and pool buffers; 0 fence timeouts; GPU 2.2 ms average per commit as before. But a
  present takes 82 ms instead of 35 ms (FB PERF, fps 10.7 instead of 22.2 on the systemcheck Effects test): IOSurfaces
  come from the same pool (OP2Surface.cpp op2_gpu_pool_take), and the 8 Dec kernel copies the screen surface to the
  panel on the CPU each frame, now reading uncached memory. Next: write-combine only gemNew's own buffers under 2 MB
  (where the steady ~2 MB per submission of cleaning is), keep the pool cached; then skip the clean for write-combined
  buffers. The pool can follow once direct scan-out (2026-12-09, branch rescue-20261212) removes the CPU copy.
  **gpu_wc=2 (2026-12-13 14:49 boot, logs/usb-20261213-144907.log): as intended.** Buffers under 2 MB `K:wc U:wc`, pool
  `K:wb U:wb`; presents 35.6 ms, Effects test 21.4-22.8 fps (14:34 reference: 35.6 ms, 21.4-22.4); 0 fence timeouts;
  GPU 2.2 ms average a commit, 7.3 ms max (24.4 on 14:34). Cleaning as before (~0.85-1.3 GB per 512 submissions).
  Next: the same kernel with gpu_wc=3 (no clean for the write-combined buffers).
  **gpu_wc=3 (2026-12-13 14:55 boot, logs/usb-20261213-145513.log): HANGS the GPU like gpu_clean=0**, although those
  buffers are write-combined in every mapping (14:49 PTEs): 10 frames, then fence 2006 timed out (RPTR=WPTR, RBBM_STATUS
  0x800000b1, the same signature as 14:14) and the UI never came back. So what the clean does for the GPU is not
  writing dirty lines back. Not a missing barrier either: submitPacket's ring clean runs dsb sy before the WPTR write
  either way. Fence mode is memwrite. Left: the clean's time (a race that the ~1 ms of dc civac per submission hides,
  e.g. a buffer reused while the GPU still reads it) or something specific to these addresses. Decisive next pair (one
  kernel): skip the clean but clean the same number of bytes of an unrelated scratch buffer instead (same time, same
  barriers); and skip it with a plain delay of the same length (time only).
  **gpu_wc=4 (2026-12-13 15:03 boot, logs/usb-20261213-150324.log): runs normally.** Same bytes cleaned from an unrelated
  scratch buffer instead of the write-combined ones: 0 fence timeouts, Effects test 21.4-22.3 fps, presents 35.6 ms. So
  the GPU does not need those buffers cleaned; it needs the clean's time or its barriers (dsb sy before and after).
  Scratch clean 135 us per MB of clean lines; step 1 then averages 220-300 us a submission (spikes of 84 ms at
  submissions 11 and 15: the 1 MB probe of a pool buffer). Next: gpu_wc=5, the same time spun without cache work.
  **gpu_wc=5 (2026-12-13 15:08 boot, logs/usb-20261213-150845.log): runs normally.** No cache work and no barrier, only a
  spin of the clean's time (step 1 222-300 us a submission): 0 fence timeouts, Effects test 21.4-22.4 fps. So it is a
  TIMING race: a submission that follows the previous one too quickly hangs the GPU; the clean was only a delay.
  Suspect: our ring tail. After each command buffer we emit CP_WAIT_FOR_IDLE + CP_MEM_WRITE(fence) only (memwrite fence
  mode; CACHE_FLUSH_TS was dropped on 2026-11-11 because no memory write landed after it with the 3D pipe
  uninitialised). Linux's adreno_submit for a3xx/a4xx emits CP_EVENT_WRITE(HLSQ_FLUSH) first, "to make sure there is
  nothing pending for indirect loads after the timestamp has passed", then WAIT_FOR_IDLE and CACHE_FLUSH_TS. Without
  it, userland may recycle a buffer once the fence passes while the HLSQ still has lazy state loads from it pending.
  Next: gpu_wc=3 plus HLSQ_FLUSH in the ring tail (one change from the hanging configuration).
  **gpu_wc=6 (2026-12-13 15:17 boot, logs/usb-20261213-151723.log): WORKS.** Buffers under 2 MB write-combined and not
  cleaned, HLSQ_FLUSH after each client command buffer: 0 fence timeouts, 0 recoveries, Effects test 21.6-22.2 fps.
  Step 1 of gemSubmit: 8-13 us a submission on average (220-300 us with the clean, 15:03/15:08); steady cleaning 0 KB
  (was ~0.85-1.3 GB per 512 submissions); backboardd GPU time 1.8-1.9 ms a commit (2.1-2.2 before). Frame rate is
  unchanged because the 8 Dec kernel's CPU copy of the screen surface (35.6 ms a present) sets it. So the clean was
  never about caches: it was a ~0.2 ms delay hiding the missing HLSQ_FLUSH. Still to do before this is the default:
  remove the probe (its 1 MB pool probe still costs 84 ms twice at start-up) and the pmap helper; then, with direct
  scan-out, write-combine the pool too (gpu_wc=1 + HLSQ_FLUSH) and drop the pool's clean.
  **Direct scan-out ported (2026-12-13 15:27 boot, logs/usb-20261213-152742.log; OP2Surface.cpp default from branch
  rescue-20261212) with gpu_wc=6:** presents 0.05-0.07 ms (35.7 before), Effects test 27.9-29.4 fps (~22), minute 3
  2220 frames (998), 0 fence timeouts, 55 C. But the user saw a black band moving top to bottom while animating
  (not on a still screen). Cause, most likely: present() points the panel at the surface and kicks without waiting
  for the GPU work that draws it (CoreAnimation presents right after committing; GPU 1.8 ms a commit on average,
  spikes to 7-29 ms), so a transfer can read a half-drawn frame; the 35 ms CPU copy used to hide it. Fix: gemSubmit
  notes the last fence of every surface it names (by physical range); present() waits for that fence before switching
  the scan-out address and kicking.
  **GPU wait before scan-out (2026-12-13 15:35 boot, logs/usb-20261213-153541.log):** 0 of ~1800 scan-outs had to wait
  (the fence lookup does match: the GPU binds the screen surfaces at 0x4400000/0x4c00000, the scan-out addresses), so
  the GPU had always finished; that theory was wrong. Fps unchanged (28.1-29.2, minute 3 2743 frames). Next suspect,
  the reverse: CoreAnimation drawing into the page the panel is still transferring. present() marks swap N completed
  (fCompletedSwapID) right after kicking it, which with the CPU copy meant "copied out, free"; with direct scan-out
  the page is read until its transfer ends (up to ~31 ms after the kick: next TE + ~12-14 ms), and CA may redraw the
  page it believes free (it updates damaged regions in place). The 2026-12-04 one-frame-late release froze the
  welcome screen (SwapWait polls answered busy, no notification later), so first measure, log only: GPU submissions
  that name the page being transferred, and the swap ids CA polls with SwapWait.
  **Tearing diagnostic (2026-12-13 15:46 boot, logs/usb-20261213-154551.log): confirmed.** Of every 512 GPU
  submissions, ~150-230 name the page the panel was last pointed at, 12-31 ms after its kick (none in 0-8 ms), i.e.
  while its transfer runs (next TE, 0-16.7 ms after the kick, then ~12 ms). CoreAnimation draws into it because present()
  marks the swap completed at the kick. Its SwapWait polls ask only about the swap just presented and the one before
  (0/1 back, equally often); 75-454 of them per 256 scan-outs are already answered busy and simply repeated, so a busy
  answer does not freeze it. The 2026-12-04 freeze came from releasing a page only at the NEXT present (unbounded). Fix:
  release a direct-scanned swap when its transfer ends (from the ping-pong line counter at the kick: next TE + 14 ms
  of transfer, ~31 ms if the counter is unusable): bounded, so no deadlock.
  **Timed release (2026-12-13 16:06 boot, logs/usb-20261213-160605.log):** works as built: every direct-scanned swap
  released at transfer end, ~23 ms after its present (line counter used), SwapWait busy answers up from 75-454 to
  453-840 per 256, no freeze, 0 fence timeouts, fps 28.1-29.4 (minute 3 2394 frames). But GPU submissions still name
  the page being read 12-31 ms after its kick in the same numbers, so CoreAnimation does not wait on these polls for
  that work, or those submissions only READ the page (copying unchanged regions from the front page, which cannot
  tear). The kernel cannot tell reads from writes here; the user's eye decides whether the band is gone.
  **Black band: OPEN.** The user still saw it on the 16:06 boot, so the timed release did not cure it. Not tried yet:
  holding a submission in gemSubmit while the page it names is being transferred. Set aside for frame rate first.
  **Correction (2026-12-13, read in the code): the timed release never reached CoreAnimation.** SwapWait polls for a page
  still in use only bump a counter (op2_fb_swapwait_busy) and return 0, which CA takes as "free"; the "answered busy"
  above is what the kernel counted, not what it returned. So CA could keep drawing into the page being transferred, and
  the 16:06 boot did not test that cause. Since kick60 the overlap counters are 0 in nearly every Effects window
  (16:21 boot), so the band should be gone there if this is the cause: ask. If it is still there, look elsewhere (next:
  CACHE_FLUSH before the fence). Candidate fix if needed: hold the "is this page free" poll until op2_fb_rel_at, 50 ms
  cap. Answering busy instead froze the welcome screen on 2026-12-04.
  **Kicks timed to TE (2026-12-13 16:21 boot, logs/usb-20261213-162113.log; op2kick60, ported from rescue-20261212 with
  op2_fb_scan_end as the transfer's end):** best 57.2 fps, Effects test 28-35 fps (28-29 with the 33.4 ms spacing),
  0 fence timeouts. The panel is no longer the limit.
  **GPU load (2026-12-13 boot pulled 18:09, logs/daily-20261213-180947.log; op2gpuload, ported from rescue-20261212):
  the GPU is NOT the limit.** Busy 20-31 % while the Effects test draws 28-34 fps: ~380 submissions/s, i.e. ~11-12 a
  frame and ~9 ms of GPU time in a ~30 ms frame, all from backboardd (no other client submits), clock ~305 MHz. The
  56-58 fps stretch just before it is one ~4.8 ms submission a frame (26 % busy). So shader specialisation (step 2)
  cannot lift this much; the time goes to the CPU side of a frame or to waiting. Per-process CPU during the test is NOT
  measured: both PSNAP snapshots (124 s, ~184 s) fall before the heavy drawing. The 9 Dec profiler (18:13 boot) had 68 %
  of backboardd's samples on one thread, 55 % of them in the kernel, with no single hot spot in its busiest window.
  Next: that profiler (op2_prof.c v2 + sleh.c, rescue-20261212) on today's kernel, during the Effects test.
  **backboardd profile (2026-12-13 18:25 boot, logs/daily-20261213-183149.log, usb-20261213-182537.log): ONE THREAD IS
  THE LIMIT.** In the last 30 s window (Effects test, 28-34 fps, GPU 23-30 % busy) its render thread used 16.9 s user +
  10.2 s kernel = 27.1 s of CPU in 30.0 s; every other backboardd thread together under 0.3 s. More cores cannot help;
  less work per frame on that thread can. 98 % of backboardd's samples are on it. Only part of the split is known: the
  16 KB region table had a hash bug (only 8 slots used, fixed for the next boot), 1304 samples were lost. The regions
  that were kept: malloc 205, fd4 state emission 141, submit/BO tracking 98, libobjc 97 of 3312 user samples. Top
  single user function: OP2Metal tracedFor, our own inherited-method trace: every call (not only the first) of a traced
  method (440 of them on the device) goes through _objc_msgForward, a 512-entry scan and an NSInvocation. Its total
  share is not measured. Candidate fixes in OP2Metal.m: install the real method after the first logged call; cache the
  _op2State ivar offset (stateOf looks it up by name each time). In Mesa: skip fd4's second, binning-pass emission
  (fd4_draw.c, read only by the GMEM path, which FD_MESA_DEBUG=sysmem turns off).
  More per-call waste in OP2Metal.m (rescue-20261212, read in the code, shares not measured): encSetTexture calls
  op2_trace on EVERY texture bind, which formats the line twice with snprintf, hashes it and scans up to 700 old hashes
  before dropping it (also after the 700-line cap is reached); a bytes-no-copy texture (the 2304x2304 ASTC wallpaper,
  5.3 MB) is uploaded again on its first bind after every GPU commit, because CA may have changed the bytes. That copy
  was most of backboardd's user time in the steady 9 Dec windows, but small in the Effects test. Decoder for the
  profiles: tools/prof/ (prof.py <usb log> <unstripped op2mtl.dylib> <OP2Metal> <kernel macho>).
  **Home button before 150 s (booted 18:42, works: snapshot homeearly2; 6th frame at 96 s, press at 100 s held,
  published at 101 s, SpringBoard fine):** OP2_UI_UP wants 150 frames but a still lock
  screen draws 6-20 by 120 s, so every boot waited for 150 s and dropped the presses before it. Now the service is
  published 5 s after the 6th frame and an earlier press is held, sent 3 s after that (op2homeearly=0: as before).
  **Full profile (2026-12-13 18:42 boot, logs/usb-20261213-184235.log, window at line 6373: Effects, 27-34 fps, GPU
  25-30 % busy, no samples lost):** render thread 18.2 s user + 9.0 s kernel in 30 s. User samples by image (regions
  cover 87 %): op2mtl 39 %, QuartzCore 22 %, malloc 7 %, libsystem_platform 4 %, OP2Metal 4 %, libobjc 4 %, libc
  (printf) 3 %. In op2mtl: the fd4_emit_state area 300 samples, the fd_set_sampler_views area 194, submit/BO 147.
  Kernel: 2230 of 2392 samples (93 %) entered through mach_msg_trap, i.e. IOConnectCallMethod requests to OP2GPU; each
  message is also signed with software SHA-256 (ipc_kmsg.c, no pointer authentication on this CPU). Which requests, and
  how many a frame, is not counted yet. One is pure waste: GEM_MADVISE, sent for every cached buffer taken or given
  back (freedreno_bo_cache.c:242, :278), is always answered "retained". The op2mtl stack samples of that boot agree: both
  busy-thread stacks that go through op2mtl into the kernel (86 % and 91 % of a core) are msm_bo_madvise <-
  fd_bo_cache_free <- fd_bo_del. Fix candidates: answer madvise in userland;
  then IOConnectTrap (no message, no signature) for the hot requests.
  **Userland CPU fixes (2026-12-13, out/deploy-20261213-cpufix, on the phone since 19:06):** the checkout's op2mtl.c/.h
  and OP2Metal.m are now rescue-20261212's (what the phone runs, checked byte for byte: deploy-20261209-layers) plus:
  msm_bo_madvise answered in userland and fd4's unused binning-pass emission skipped with sysmem
  (tools/mesa-op2/fd4-sysmem-cpu.patch); OP2Metal: traced methods replaced by Apple's own after their first call,
  _op2State offset kept per class, texture-bind trace hashed before it is formatted. Way back: write the two files of
  out/deploy-20261209-layers. The new op2mtl has a new LC_UUID, so both shader caches start empty: judge fps on the
  second boot.
  **First boot with them (19:07, logs/usb-20261213-190751.log): never reached the lock screen, NOT a drawing fault.** With
  the empty shader cache nothing was drawn in the first minute; iOS slept the display at 127 s (frame 6 is that black
  frame), and the wake press was skipped because the Home service was not up ("display sleep before the Home service is
  up"). backboardd and SpringBoard then sat idle. Fixed in the next kernel (snapshot wakeearly): that wake press is held
  like the user's. No speed result yet.
  **Other HakiOS port read (2026-12-13): github.com/xiongnemo/hakios-alioth, branch alioth, bd86bcf6** (iOS 16.5, Snapdragon
  870, Adreno 650; MIT except its XNU parts, APSL 2.0; credit needed). Its home screen and compositor draw with OpenGL ES,
  not Metal, and its fd6/A6xx state code does not fit fd4. What fits us, none of it tried here yet:
  * madvise answered in userland: same fix as ours, found there on their own (tools/mesa/hakios-drm/hakios.drm.c; 9.5 %
    of their compositor thread). We already have it.
  * tools/mesa/fd-state-stream.patch: the common part of freedreno (drm/freedreno_ringbuffer_sp.c), so fd4 uses that
    code too: buffer tables start at the last submit's size, streaming buffers held once per submit. Against our
    fd_submit_append_bo and table lookups.
  * metal_draw_lean / metal_keep_desc (alioth_metal.m, air_metal.c): skip re-binding what has not changed. The idea only.
  * osfmk/arm64/cpu.c: no platform_cache_idle_enter() on their boards. Ours still runs it: every time a core goes idle its
    data cache is flushed by set and way (FlushPoU_Dcache, seen in our binary). Cost not measured.
  Found on the way, ours: AccelerateCrypto_SHA256_compress (the CPU's SHA-256 instructions) is in our kernel, but message
  signing uses the C version ccsha256_ltc_compress.
  **Result of the userland CPU fixes (19:42 boot, logs/usb-20261213-194154.log, daily-20261213-194634.log, snapshot
  wakeearly + deploy-20261213-cpufix): EFFECTS 44-50 FPS, WAS 28-34** (13 full FB PERF windows averaging 48.3; the 18:42
  boot's 10 averaged 30.6; one window of 23.4 after them). GPU busy 42-45 % (was 25-30 %). Render thread in the busiest
  window (line 6437): 19.7 s user + 5.6 s kernel in 30 s, still one thread at 84 % of a core. 0 failed draws, no GPU
  timeout but the start-up tests. The held wake press works: iOS slept the display at 100 s and again later, woken both
  times.
  **Home screen lag, same boot:** shaders, not the GPU (busy under 1 %). backboardd built 23 pipelines on its render thread
  between the Home press and SystemCheck, 25.9 s in all, up to 1.6 s each (CA's functions translated and compiled while
  it waits). They belong to the new op2mtl's empty cache and were not in Effects (0 compiled there). To confirm on the
  next boot: "translated" should stay near 0.
  **Hardware SHA-256 (2026-12-13, booted 19:55: snapshot sha2hw):** libkern/crypto/corecrypto_sha2.c uses
  AccelerateCrypto_SHA256_compress for SHA256_Init/Update/Final (Mach message signing, code-signature pages) after
  comparing it with the C code at the first use; "OP2 SHA2:" logs both times. Boot-arg op2sha2=0: the C code. The PRNG
  keeps the C code.
  **Result (19:55 boot, logs/usb-20261213-195550.log, daily-20261213-200018.log):** 64 blocks take 346 ticks instead of
  3163 (9.1 times faster), same digest. NO measurable gain in frame rate: Effects 47.5 fps over 20 windows (48.3 before),
  kernel time of the render thread 5.6 s per 30 s as before. Kept: it is correct and cheaper.
  **Home screen lag, corrected:** it is only partly new shaders. The first 128 cache lookups translated 0, but each
  pipeline still takes 120-150 ms on the render thread even from the disk cache (about 20 around the first Home press),
  and a variant not seen before still takes 1.5 s. The other cost is the wallpaper: the 5.3 MB 2304x2304 ASTC bytes
  texture is copied again after every GPU commit (memmove <- util_copy_box: 18 % of the thread's user samples in the
  home window, line 4567). 
  **App switcher, App Library and opening apps are slow because of the number of GPU jobs a frame** (the user's report,
  2026-12-13, matched to the 12-16 fps stretch at line 7852 on): 52-80 jobs a frame there, 11 in Effects, 1-2 on a still
  home screen. The jobs are tiny (0.2 ms each, GPU 10-24 % busy), so the cost is the CPU's: the render thread is at 86-98 %
  of a core. Each job is a batch split off in Mesa. Which splits (framebuffer-fetch barriers, separate clears, reads of a
  target just drawn) is not counted yet; op2mtl.c flushes the whole context at every barrier (texture_barrier ->
  fd_context_flush). hakios-alioth met the same in its compositor: fd-flush-why.patch, fd-reopen-sysmem.patch.
  A new op2mtl.dylib should keep the shader caches when its compiler did not change: their key is LC_UUID today.
  **tracedFor is still hot** (58 of 3634 user samples): protectionOptions / setProtectionOptions: on OP2Metal's textures
  and command buffers are not implemented, so every call scans the whole trace table and builds an NSInvocation.
  Next (userland, OP2Metal.m only, so the shader cache stays): no re-upload of compressed bytes textures (image files,
  never written by CA), and real protectionOptions methods.
  **Fewer GPU jobs (2026-12-13, on the phone since 20:21: out/deploy-20261213-fdjobs):** the cause is confirmed by a stack of the 19:42 boot
  (fd_context_flush <- bind_for_draw: the framebuffer-fetch barrier). `tools/mesa-op2/fd4-texture-barrier.patch`: below 32
  draws the batch goes on after HLSQ_FLUSH + CACHE_FLUSH + WFI + UCHE invalidate, with every state emitted again; with 32
  or more it ends as before, so the GPU still starts early (a commit waits for it). Boot-arg `op2barrier=N`, 0 = every
  barrier ends the job. op2mtl logs every 5 s "jobs N/M commits: fetch a kept b split, read c write d dep e cpu f".
  Also: the wallpaper is copied again only when a 256-word sample of it changed; protectionOptions and its setter are real
  methods; both shader caches are keyed by the compiler's sources (tools/mesa-cache-id.sh), no longer by LC_UUID.
  `tools/mesa-op2/cache-id-known.txt` gives this build the id of the one on the phone (same compiler), so its shaders stay.
  Seen, not done: a pipeline from the cache still parses the whole AIR module for its function constants
  (air_module_function_constants, before the cache lookup): part of the 120-150 ms each still takes.
  **Result (20:21 boot, kernel sha2hw, logs/usb-20261213-202151.log, daily-20261213-202619.log):** the user: "smooth asf".
  Effects 52.1 fps (frames / time, 22 windows, median 55.5) against 45.2 (17 windows, median 47.4) in the 19:55 boot;
  10.5 jobs a frame against 12.3. The last stretch (line 7730 on; which screens is not in the log) 33.1 fps with 26 jobs a
  frame; the 19:55 boot's slow stretch had 14.5 fps with 51. Lock screen drawn at 87 s (94, 100, 96 s before). 0 shaders
  translated in the first 96 lookups: the caches went on. 0 failed or skipped draws, no new fence timeouts, 57 C.
  The render thread is still at 90 % of a core in Effects (20.5 s user + 6.3 s kernel in 30 s).
  The "jobs" lines came out once only (start: 33 fetch barriers kept, 0 split, read 29, write 34, cpu 57): op2_trace stops
  after 700 distinct lines a process and backboardd had used them. What ends the remaining jobs is therefore not known.
  **Faster cached pipelines (2026-12-13, built, not on the phone yet: out/deploy-20261213-fcmemo):** "tr" was 125-145 ms a
  QuartzCore pipeline with every shader cached, while loading 96 entries took 334 ms in all: the rest was
  air_module_function_constants reading both AIR modules before the cache lookup. Now kept per function (fc_declared).
  The draw probe of 2026-12-07 (80 read-backs after the first framebuffer fetch, each ending the job and waiting) is off
  unless OP2MTL_PROBE; it fits the 57 "cpu" splits counted at start. The "jobs" line has passes and draws and no longer
  counts against op2_trace's 700 lines.
- **Step 1b (boot-arg):** `gpu_clean=0` skips the clean of owned buffers; compare kernel time per submission, GPU faults,
  the FB COLOR probe (no corruption) and fps with the same image without it.
- The gain shows fully only without the 34 ms CPU frame copy, so with direct scan-out (9 Dec work, rescue branch).

### 2. OP2Metal: specialised CoreAnimation uber shaders (`ArcturusEngineCA.m` `hakiosProgramFor:`, `_specFold`)

- CoreAnimation draws with a few huge fragment shaders that choose their path from bytes of a constant buffer. Arcturus
  learns which bytes choose the path (`arcturus_engine_function_control_bytes`), and per content of those bytes compiles
  a program with them folded in (57 k instruction words down to 64-128); cheap ones in the draw that first needs them,
  the rest on a `QOS_CLASS_USER_INITIATED` queue, with a 32-entry lock-free lookup (`_specFast`).
- Fits us: the compile path (AIR -> NIR -> ir3) is the same; ir3 targets the A430 already. Our GPU time is 2.5 ms average
  but up to 29 ms per commit (9 Dec), the blur and uber passes; the A430 has far less shader throughput than an A6xx.
- Larger port (the specialisation logic in OP2Metal, the control-byte analysis in op2mtl's NIR stage).

### 3. Prewarmed stage cache (`hm_prewarm_start`, seed cache)

- Arcturus compiles the pipelines a UI transition needs before it happens and can seed its cache from an earlier boot.
- We have ir3's disk cache (keyed on op2mtl's UUID: every new op2mtl build starts cold, ~4 fps). A seed taken from a warm
  boot and a start-up prewarm would remove the cold first boot after each op2mtl change.

### 4. Smaller pieces

- Reused command-stream and buffer-list memory per queue (`spareStreams_`, `SpareUses`): measured 2-9 % of backboardd's
  draw calls on their side. Freedreno has its own BO cache; check `hakios-drm` uses it before porting anything.
- The plug-in's header documents, by measurement, the private-Metal contracts that abort processes (the 64-slot command
  buffer semaphore, `-targetDeviceInfo`, `-commitWithDeadline:`, endEncoding). Worth checking OP2Metal against on iOS 15.

## Not ported

GMEM/sysmem scheduler, UBWC, draw-state groups, A6xx registers, the fake A6xx GPU, the Rust helper.
