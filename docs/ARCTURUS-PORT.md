# Making the iOS 15 UI fast on the OnePlus 2

This started as a list of ideas to borrow from Arcturus, HakiOS's Metal driver.
It is now the record of the GPU speed work of 13 December 2026.

**Contents**

1. [Where we are](#1-where-we-are)
2. [Words used here](#2-words-used-here)
3. [What made it faster](#3-what-made-it-faster)
4. [Still open](#4-still-open)
5. [Switches and how to go back](#5-switches-and-how-to-go-back)
6. [Details by topic](#6-details-by-topic)
7. [Ideas from other projects](#7-ideas-from-other-projects)
8. [Every boot of 13 December](#8-every-boot-of-13-december)

---

## 1. Where we are

**Goal:** a stable 60 fps.

| | Start of 13 December | 20:21 boot |
|---|---|---|
| Effects test | 22 fps | **52 fps** (typically 55) |
| Slowest stretch of the boot | 14.5 fps (19:55 boot) | **33 fps** |
| Lock screen drawn | 96 s (18:42 boot) | **87 s** |

**What limits it now:** one CPU thread. backboardd draws the whole screen on a single thread, and that thread is busy
about 90 % of the time in Effects. The GPU is only about half busy.

**There is also a ceiling at 57 fps.** It is in our own kernel: see [The 57 fps ceiling](#the-57-fps-ceiling).

**On the phone:** `OP2Metal` from `out/deploy-20261214-depth`, `op2mtl.dylib` from `out/deploy-20261214-stencilpitch`.

---

## 2. Words used here

| Word | Meaning |
|---|---|
| **backboardd** | The iOS process that draws the screen |
| **render thread** | The one thread in backboardd that does the drawing |
| **Effects** | The SystemCheck test we use to measure fps |
| **GPU job** | One piece of work sent to the GPU (a "batch" or "submission" in the code) |
| **op2mtl, OP2Metal** | Our two driver files on the phone |
| **pipeline** | A set of shaders, ready to use |
| **shader cache** | Finished shaders saved on the phone, so they are not built again |
| **framebuffer fetch** | An effect that reads back what is already drawn |
| **present** | Handing a finished frame to the screen |
| **direct scan-out** | The screen reads the frame where it was drawn, without a copy |
| **TE** | The signal from the panel that says when it starts a refresh |
| **cache cleaning** | Writing the CPU's cached data to memory so the GPU can see it |
| **write-combined** | Memory the CPU writes without its cache, so it needs no cleaning |
| **fence** | A number the GPU writes when a job is done |

---

## 3. What made it faster

| Step | Change | Effects before | Effects after |
|---|---|---|---|
| 1 | Direct scan-out: no CPU copy of each frame | 22 fps | 28–29 fps |
| 2 | Frames timed to the panel's TE signal | 28–29 fps | 28–35 fps |
| 3 | Less CPU work for each draw | 28–34 fps | 44–50 fps |
| 4 | Fewer GPU jobs, wallpaper copied once | 45 fps | 52 fps |

**These did not change the fps, but they stay:**

- No cache cleaning when a job is sent. It saves about 0.2 ms per job.
- SHA-256 with the CPU's own instructions. It is 9 times faster.

**Other fixes the same day:**

- The Home button works as soon as the lock screen is drawn. Before, presses were dropped until 150 s.
- The phone wakes by itself when iOS turns the display off during start-up.
- Saved shaders survive a driver update.

---

## 4. Still open

### Black band while animating

- A band moved from top to bottom during animations, on the boots from 15:27 to 16:06.
- It has not been confirmed as gone or still there since.
- See [Black band](#black-band) for what was tried.

### The 57 fps ceiling

- No boot has passed 57.5 fps, even on simple screens.
- iOS starts a frame when our kernel sends a "new refresh" tick. The ticks came 17.4 ms apart instead of 16.7 ms.
- Fixed on the 20:45 boot (snapshot `tick60`): the ticks are 16.67 ms apart, measured.
- **But Effects got slower.** The same scenes took 18.6 ms a frame instead of 17.7 ms.
- Likely reason: some frames need a little more than 16.7 ms. They miss a tick and wait for the next one. The slower ticks
  left just enough time.
- So each frame must get shorter first. Part of it is the render thread waiting for the GPU after each frame: 2 to 3 ms.
- So it is off by default again. `op2tick60=1` turns it on.

### Remote control over the cable (2026-12-14)

- Kernel boot argument `op2remote=1` (off by default), code in `bsd/dev/op2_usb.c`.
- On the Mac: `python3 tools/op2remote.py record LOG SECONDS` in place of the `cat` recorder, then
  `python3 tools/op2remote.py send 'tap 540 960; wait 2; shot'`.
- Commands: `tap X Y [MS]`, `swipe X1 Y1 X2 Y2 [MS]`, `home`, `shot`, `ping`. Pixels of the 1080x1920 panel.
- Screenshots go to `logs/shots/`. A shot during an animation can mix two frames.
- Every command is logged as `OP2 REMOTE`, so its input is never mistaken for a finger.

**Build trap:** putting an older source file back with `cp -p` keeps its old date, so `make` does not compile it again.
The 17:16 kernel kept the port calls that way. Always `touch` a file after putting it back.

## Missing wallpaper previews

There were two causes.

1. **No memory for the preview. Fixed** (`poolfall` kernel, 23:40 boot).
   - Each preview needs 1.8 MB in one unbroken block. After a few minutes there is none left, and the kernel refused.
   - Now such buffers come from the memory we reserve for the GPU. 0 refused, was 17.
   - The pink colours in iOS went away after the user set a wallpaper that works.
2. **HEIC pictures are never decoded. One cause fixed, one open.**
   - Most still wallpapers are HEIC files. Their tiles stay empty.
   - The decoder is fine. The test in Settings (`userland/op2video/op2heictest.c`, 00:07 boot) got error -6662 from CMPhoto.
   - The cause is `OP2Surface.cpp`. A picture kept in two planes has one record per plane. iOS 15 reads the first at
     byte 0x60, and they are 0x78 bytes apart. We still wrote them in iOS 12's places: 0x50 and 0x6c.
   - So iOS read the row length as the width, and refused the picture before it asked the decoder.
   - The `planes` kernel (00:26 boot) fixes that. Error -6662 is gone, but now it is -12780, still before the decoder.
   - Cause of -12780 (00:47 boot, logged call chain): `IOSurfaceCreateMachPort` gives no port, so the empty picture
     cannot be sent to mediaserverd. Our kernel used iOS 12's call numbers 33/34; iOS 15 uses 34/35.
   - This was tried on 9 December and taken out again, because the screen flickered. With the port calls working,
     backboardd could open the panel's own surface 1, and our framebuffer ignores that one.
   - `ports2` kernel (01:03 boot): 34/35 work and surface 1 is still refused. Calls 27 and 43 must stay refused too.
   - Side effect: CoreAnimation now gets ports for app surfaces, and backboardd sends them to the panel as 3 separate
     layers (`mask 0x7`, no GPU jobs). Our framebuffer shows one layer and copies it with the CPU: 35 ms, 28 fps.
     Without a port CoreAnimation falls back to surface numbers and the GPU draws as usual.
   - **The preview tiles in Stills load with the port calls** (17:16 boot, seen on a screenshot).
   - Ports for every caller except CoreAnimation (`portsnoca` kernel, 17:39 boot) is the wrong way: the game's screen is
     black. backboardd does not draw the game with the GPU either way (about 20 jobs in 5 s). Without ports only its empty
     bottom layer arrives. The "55 fps" of the 00:47 boot was that black layer too.
   - So: `op2caport=1` (ports for all). Open: show an app's surface without the 35 ms CPU copy.
3. **A full-size wallpaper.** "Loading..." is fixed on the phone (17:55 boot, `libop2video-vtcpu-slot.dylib`): the
   preview opens after about 20 s. It was plain dark red. Fixed (`scaler` kernel, 18:10 boot):
   - iOS puts each 512x512 tile of the picture in place with the hardware scaler. Ours (`OP2Scaler.cpp`) ignored the
     area asked for and stretched every tile over the whole picture. The last tile, 32x32 pixels of dark red, stayed.
   - It now uses both areas, and refuses flips and areas outside a surface. Test on the Mac: `tools/scaler-test.sh`.
   - Then the picture came in strips: in the place of tile 13 were parts of tiles 15, 14 and 13 (matched on the Mac).
     Apple's own software decoder (VCPHEVC, in mediaserverd) makes the tiles. Our decoder is never asked for one.
   - iOS wrote the next tiles over the surface it was still converting. It reuses a surface when `IOSurfaceIsInUse` says
     no, and that reads byte 0x14 of the surface's state page. Our kernel never wrote it, so the answer was always no.
   - **Fixed** (`usecount` kernel, 18:22 boot: four tile surfaces, whole picture). The count is written there. It goes down when a process lets go or
     exits. `op2usecount=0` turns it off. Watch for: apps that stop drawing because a surface stays "in use".
   - **The iOS 15 wallpaper is set for both screens**, with "Set Both" in Settings. iOS saved one picture for both
     (`LockBackground.cpbitmap`). SpringBoard needed about 2 minutes of CPU time for it. It looks stuck meanwhile.
   - The purple dock and the dark labels went away when it was set, and came back at the next start (18:43 boot).
     iOS loads the wallpaper's colours from `Library/Caches/com.apple.springboard/WallpaperColorBoxesCache`. Both
     files there hold magenta (`ff00ff`). Deleting them did not help (19:01 boot): iOS made the same values again.
   - Open cause: at start, iOS reads its saved ASTC copy of the wallpaper (`MappedImageCache/Wallpaper`). The GPU shows
     that file correctly; the colours computed from it on the CPU are magenta. `libate` returns magenta for bad blocks.
   - Way round: `tools/colorboxes.py` computes the colours on the Mac from the original picture. On the phone since the
     19:15 boot (`out/deploy-20261214-colorboxes`): white text, normal dock, readable App Library. Only good for this
     wallpaper (1880, light and dark).
   - The file names contain `/`: use `out/drafts/op2hfsw-slash.py`, with `|` for `/`.
   - Old files: `kernel-backup/colorboxes-20261214`.
   - The two previews in Settings > Wallpaper are still grey. That is something else: open.
   - iOS converts the colours with a GPU compute job (`VTMTSComputeFunction`, in Settings and SpringBoard).
   - The shader compiler does not get through that program: over 24 s in `ir3_ra` (17:39 boot). That is the "Loading...".
   - Fix: iOS's own preference `com.apple.coremedia` `allowMetalTransferSession` = the string `false` converts on the CPU.
     `libop2video` sets it. File `/private/var/tmp/op2vtgpu`: take it out again.
   - `out/deploy-20261214-surfimg` imports rows of 1088 bytes. Its "writable" mark does not help this program yet.

### SpriteKit games

Flappy Bird (`out/flappybird`) is on the phone.

1. **Crash at the first frame. Fixed** (`out/deploy-20261213-reflection`).
   - SpriteKit makes its GPU programs with a call our driver did not have. It needs the names of each program's inputs.
2. **Only a grey screen. Fixed** (`out/deploy-20261214-smallreads`, 00:26 boot).
   - The game ran and drew, 7200 draws without an error, but every sprite was transparent.
   - SpriteKit keeps each vertex colour as four bytes. Our driver read only whole 32-bit values there, so the colour was 0.
3. **Colours at full strength: white or pure cyan. Fixed** (`out/deploy-20261214-no8bit`, 00:47 boot).
   - The day sky came out white and the night sky pure cyan.
   - Likely cause: the compiler widens 8-bit values in a way made for newer Adrenos. Now vertex shaders use 32 bits only.
4. **Upside down, touches right. Fixed** (17:55 boot: upright on the screen).
   - SpriteKit asks the texture `isFramebufferOnly` to know if it draws to the screen, and flips if not.
   - Our driver did not answer that, so it was always no. Now it gives the value CoreAnimation set.
5. **Standing still for 2 to 3 s, twice in 90 s** (user, 18:22 boot). Fix built, not on the phone yet
   (`out/deploy-20261214-capoff`).
   - Our debug capture read the frame back and wrote it to storage inside the commit. It did so every 40 s, in every app.
   - It is off now. An empty file `/private/var/tmp/op2capture` turns it on.
6. **A red X in place of the medal.** Our packaging: the game asks for `silver-medal` in its main folder, the other medals
   come from `textures/`. `build.sh` now copies it. Not on the phone yet.
   - 18:43 boot: both files are on the phone.
   - 19:01 boot, `nodetach` (`out/snapshots/20261214-185229-nodetach`): the game runs at 47 to 58 fps, was 27.
     Hottest 59 °C. The kernel tells CoreAnimation that the display
     takes no app layers (`IOMFBMaxSrcPixels`), so the GPU draws games and the 35 ms copy goes. Off: `op2fb_nodetach=0`.
   - Drafts, not applied, in `out/drafts`: `fastcopy`, `glitch` (show a copied frame before taking the next),
     `mdpsmmu-probe` (can the panel read app memory), `greyprev` (log line for the grey previews).
7. **Visual glitches while playing** (user, 18:22 boot). Open, not understood.
   - `usecount` is the newest kernel change. `op2usecount=0` turns it off for a comparison.
   - A frame takes 35 ms to copy. Only about 95 of 121 frames reach the panel (KICK60 against FB PERF), so motion jerks.
- Depth and stencil buffers (pixel format 260): on the phone since the 19:30 boot (`out/deploy-20261214-depth`), and they
  work. Off: `op2depth=0`. SpriteKit and widgets (`chronod`, RenderBox) ask for them. Flappy Bird not tried with them yet.
- **Black widgets. Fixed** (19:46 boot, `out/deploy-20261214-constalign`: the Calendar widget draws).
  - The GPU rounds the address of a constant block down to a multiple of 16, and RenderBox uses offsets of 36 and 72.
    It read depth 1.0 (0.5 on screen) where 3.0 (0.75) was meant.
  - `tools/mesa-op2/fd4-const-align.patch` sends such a block inside the command stream.
  - The Maps widget shows only its background colour. Not known yet if it just misses a network.
- **Flash and fade miss the screen edges in Flappy Bird** (user, 19:58 boot: the white flash at a hit, the black fade at
  a restart). **Fixed** (20:15 boot, `out/deploy-20261214-stencilpitch`): the user sees both edges covered, and the comb
  pattern is in 0 of 104 screenshots, was 8 of 80.
  - SpriteKit fills a shape by inverting the stencil buffer and paints where it ends up inverted.
  - The GPU used a line length of 1056 pixels where our driver asked for 1088. So the right edge of one block of 16 lines
    lay on the left edge of the next, was inverted twice, and stayed unpainted.
  - Seen on screenshots: gaps at both edges, with a comb pattern, except left in the first 16 lines and right in the last.
  - Depth and stencil buffers are only a day old here; before that the game drew these effects without one.
- **The bird behaved differently in one start of Flappy Bird** (user). In the 19:58 boot each flap rose less and the fall was
  slower, at the same pipe speed, for every bird. In the 20:15 boot it was as usual. Open.
  - Not a setting: gravity and flap strength are fixed in the code.
  - Not the frame rate, as far as the Mac can tell: SpriteKit gives the same flap there from 15 to 120 fps, also uneven.
  - The bird's weight comes from its picture's height when the game starts. 12 starts on the Mac gave the same weight.
  - Next: a build that shows weight, gravity, rise and time of each flap on the screen.
- `assetsd` crashes at start: it is refused access to the photos (`requires TCCPhotosService access`).

### Not measured yet

- How much time a core loses flushing its cache every time it goes idle.
- How many kernel requests each frame makes.

### Clean-up before `gpu_wc=6` becomes the default

- Remove the write-combining probe. It costs 84 ms twice at start-up.
- Remove the page-table check in `pmap.c`.

---

## 5. Switches and how to go back

### Boot settings

| Setting | What it does | Default |
|---|---|---|
| `gpu_wc=6` | Small GPU buffers write-combined, no cleaning, HLSQ flush after each job | off, so we pass it on every boot |
| `op2barrier=N` | A read-back stays inside its GPU job while the job has fewer than N draws. 0 = old way | 32 |
| `op2sha2=0` | SHA-256 in plain C again | on |
| `op2homeearly=0` | Home button only from 150 s, as before | on |
| `op2wakeearly=0` | Do not hold the early wake press | on |
| `op2tick60=1` | Frame ticks from a fixed clock, 16.67 ms apart | off |
| `op2kick60=0` | Frames 33.4 ms apart, as before | on |
| `op2fb_release=0` | A page counts as free as soon as it is shown | on |
| `op2gpuload=0` | No GPU load lines in the log | on |

`gpu_wc=3` and `gpu_clean=0` **hang the GPU**. Do not use them.

### Driver builds

Each folder holds the two files for the phone. To go back, write the files of an older folder.

| Folder | What is new | Result |
|---|---|---|
| `out/deploy-20261209-layers` | The driver of 9 December | 28–34 fps |
| `out/deploy-20261213-cpufix` | Less CPU work per draw | 44–50 fps |
| `out/deploy-20261213-fdjobs` | Fewer GPU jobs | 52 fps |
| `out/deploy-20261213-fcmemo` | Saved shaders load faster, counters fixed | Saved shaders mostly 1–13 ms, was 125–145 ms |
| `out/deploy-20261214-capoff` | Debug capture off | No more stops of 2 to 3 s expected, not confirmed by a player |
| `out/deploy-20261214-depth` | Depth and stencil buffers | They work |
| `out/deploy-20261214-constalign` | Constant blocks at any offset. `op2mtl.dylib` only | Widgets draw |
| `out/deploy-20261214-stencilpitch` | Wider stencil buffers. `op2mtl.dylib` only | Flash and fade reach both screen edges |

| File | Goes to |
|---|---|
| `op2mtl.dylib` (or `op2mtl-slot.dylib`, if the folder has one) | `/usr/local/lib/op2mtl.dylib` |
| `OP2Metal` | `/System/Library/Extensions/OP2Metal.bundle/OP2Metal` |

---

## 6. Details by topic

### Cache cleaning

This is "step 1" in the code comments.

**The question.** HakiOS cleans nothing when it sends a GPU job. Our kernel cleaned 1 to 6 MB for every job. Was that
needed?

**What we found, in order:**

1. Turning the cleaning off (`gpu_clean=0`) hung the GPU.
2. Our buffers were not write-combined, although we asked for it. The setting only works when a buffer is *allocated*,
   not when it is mapped.
3. With real write-combined buffers and no cleaning (`gpu_wc=3`), it still hung.
4. Cleaning unrelated memory instead (`gpu_wc=4`) worked. So did simply waiting as long (`gpu_wc=5`).
5. So the cleaning was only hiding a timing fault.

**The cause.** Our kernel left out a command that Linux sends after every job: `HLSQ_FLUSH`. Without it, the GPU could
still be loading data from a buffer that was already being reused.

**The fix.** `gpu_wc=6` sends that command and cleans nothing. Preparing a job went from about 0.2–0.3 ms to 0.01 ms.

**One limit.** Only buffers under 2 MB are write-combined. Screen surfaces share the big pool with the larger buffers,
and the old CPU frame copy became very slow on uncached memory: 82 ms a frame instead of 35 ms. With direct scan-out
that copy is gone, so the pool could follow.

### Direct scan-out

- The kernel used to copy each frame to the panel with the CPU. That took about 35 ms a frame.
- Now the panel reads the frame where it was drawn. Presenting takes 0.05–0.07 ms.
- With frames timed to the panel's TE signal, the best stretch reached 57 fps.

### Black band

| Theory | Result |
|---|---|
| The screen reads a frame the GPU has not finished | Wrong. The GPU had always finished. |
| iOS draws into a page while the panel still reads it | Likely. It happened in 150–230 of every 512 jobs. |

**First fix tried: free a page only when the panel is done with it.** The user still saw the band.

**Why that proved nothing.** When iOS asks "is this page free?", our kernel counted the question but still answered
"yes". iOS never learned that the page was busy.

**Since then.** With frames timed to TE, the overlap counters are 0 in nearly every Effects window. If the theory is
right, the band should be gone.

**If it is still there:**

- If the overlap is still the cause: hold the "is it free?" answer until the panel is done, 50 ms at most.
- If not: flush the GPU's cache before the fence.
- Do not answer "busy". That froze the welcome screen on 4 December.

### One thread is the limit

The profiler showed it on the 18:25 and 18:42 boots:

- backboardd's render thread used 27 s of CPU in 30 s. All its other threads together used under 0.3 s.
- The GPU was only 20–31 % busy.
- More CPU cores cannot help. Less work per frame on that thread can.

**Where its own time went (18:42 boot):**

| Part | Share |
|---|---|
| op2mtl (our driver, with Mesa) | 39 % |
| QuartzCore (Apple's) | 22 % |
| Memory allocation | 7 % |
| OP2Metal | 4 % |
| Everything else | the rest |

**In the kernel:** 93 % of its time came from requests to the GPU driver. Each request is a message, and the kernel
signs every message with SHA-256.

### Less CPU work for each draw

Build: `cpufix`. Effects went from 28–34 to 44–50 fps.

| Waste | Fix |
|---|---|
| A kernel request for every reused buffer, always with the same answer | Answered in the driver |
| Mesa prepared every draw twice, for a mode we never use | Second time skipped |
| Our tracing caught every call of some Metal methods | Only the first call is traced |
| Every texture use was formatted as a log line, then dropped | Checked before formatting |

Mesa's part is in `tools/mesa-op2/fd4-sysmem-cpu.patch`.

### Fewer GPU jobs

Build: `fdjobs`. Effects went from 45 to 52 fps. The user's words: "smooth asf".

**The problem.** The user noticed that Effects was smooth, but app switching, App Library and opening apps were not.

| Screen (19:55 boot) | GPU jobs per frame | Speed |
|---|---|---|
| Home screen, not moving | 1–2 | – |
| Effects | about 11 | 45–51 fps |
| The slow stretch | 52–80 | 12–16 fps |

The jobs were tiny, and the GPU was only 10–24 % busy. The CPU has to prepare each one.

**The cause.** Every time an effect read back what was drawn (framebuffer fetch), Mesa ended the job.

**The fix** (`tools/mesa-op2/fd4-texture-barrier.patch`):

- The read-back now flushes the GPU's caches *inside* the job, and the job goes on.
- A job that already has 32 draws still ends. That way the GPU starts early, because iOS waits for it after each frame.

**Two more fixes in the same build:**

- The 5.3 MB wallpaper was copied again after every frame. Now it is copied only when a sample of it changed.
- Three Metal methods that went through slow tracing code are now real methods.

### Shaders

**Building a new shader** takes up to 1.6 s, on the render thread. That was much of the home screen lag on the 19:42
boot: 23 of them, 26 s in total.

**Saved shaders were lost with every driver update.** They were tied to the exact driver file. Now they are tied to the
compiler's source code (`tools/mesa-cache-id.sh`). An update that does not change the compiler keeps them.
`tools/mesa-op2/cache-id-known.txt` lists builds with the same compiler.

**Saved shaders still took 125–145 ms each.** Nearly all of that went into reading the whole shader file again, just to
list its settings. The `fcmemo` build reads it once for each shader function.

**Old debugging code** stopped the GPU and read the screen back, up to 80 times after start. It is off in `fcmemo`.
`OP2MTL_PROBE` turns it on.

### Hardware SHA-256

- The kernel signs its messages and checks app code with SHA-256. It used plain C code.
- It now uses the CPU's SHA-256 instructions. At first use it compares both versions, and keeps the C code if they
  differ.
- 64 blocks take 346 ticks instead of 3163.
- Effects did not get faster, so this was not the limit.

### Home button and wake-up

- **Home button:** our kernel waited for 150 drawn frames. A still lock screen draws only 6–20, so it always waited the
  full 150 s. Now it is ready 5 s after the 6th frame, and an earlier press is kept.
- **Wake-up:** on the 19:07 boot, iOS turned the display off at 127 s and nothing woke it. The wake press is now kept
  until the Home button service is ready.

### What the remaining GPU jobs are

Measured on the 20:37 boot, in Effects:

- 10 jobs a frame: 9 drawing passes that iOS asks for, and 1 to finish the frame.
- About 22 read-backs a frame, and none of them ends a job any more.
- So there is nothing left to gain from read-backs.

---

## 7. Ideas from other projects

### Arcturus (HakiOS)

Source: hakios-xnu-kernel, branch `common`, f6255b62, `graphics/arcturus/` (MIT).
Local copy: `reference/hakios-arcturus`.

**How it compares:**

| Part | Arcturus | Ours |
|---|---|---|
| GPU and iOS | Adreno 6xx/7xx, iOS 16.5 and later | Adreno 430, iOS 15.6 |
| Metal device | `ArcturusEngineCA.m` | `OP2Metal.m` |
| Shader compiler | HakiOS front end and Mesa ir3 | The same |
| GPU commands | Its own, for A6xx | Mesa's a4xx driver |
| Buffers | Write-combined, never cleaned | The same for small ones, since `gpu_wc=6` |

**Can be used:**

| Idea | What it gives | State |
|---|---|---|
| No cleaning when a job is sent | Less CPU time per job | Done |
| Special versions of Apple's big shaders | Less GPU time | Not started. The GPU is not the limit now. |
| Prepare shaders before they are needed | No hitch the first time something appears | Not started |
| Reuse command memory | 2–9 % of drawing time on their side | Check first what Mesa already does |
| Their notes on Metal rules that crash apps | Safer behaviour | Not checked against iOS 15 |

**Cannot be used:** its GPU command code, tiling and compression. They are for a different GPU generation.

### HakiOS for the Xiaomi alioth

Source: github.com/xiongnemo/hakios-alioth, branch `alioth`, bd86bcf6.
It is MIT, except the XNU parts (APSL 2.0). Anything we use needs credit. Nothing has been copied so far.

| Idea | Where | State |
|---|---|---|
| Answer the "reused buffer" request in the driver | `tools/mesa/hakios-drm/hakios.drm.c` | We already had the same fix |
| Cheaper tracking of buffers per job | `tools/mesa/fd-state-stream.patch` | Candidate. Mesa code we share. |
| Skip setting what has not changed | `alioth_metal.m`, `air_metal.c` | Idea only |
| No cache flush when a core goes idle | `osfmk/arm64/cpu.c` | Candidate. Measure first. |

---

## 8. Every boot of 13 December

The logs are `logs/usb-20261213-<time>.log`. They are not in the repository.

| Boot | What was tested | Result |
|---|---|---|
| 13:59 | Cache probe | Found no buffer to check |
| 14:08 | Cache probe, corrected | No unwritten data found |
| 14:14 | `gpu_clean=0` | **GPU hangs** |
| 14:24 | Probe of the big pool | No unwritten data found either |
| 14:34 | Page-table check | All buffers were cached, not write-combined |
| 14:41 | `gpu_wc=1` | Works, but the frame copy takes 82 ms |
| 14:49 | `gpu_wc=2` | Works, 21–23 fps |
| 14:55 | `gpu_wc=3` | **GPU hangs** |
| 15:03 | `gpu_wc=4` | Works, 21–22 fps |
| 15:08 | `gpu_wc=5` | Works, 21–22 fps |
| 15:17 | `gpu_wc=6` | Works, 22 fps, no cleaning |
| 15:27 | Direct scan-out | 28–29 fps, black band |
| 15:35 | Wait for the GPU before showing a frame | 28–29 fps, it never had to wait |
| 15:46 | Counters for the black band | iOS draws into the page being read |
| 16:06 | Free a page when the panel is done | 28–29 fps, band still there |
| 16:21 | Frames timed to TE | 28–35 fps, best 57 |
| about 18:05 | GPU load counters | GPU only 20–31 % busy |
| 18:25 | Profiler | One thread is the limit |
| 18:42 | Early Home button, full profile | 31 fps average |
| 19:07 | `cpufix` driver | Never reached the lock screen: the display slept |
| 19:42 | Early wake-up, `cpufix` driver | 48 fps average |
| 19:55 | Hardware SHA-256 | About 47 fps, no gain |
| 20:21 | `fdjobs` driver | 52 fps average |
| 20:37 | `fcmemo` driver | Mostly 55–57 fps, but a lighter Effects scene than before |
| 20:45 | Ticks from a fixed clock | Ticks exact, but Effects about 54 fps, was 56 |
| 23:34 | `poolfall` kernel, Flappy Bird added | No lock screen in 240 s: iOS was rebuilding its app list (`lsd` 61 s of CPU) |
| 23:40 | The same, 480 s | Lock screen at 112 s. No refused previews. Flappy Bird crashes at its first frame |
| 00:07 | The same, with `reflection` and the HEIC test | Lock screen at 81 s. HEIC error -6662. Flappy Bird runs, grey screen. GPU check: one hang (`scenekit.gles2.snapshot`) |
| 00:26 | `planes` kernel, `smallreads` driver | Lock screen at 83 s. HEIC error is now -12780. Flappy Bird draws, colours at full strength |
| 00:47 | Same kernel, `no8bit` driver | Flappy Bird's colours right. Cause of -12780 found. Max 60 °C |
| 01:03 | `ports2` kernel | No flicker seen in the log, but Flappy Bird at 28 fps: direct layers. Max 61 °C |
| 17:16 | `remote` kernel (it still had the `ports2` surface code, see below) | Remote control works. Stills tiles load. Flappy Bird 28 fps |
| 17:39 | `portsnoca` kernel, `surfimg` drivers | Lock screen at 97 s. Game upright in its buffer, but the screen is black. Wallpaper: compiler stuck |
| 17:55 | `caport` (same kernel, `op2caport=1`), colour conversion on the CPU | UI at 92 s. Stills: 9 of 9 tiles. Wallpaper preview opens, plain dark red. Flappy Bird upright on the screen, 27 fps. Max 55 C |
| 18:10 | `scaler` kernel | UI at 89 s. Wallpaper preview has the real colours, in strips. Not set. Flappy Bird upright, 27 fps. Max 58 C |
| 18:22 | `usecount` kernel | UI at 89 s. iOS 15 wallpaper whole and set. The user saw glitches, two short freezes and a red X in the game. Flappy Bird 27 fps. Max 57 C |

The averages use slightly different parts of each Effects run, so differences of 1–3 fps mean little. That is why the
19:55 boot is "about 47" here and 45 in the comparison with 20:21.

### Reading a profile

The tools are in `tools/prof/`:

| Tool | Shows |
|---|---|
| `reg.py` | Time by library |
| `prof.py` | Time by function |
| `addr.sh` | What a single address is |

### The original notes

The long version, with every measurement as it was written down:

```bash
git show 63d4019:docs/ARCTURUS-PORT.md
```
