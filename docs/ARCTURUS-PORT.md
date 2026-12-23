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

### What limits Flappy Bird (2026-12-16, from the 20:12 and 20:25 logs)

- **The slow sink from 57 to 31 fps is the game's own bug.** After Game Over `pipeSpawner` (GameScene.swift) keeps adding an
  invisible pipe every second, and nothing removes them while `moving.speed` is 0. A new round brings 57 fps back. CPU clock
  and GPU time per job stay the same meanwhile. Judge fps during play, not on the Game Over screen.
- **Each frame costs about 14 ms of GPU time**: two game jobs of about 6 ms and one of backboardd's, 1.8 ms. By the code
  a colour clear is a job of its own, so the second game job is probably the full-screen clear.
- **The GPU runs at 300 MHz** (`gpu_khz`, default 300000; 305 measured) with VDD_GFX voted to corner 2. Android's steps for
  this chip (kgsl, read in TWRP): 180, 305, 390, 450, 510, 630 MHz.
- **We never ask for memory speed.** Android pairs each GPU step with a memory clock (msm8994-v2.dtsi, `bus-freq`; v2.1
  changes only the top step): 180 -> 300 MHz, 305 -> 460, 390 -> 691, 450 -> 777, 510 -> 1036, 630 -> 1296. The RPM
  resource is `clk2` id 0 (bimc); `clk1` id 1 is snoc. What ours runs at under iOS is not measured. TWRP idle: 648 MHz.
- **Not known:** whether the RPM raises VDD_GFX by itself for a faster GPU clock. Android's clock driver has no
  voltage table for it, which suggests so.
- **Tested: `gpu_khz=390000`** (20:45 boot, saved boot setting). Accepted, 390 MHz measured, no hang, peak 65 C. GPU time
  per frame 12.2 -> 10.9 ms: 11 % less, where a job limited by the GPU clock alone would lose 22 %. So about half of the
  time is waiting for memory. fps did not rise (median 50, max 57): the GPU is not the only limit.
- **Tested: `op2ddr=1036`** (20:52 boot, kernel `ddr`, GPU still 390 MHz). The RPM accepted the memory clock; GPU time per
  frame 10.8 ms against 10.9: no gain. So the memory clock is not the limit, or it was already high enough (not
  measured). What the half of the time is that does not follow the GPU clock is open. Default stays off.
- **The GPU alone does not explain the fps:** game + backboardd need about 12.5 ms, a 60 Hz frame has 16.7. The tick
  (`OP2 FB TICK`) came 17.54 ms apart, which caps us at 57, and a frame that misses one waits for the next.
- **Tested: `op2tick60=1`**, GPU 390 MHz (20:58 boot). Ticks 16.67 ms apart as meant. Same measure for all four runs, median fps
  during play (without the Game Over screen) and GPU jobs out of 512 that touch the page being shown:

  | Boot | Setting | fps | GPU ms per game frame | Overlap | Peak |
  |---|---|---|---|---|---|
  | 20:25 | 300 MHz | 53.0 | 12.2 | 2 | 67 C (8 min) |
  | 20:45 | 390 MHz | 51.2 | 10.9 | 7 | 65 C (4 min) |
  | 20:52 | 390 MHz, `op2ddr=1036` | 51.8 | 10.8 | 9 | 65 C (3 min) |
  | 20:58 | 390 MHz, `op2tick60=1` | 53.8 | 10.7 | 11 | 64 C (2.5 min) |

  One short run each, different play: 53.8 against 53.0 is no proven gain. **The GPU is not what limits the game's fps.** The
  overlap grows with the faster GPU, which may make the black band worse. Next: log where a missed frame loses its time
  (tick, game, GPU, backboardd, transfer) instead of trying more settings.
- **What helped: fewer wake-ups** (21:08 boot, kernel `wake1`, same GPU and tick settings): 56.5 fps in play (53.8 before),
  59.5 on a quiet game screen, up to 60.1. One run. See "Heat" in HANDOVER-IOS15.md.
- The game's own counter can show 60.0 right after a pause (user, 20:52 boot). Trust `fps=` in the log.
- **Black lines:** in remote screenshots they are rows lost on USB. On the panel: the GPU still sometimes draws into the
  page being shown (40 of 96 TEARDIAG lines in the 20:25 boot are not zero), so the old band may still be there.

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

## Colour clears inside the pass's job (17 December 2026, on the phone since 16:54)

- **Why:** `clear_render_target` (Gallium's blitter) sets a framebuffer of its own, so every colour clear was a GPU job of its own:
  Flappy Bird made 602 jobs for 301 frames, all ended by "write" (`jobs` line, 16 December 22:08 boot). Two jobs of about 4.9 ms a frame.
- **Change** (`op2mtl.c`, `pass_begin`): with one colour attachment and no integer format, `pipe->clear` draws the clear as the first
  rectangle of the pass's job, as the depth clear already did. Everything else goes the old way. `OP2MTL_CLEARJOB=1`: the old way always.
  The `jobs` line ends with `clears A+B`: inside the pass, as jobs of their own.
- **Result (16:52 boot, swapped in over SSH without a reboot, GPU 390 MHz):** `cleartest`: 112 of 112 `pixels` lines the same; full-screen clear
  plus draw 7.7 to 8.0 ms the old way, 2.7 and 3.5 ms the new way (one round of three 8.6). Flappy Bird's title screen: GPU busy **70 % -> 40 %**,
  600 -> 300 jobs in 5 s, commit + wait 10.0 -> 5.9 ms on average, 60 fps. In play (short stretches) 281 to 295 frames per 5 s.
- **Heat not measured:** the title screen ran for about 45 s only, after a cool start. backboardd's own clears still are jobs of their own
  (`clears 0+232`): not the plain case, reason not looked up.
- **SystemCheck's Metal tab, 98 tests:** none worse than on 9 and 14 December. `metal.mps` (matrix product) hangs the GPU for 2 s each run, as on
  9 December; the kernel restarts it. SystemCheck aborted twice (also 9 December), noted at mps.histogram and metal.api.
- **Test:** `userland/op2mtl/cleartest.c` (`out/cleartest/`), offscreen, run with and without `OP2MTL_CLEARJOB`: the `pixels` lines must be the
  same. 7 formats, 4 sizes, with draws, a second pass and depth; then the time of a full-screen clear with a draw on top.
- **How it was tried over SSH:** test first from `/private/var/tmp`; only if it passes replace `/usr/local/lib/op2mtl.dylib` and restart backboardd.
  The old file: `out/cleartest/op2mtl-old.dylib`, also in `kernel-backup/clear-in-pass-20261217/pre` (without the padding).

## Frames run ahead of the GPU (17 December 2026, tested on the phone, NOT installed)

- **Off by default** since it fails `waittest` on the phone (`op2nowait=1` turns it on).
- **Why:** every commit waited for the GPU, so a game's frame cost its CPU time plus its GPU time.
- **Change** (`OP2Metal.m`, comment RUNNING AHEAD): a command buffer that presents its own drawable is not waited for. A serial
  completion queue waits for its fence, presents, then runs the handlers in commit order. One frame ahead at most (`op2nowait=2`: two).
  Uploads, read-back and blits by the CPU first wait for committed work (`gpuDrain`).
- **Still waits:** a buffer that presents nothing or wrote another shared surface too, `presentsWithTransaction`, backboardd and SpringBoard.
- **The old way again:** `op2nowait=0`, `OP2METAL_WAIT=1` in the environment, or a file `/usr/local/lib/op2metal.wait` when the app starts.
- **Review fix:** `waitUntilCompleted` came back before the buffer's handlers had run. It now waits for them, one second at most.
  Textures named as resolve targets count as written.
- **Test:** `bash tools/waittest.sh host` (real `OP2Metal.m`, pretend GPU, then the thread checker): old way, one and two ahead give the same
  `result` lines, no races; a driver that never waits fails 207 checks. `phone` builds `out/waittest/`.
- **Open:** real fps and heat; whether QuartzCore takes `present` from another thread; `enqueue` order is still not kept (buffers run in
  commit order; Flutter relies on it).

## Six more Metal fixes (17 December 2026, on the phone since 17:53)

In the tree on top of the change above; originals in `kernel-backup/metal-fixes-20261217/pre`, files for the phone in `out/metal-fixes/`.
1. Colour clears inside the pass's job also with several attachments (backboardd's passes have two).
2. Compute shaders that use register r24 or higher get the small thread size (`fd4-compute-threadsize.patch`): the likely cause of the
   `metal.mps` hang. A dispatch that needs private memory is skipped with a log line.
3. Encoder calls that were missing: indirect draws and dispatch, base vertex and instance, blend colour, the array setters (Maps uses some).
4. ETC2 and EAC textures.
5. Multisampled passes are drawn with one sample (jagged edges; before, nothing was drawn).
6. A nil argument encoder no longer aborts (cause guessed).

A seventh (optional buffer arrays) changes the shader cache id, so every shader would be compiled again: kept for later.
The shader cache id is unchanged by these six.

## A finished job was not all in memory (17 December 2026, OPEN: the flush below did not cure it)

- **Found** by `waittest` on the phone (17:30 boot): with frames running ahead, 3 of 18 runs failed, all while the screen was busy or just had been;
  waiting at every commit passed 12 of 12. In the run that measured it, 1 of 8 points of a finished frame kept the old picture for 37 ms.
- **Likely cause:** Linux ends every a4xx job with `CACHE_FLUSH_TS`. Our kernel writes the fence with a plain `CP_MEM_WRITE` once the GPU is idle
  (`emitFence`), and freedreno's fd4 adds no flush at the end of a sysmem job. The last pixels can stay in the colour cache.
- **May also be the black lines on the panel:** the display reads memory, not that cache. Unproven; the old way has the same gap.
- **Fix** (`tools/mesa-op2/fd4-sysmem-end-flush.patch`): HLSQ_FLUSH, CACHE_FLUSH and a wait at the end of each drawing job, as
  `fd4_texture_barrier` does already. `OP2MTL_NOENDFLUSH=1`: the old way. No kernel change.
- **Next test:** `waittest` now looks at 4080 points of every frame. `out/waittest/OP2Metal-try` loads `op2mtl-try.dylib` from the test folder,
  so nothing is installed first: run it with and without `OP2MTL_NOENDFLUSH`, with and without `OP2METAL_WAIT`, while a video plays.

**Result (17:48 boot):** with the flush 3 of 10 runs with frames ahead still failed, without it 3 of 4; waiting at every commit 6 of 6 passed. Stale
spots: 1 to 95 of 4080 points, scattered, with the picture that surface held before. So the colour cache is not the whole story, or this
flush does not empty it. Not looked at yet: how long they stay wrong with the flush, and whether the CPU's or the GPU's side is stale.
The gain would be small for Flappy Bird: its commits take 4 ms, and it already runs at 58 to 60 fps.

## The GPU draws into the page the panel is being sent (17 December 2026, measured)

- `TEARPROOF` (log only, `OP2GPU.cpp`, `OP2Framebuffer.cpp`), 17:48 boot: 213 of 503 jobs that draw into the page last sent overlapped its transfer, by
  the GPU's own clock; in the first two groups 760 and 691 rows of the 1920 went out meanwhile on average. Mostly while the interface
  starts and during transitions; none in most groups of steady play.
- A pass that begins with a clear makes the page black first, so the panel can show black or old strips. **The best explanation so far for
  the black lines;** that the eye sees them there is not proven.
- Why it happens: CoreAnimation polls SwapWait, and a poll is answered "free" while the page is still being sent. Answering "busy"
  froze the welcome screen on 4 December.
- **Fix, works** (18:01 boot, snapshot `hold1`: **0 of 953** jobs during a transfer, 284 waited, 24 ms at most, Flappy Bird still 60 fps; `op2hold=0`: off): such a job waits in the kernel (`gemSubmit`) until the page's rows are out,
  32 ms at most. Up to about 29 ms when it comes right after the kick, since the transfer starts at the next refresh. Line `OP2 GPU HOLD`: how
  many jobs waited and how long; with it `TEARPROOF` should count close to 0 jobs during a transfer. Its timing logic passed a simulation on the Mac.
- **The user still sees black lines**, so this was not their cause (see "Black lines: what they are not"). And SpringBoard froze once (next section).
- **Not covered:** a page presented but not yet being sent, when CoreAnimation draws into it again.

## Results of the same boot

- Six Metal fixes: `cleartest` (now also two colour attachments) 148 of 148 `pixels` lines the same, clear + draw 7.6 -> 2.5 ms. The map in iOS's
  location question is drawn. `metal.mps` not run.
- Flappy Bird's title screen: GPU busy 40 % -> 31-32 %, commit + wait 5.9 -> 4.1 ms. Fixes and clock gating came together: not separable.

## SpringBoard froze once (17 December 2026, 18:01 boot, cause not known)

- On the App Library page at about 130-138 s the picture stood still, the status bar's clock too. The 240 s snapshot: SpringBoard's main thread waits on
  a pthread condition variable, in all other boots on its message port. backboardd went on presenting the same two pages and drew nothing.
- `killall -11 SpringBoard` over SSH (our `killall` takes numbers only) brought it back in about 15 s; no crash report was written.
- Just before, remote swipes and a tap arrived during the user's own finger swipes. Both go through the same single finger, so iOS
  got a mixed-up touch. Not proven to be the cause. Rule until then: no remote touches while somebody uses the screen.
- Not ruled out: the new waiting (`op2hold=0` to compare). If it comes back: the main thread's stack is needed, PSNAP prints none for it.
- **18:25 to 19:28, seven boots:** remote swipes to the App Library in all but one or two (seen on a screenshot in three), hold on, nobody else touching: no freeze. Speaks for the mixed-up touch.
- `python3 tools/op2remote.py send 'stack SpringBoard'` now prints the stacks of its waiting threads (`OP2 TSTACK`), also with three CPUs: use it
  before restarting it, if it freezes again.

## Black lines: what they are not (17 December 2026, evening)

The user sees them on the glass, also with the hold. Checked with new remote commands, kernel `watch4`:

| Question | How | Answer |
|---|---|---|
| Does a transfer start before the last one is over? | ping-pong 0 "done" bit (0xfd901014, bit 8) at each kick | 0 of 36,711 |
| DSI FIFO errors, error reports from the panel, PHY errors? | DSI + 0x0c, 0x68, 0xb4 at each kick | 0 |
| Does the display chip read the page right? | `lines N [1]`: same page sent N times, layer mixer checksum (LM0 + 0x380/0x384) | 420 sends, always the same, also with two threads copying memory |
| Does the page change in memory while it is sent? | `watch SECS`: part of a page copied before and after its rows leave | 0 changes in over 1,900 checks (swipes, App Library, Flappy Bird, Effects, the video test) |
| Thin black bars in the picture itself? | same copies, horizontal and vertical, 48 pixels or longer, up to 24 wide | none, but for the 24-pixel gaps between the tiles in Effects, which belong there |

- So memory, display chip and link are right whenever they were checked. **Left:** the panel itself (or its settings), something shorter than 48 pixels,
  or an app not looked at. Needed from the user: where, when, and a photo or slow-motion video; and whether TWRP shows them too.
- **The user: only when something moves.** `watch1` to `watch4` never checked the top quarter at 60 fps (too late there) and looked for pure black only.
  `watch5` (19:39 boot) covers all eight parts and dark seams of 1 to 4 pixels: 169 checks while swiping, no black bar; the 4 "dark rows" are the line
  art of the Translate icon. But swiping ran at only about 19 fps with that watch on (it needs a lot of CPU), so 60 fps movement is still not proven clean.
- **Seen by camera (19:54 boot, Settings, `logs/cam/settings-20261217.mov`):** while the list scrolls, in either direction, the row cut off by the
  bottom edge of the screen is black for some refreshes; the black ends exactly at the row's border. Nothing like it in Flappy Bird. `watch` could
  not find it: it wants a lit picture under the bar. So it is in what is drawn (or not drawn), not in the panel or the link.
- **A cause found (20:07 boot, kernel `film1`):** `film SECS`, then `filmsend`, keeps every page sent to the panel, 270 x 240, in `logs/film/`. Closing
  Settings: one page has the Home Screen icons over Settings' old picture, the wallpaper is missing; the next page is right. In the same seconds
  OP2Metal logged `G pass skipped: another thread held the GPU pass lock for 100 ms` (backboardd): the whole render pass was thrown away. The
  message is in 33 logs from 14 to 17 December, 2 to 4 skips a boot.
- **Fix, on the phone since 17 December 20:26** (`out/deploy-20261217-passlock/`, sha256 37d6ee6a...; the one before: `/private/var/tmp/op2/OP2Metal-32`):
  `passLock()` waits up to 3 s in backboardd, still 100 ms elsewhere (WebKit's deadlock of 17 November), and logs waits over 20 ms with what held the
  lock. First boot: three apps closed, 0 skips, the one filmed closing is whole. Skips were rare (2 to 4 a boot), so one boot proves little.
- **Open: the black bottom row in Settings.** Camera and film at the same time (20:28): the camera sees a dark band at the bottom, all 124 filmed pages
  are whole. But `film` copies a page 1 to 2 ms after the kick, and the panel reads its bottom rows about 12 ms later.
- For the next boot (kernel `film2`, NOT tried yet): `film SECS 1` copies 30 rows at a time when the panel reads them.
- Rows lost on the cable were black in the first films: black bars in `logs/film/20261217-20*` do not count. Fixed in `tools/op2remote.py`: pages are
  decoded after the transfer, a lost row is magenta.
- The panel's on-command sets its TE signal at line 1280 (DCS 0x44), so a transfer starts there and never meets the line being shown: no tearing by design.
- **Old error:** the XFER probe read 0xfd900114. The MDP's registers start at 0xfd901000 (device tree `qcom,mdss-mdp-reg-offset`).
- LK gives the pipe one 8 KB line buffer block (24-bit splash); Android gives it two. `mdp smp 1` (four blocks, live) and `mdp qos 1` (Android's
  memory priorities) changed nothing in the checksums; both off.
- The first `watch` kernels (`watch1` to `watch3`) were too slow and reported changes that were not: ignore their "changed" lines.

## App Library background: fixed (17 December 2026)

- It was black at rest. SpringBoard asks for a picture of all its windows (`+[UIWindow createIOSurfaceWithContextIds:count:frame:]`) in a surface
  with 1080 x 4 = 4320 bytes a row. QuartzCore asks our Metal device for `iosurfaceTextureAlignmentBytes` and drops surfaces that do
  not fit (`CA::WindowServer::IOSurface::check_alignment`). We said 64; 4320 is a multiple of 32.
- Now 32 (`OP2Metal.m`, `deviceIOSurfaceAlignment`); op2mtl already took such rows (`odd_row`). On the phone since 19:23, seen right there and after a
  cold start. Driver: `out/deploy-20261217-align32` (ee91f87e), the one before: `/private/var/tmp/op2/OP2Metal-six` (0246ad62).
- The grey wallpaper previews in Settings are something else: Settings asks for a surface of 0 x 0.

## metal.mps no longer hangs (17 December 2026)

- SystemCheck's 98 Metal tests: 39 pass, 52 fail, 2 crashed at an earlier launch, 7.1 s, no GPU restart (9 December: 31 pass). `metal.mps` used to hang the GPU;
  it now finishes, but 250 of 256 values are wrong. Most other failures are one thing: no shader compiler on the phone.

## Shaders as source: the phone's own compiler (17 December 2026)

- 28 of the 44 tests that failed in the 18:46 run had one cause: `newLibraryWithSource:` gave an error, "no shader compiler on this device".
- iOS has one: `GPUCompiler.framework` (clang's Metal front end) and the `metal_stdlib` headers. On an iPhone `MTLCompilerService` runs it, but only with the
  GPU's own compiler plug-in. It does not need that for source -> metallib. `userland/OP2Metal/op2_msl.c` calls it in the process itself:
  `MTLGPUCompilerBuildFromSourceToBuffer(compiler, LLVM context, source, 0, 0, 0, options, &log, &buffer)`; from there a library goes the usual way (AIR, Mesa).
- Options as Metal.framework makes them (`sourceArguments` in `OP2Metal.m`); macros go in front of the source as `#define` lines.
- On the Mac (same library, macOS 13.6): all 27 sources in SystemCheck compile, 19 MB at most; of their 71 functions 63 translate for the Adreno 430.
  Left for the translator: compare-exchange (`k_cas`), constant arrays (`k_const`), cube read and write (`k_cube_read`, `k_cube`),
  `thread_index_in_quadgroup` (`k_more`), `k_clz`, `simd_product` (`k_simd`), a second threadgroup buffer (`k_tg_multi`).
- `functionType` was wrong for every function (the file's number, not Metal's: vertex 0, fragment 1, kernel 2). Right now.
- Test: `bash tools/waittest.sh host` now also runs `userland/OP2Metal/srctest.m`. Driver: `out/deploy-20261217-msl` (e0fcb87d...), NOT on the phone yet.
- Still missing besides these: heaps, shared events, user clip distances, multisampling, PVRTC, stitched functions, order of enqueued command buffers,
  right results in `metal.mps`; OpenGL ES has no driver at all.

## The translator's gaps for SystemCheck's sources (17 December 2026)

- `tools/mesa-op2/op2-air-metal-gaps.patch` (the AIR front end): of the 71 functions in SystemCheck's 27 sources, 70 translate for the A430 (63 before).
  New: compare-exchange (the old value back into `expected`, as Apple's compiler expects; the Adreno's own `atomic.cmpxchg`); a cube's read and write
  (the face is an argument of its own); clz, popcount and ctz of 8, 16 and 64 bits (clz through `ufind_msb`, as ir3 has no `uclz`); asinh, acosh,
  atanh; hadd and rhadd; the quad group's positions; every SIMD and quad reduction and scan (product, and, or, xor, inclusive scans).
- Not checked on the phone yet: the cube read becomes `isaml.3d`, which may not address a cube's faces; and a SIMD group here is 64 or 128 lanes, not 32.
- Left: a second threadgroup buffer (`k_tg_multi`). Its offset is known only at dispatch, and `setThreadgroupMemoryLength:atIndex:` does nothing in
  `OP2Metal.m` yet: the driver, op2mtl and the front end all need it.
- `userland/OP2Metal/srctest.m` / `tools/waittest.sh host`; AIR of a function readable with the Mac's GPUCompiler libLLVM (a 10-line
  `LLVMParseBitcodeInContext2` + `LLVMPrintModuleToString`; the scratch tool was `airdis.c`).

### First run on the phone (17 December 23:15, kernel film1)

- Installed: `out/deploy-20261217-airgaps` (op2mtl.dylib 5353b59b, OP2Metal e0fcb87d); the ones before are on the phone as
  `/private/var/tmp/op2/op2mtl-before-gaps.dylib` (6291f79a) and `OP2Metal-before-msl` (37d6ee6a). Shader cache id new (2a01a3f9...): cold.
- 30 sources compiled on the phone, none refused. SystemCheck Metal: 49 pass, 37 fail, 2 crashed, 4 skipped (18:46: 39 pass, 44 fail).
  New passes: atomic.cmpxchg, bitcast.repack, depth.clamp, engine, engine.screen, engine.screen2, mrt.clear, pointer.loop, vertex.texture, mps.probe.
- Crash, twice: SystemCheck in `fd_bo_map` <- `fd_ringbuffer_sp_grow` <- `fd4_emit_state` / `fd4_program_emit`, after GPU restarts (fence timeouts
  after metal.msaa.stencil), in metal.setbytes.many. A ring that cannot grow is not checked for.
- Wrong on the phone: cube.read and cube.write (`isaml.3d` / `stib.3d` do not address the faces as written), simd (nothing written: 0xeeeeeeee),
  quad_shuffle_down (nan), const.array (ctz/popcount of a uchar 3, not 2), point.coord, dispatch.nonuniform(.grid), occlusion, msaa.*, lod.clamp,
  restart (primitive restart), enqueue order, status times, parallel encoder, swizzle views, cvtexture, scenekit, mps.scale, features (stencil).

### The crash fixed, MPS's constants (18 December 00:20, kernel film1)

- SystemCheck's crash in `fd_ringbuffer_sp_grow` was the kernel's 2048 GEM buffers running out ("gemNew 16384 bytes refused:
  all 2048 buffer slots in use"): `op2mtl_set_bytes` made a buffer of its own per call, and metal.setbytes.many makes 4096
  calls in one pass. The bytes now go into the context's upload buffers (`u_upload_alloc`, 64-aligned, unmapped before use).
- ctz/popcount/clz of an 8- or 16-bit value: masked to its width before the 32-bit operation (`air_widen`); ir3 widens a
  uchar with a plain cov.u16u32 that keeps bits 8-15.
- Every MPS function had arrived with "constants yes (0 kept)": MPS keeps MTLFunctionConstantValues as dictionary keys, and a
  copy lost what the setter hooks had recorded. `copyWithZone:` and `reset` are now hooked too (Mac test: before 0 kept on a
  copy and a key, now 2). The `newFunction` log line lists the values.
- `air.normalize_function_constant_predicate.i8` (MPS writes the type) was not understood, so every predicate in MPS was
  "unknown"; and a buffer behind a false predicate is now absent like a texture. mps.histogram's kernel was refused, MPS
  asserted (MPSLibrary.mm:504) and SystemCheck went down. The refusal now names the predicate and its value.
- Result: no crash. 54 pass, 39 fail, 4 skipped (23:15: 49 / 37 / 2 crashed). New passes: setbytes.many, const.array, api,
  msaa.chain, msaa.chain.screen, msaa.vsout. mps.histogram runs (wrong bins). **mps.blur now fails** (middle 0.0279, want
  0.0398): with its real constants MPS takes another path, which is translated wrong -- next to look at.
- Deployed: `out/deploy-20261218-mpsfc2` (op2mtl 7e6149f4, OP2Metal 8d686a02); the ones before are on the phone as
  `/private/var/tmp/op2/op2mtl-before-mpsfc.dylib` and `OP2Metal-before-mpsfc`.

## The MPS blur (18 December, morning)

The blur that failed after MPS's constants arrived (middle 0.0279, want 0.0398) runs F13H/F13V, MPS's Gaussian passes.
Their function constant 0 is `kUseSoftwareLinearFilter`, and MPS now asked for 1 on the R32Float test image: the
sampler is read at whole-pixel spots four times and mixed by hand. MPS does that when the device says it cannot filter
32-bit floats (MPSCore keeps `supports32BitFloatFiltering` as bit 0x80 of the device flags that it passes as
constant 127; ours was 0x408, so the inherited NO). On Apple's GPUs of that class the linear sampler then reads as
nearest; the Adreno filters, so each tap was blurred again and moved half a pixel per pass. A rough model of that
(sigma^2 4 -> 4.5, shifted 1 pixel in x and y) gives 0.028, the measured value. The Adreno 430 does filter 32-bit floats
(freedreno sets texture_float_linear for a4xx), so OP2Metal now answers YES and MPS should take the one-read path
that passed before.

On the phone (06:31 boot, kernel film1, OP2Metal 59607600): MPS now passes 127=0x488 and asks F13H/F13V for 0=0.
**56 pass, 37 fail, 0 crashed, 5 skipped** (was 54/39/0/5). New passes: mps.blur (middle 0.0390, sum 1.000) and
mps.scale (bilinear halving and Lanczos, the same software filter). Nothing else changed; only the old kbd crash.

## Eight agents on the GPU (18 December, afternoon)

Read-only agents compared HackiOS's Arcturus translator with ours and looked at our own failures; fixes were checked
here before use. Theirs turned out almost identical to ours where both handle something (we already apply all their
Mesa patches), so most fixes are our own:
- **Loop pointers** (found twice, from the matrix product and from the colour histogram): `resolve_pointer_phi` dropped
  the back edge of a loop of more than one block (its latch was not yet marked live), so a stepped pointer kept its
  first value. MatrixMultiplyNN read the first 8 rows twice (C[0][0] 6, want -1; 250/256 wrong); the RGB histogram
  counted all channels into red. Fix: a block's walk position decides. 268 of 4155 MPS modules change output; three
  f16 unaligned matrix kernels now fail `ir3_ra` (they compiled only with wrong addresses).
- **Compute gather**: `uses_texture_gather` was never set, so fd4 gave tg4 the texture's own swizzle (R8 -> r,0,0,1).
- **Hangs**: metal.restart (restart index fetched as a vertex: SMMU fault 0x40 before the buffer) and metal.simd
  (ir3's getone/shared-register scan loops need a5xx). SIMD reduce/scan is now refused; restart is enabled (with an OK).
- **Others**: point coord y, cube write layers, cube read as a 2D array, sampler lod ranges, swizzled views, several
  intrinsic semantics, more than one threadgroup argument (MPS mergeLines_parallel, k_tg_multi).
- **Frame rate** (analysis only): the GPU is 8-15 % busy; backboardd's render thread spends ~17 ms CPU a frame and the
  kernel's hold ~16 ms, so frames land on every other refresh. The same `fixed_frag_lph_cph` variants miss the shader
  cache on every boot (1.3-1.6 s each): the new build logs each miss's key inputs to find why.
Deploy: out/deploy-20261218-gpuagents.
- **On the phone, 17:52** (film1, cold cache): **64 pass, 29 fail**, 0 crashed, 5 skipped (was 56/37). New passes: cube.read,
  cube.write, lod.clamp, metal.mps, point.coord, restart, threadgroup.multi, mps.histogram; nothing worse; no SMMU faults.

## Depth was off since 17 December (18 December, evening)

- Every app's log said `L depth: off` from 17 December 18:46. `fd4-sysmem-end-flush.patch` (17:37 that day) gave fd4 an
  `emit_sysmem_fini` of its own, and `depth_init` (op2mtl.c) took a set hook as a sign it could not add its own, so it
  switched depth buffers off. metal.depth passed at 16:52 and failed after.
- Fix: `depth_sysmem_fini` runs fd4's hook first, then unbinds the depth buffer; only a context already hooked by us is
  left alone. Shader cache id unchanged. Deploy: out/deploy-20261218-depthfini (op2mtl 6fbf00b2).
- Phone, 18:47 (film1): **72 pass, 21 fail**, 0 crashed, 5 skipped. New passes: depth, dontcare, features (stencil),
  msaa.depth, msaa.depth.screen, msaa.many, msaa.many.screen, msaa.stencil. Nothing worse, no GPU faults, home screen normal.
- Left of the "basic drawing" group: metal.clip (the translator takes `[[clip_distance]] float[2]` for one float) and the
  two triangle tests, which expect the K40 driver's own habit (a pipeline with no vertex function gets a full-screen
  quad; a real iPhone refuses it): not worth copying.

## Clip distances (18 December, evening)

- The translator refused `[[clip_distance]]` outputs ("an output (clip), declared float, that arrives as an array of N").
  `tools/mesa-op2/op2-air-u-clip-distance.patch` declares them as Mesa's compact `CLIP_DIST0` float array (1 to 8) and
  stores each element on return. op2mtl gives such a pipeline `clip_plane_enable` in its rasterizer state (`p->clip_mask`,
  part of the rasterizer cache key); the A430 has no clip distances in hardware, so ir3 discards in the fragment shader
  (`nir_lower_clip_fs`), as Mesa's GL does on a3xx-a5xx.
- Mac: v_clip1 and v_clip2 translate; the 4155-module corpus unchanged (1399 compile, 0 outputs changed). Shader cache
  id 18ad3235 (cold). Deploy: out/deploy-20261218-clip (op2mtl bb8f20cd).
- Phone, 19:21 (film1, cold cache): **73 pass, 20 fail**, 0 crashed, 5 skipped; metal.clip passes ([1] right half, [2] top
  right quarter), nothing else changed. On a cold cache the lock screen took about 3.5 minutes and the first swipe was
  lost: run the tests early, the reset comes at about 8 minutes.

## Missing Metal objects (18 December, evening)

OP2Metal only (op2mtl unchanged, shader cache warm). Deploys out/deploy-20261218-objects{,2,3}; the last is OP2Metal
58629bbd. Phone, 20:02 (film1): **78 pass, 15 fail**, 0 crashed, 5 skipped; nothing worse.
- **Events** (metal.event): `newSharedEvent` / `newEvent` give an `OP2MetalSharedEvent` (value, listeners told on their
  queue); `encodeSignalEvent:value:` sets it when the buffer is done; `encodeWaitForEvent:value:` waits for nothing
  (work runs while it is encoded). `MTLSharedEventListener` is a class cluster: `allocWithZone:` makes an
  `MTLSharedEventListenerInternal`, whose `-initWithDispatchQueue:` opens a kernel port and answers nil here. Metal's
  init still runs first; only when it answers nil is a plain listener made, its queue kept beside it.
- **Heaps** (metal.heap): `OP2MetalHeap` is a budget; its buffers and textures are the device's. Placement: nil.
- **Parallel passes** (metal.parallel): sub-encoders record their calls (NSInvocation; memory passed by pointer is
  copied) and the parallel encoder's `endEncoding` replays them, in the order they were made, into one render encoder:
  a pass here holds gPassLock on one thread from start to end, so sub-encoders on other threads cannot draw directly.
- **Times** (metal.status): kernel/GPU start and end times (host seconds). chronod reads `GPUStartTime` (it got 0).
- **Enqueue order** (metal.enqueue): a buffer committed while one enqueued before it on its queue is not committed is
  held (status Committed, no handlers) until that one commits. 2 s at most; if that ever runs out, holding is off for the
  process. Only SystemCheck triggered a hold in these boots.
- `kbd` crashes in every boot today (in DataDeliveryServices, from libdispatch), before these changes too: not ours.
- **Swizzle** (metal.swizzle): textures answer `-swizzle`; a 2D texture made with `MTLTextureDescriptor.swizzle` samples
  through a swizzled view of itself (the view keeps the memory). Phone 20:15: **79 pass, 14 fail**.
- **Video planes** (metal.cvtexture): OP2Metal looked `op2mtl_texture_from_iosurface_plane` up with `RTLD_DEFAULT`, but
  op2mtl is opened `RTLD_LOCAL`, so it was never found: a two-plane IOSurface's chroma plane never reached the GPU and
  plane 0 was imported without its offset. Now looked up in op2mtl's own handle. Phone 20:27 (OP2Metal 75ab4d01,
  out/deploy-20261218-cvplane): **80 pass, 13 fail**, 0 crashed, 5 skipped; cvtexture and swizzle pass, nothing worse.
- Not bugs here: metal.refused.skip (the "refused" draw runs and writes the buffer's zeros, as Apple's would) and the two
  triangle tests (a pipeline with no vertex function): both describe the K40 driver's own behaviour.
- Left: quad/SIMD lane operations (ir3 builds them from getone and shared registers, which misbehave on the A430:
  emulating them through threadgroup memory is a project), non-uniform dispatch (needs launches of pieces, each told
  its place in the grid), MSAA, occlusion queries (new GPU register writes: needs an OK), PVRTC, SceneKit, metal.private.

## Occlusion queries (18 December, night; with the user's OK for the sample-counter registers)

- op2mtl: `op2mtl_occlusion_begin/end/result` over Gallium's `PIPE_QUERY_OCCLUSION_COUNTER`; fd4 counts with the RB's
  sample counter (fd4_query.c: `RB_SAMPLE_COUNT_CONTROL`, a `ZPASS_DONE` event), also in sysmem. Nothing written by
  hand. `OP2MTL_NOOCCLUSION=1`: none.
- OP2Metal: `setVisibilityResultMode:offset:` opens a query per change; when the pass ends every offset used gets its
  total in the pass's `visibilityResultBuffer` (Counting: samples; Boolean: 1 if any). Waits for the GPU, only in passes
  that asked for it.
- First try (22:44): 2016, 0, 0, 0 for 4096, 0, nonzero. fd_hw keeps one counter sample per batch and clears it only at
  a draw with `FD_DIRTY_QUERY` set, which begin/end_query do not set: every query after the first took the same stale
  sample. op2mtl now sets it after each begin and end.
- Phone 22:55 (OP2Metal b8e4a840, op2mtl 3393ad42, out/deploy-20261218-occlusion{,2}): **81 pass, 12 fail**, 0 crashed,
  5 skipped; occlusion passes (4096 counted, 0 hidden, Boolean 1, the unused offset left alone). No hang, no SMMU fault,
  only SystemCheck used queries; peak 54 C.

## Multisampling as supersampling (19 December)

- The A4xx multisamples only in its tile memory (GMEM, OCMEM on this SoC, which the kernel never sets up), and Mesa's
  fd4 has no MSAA ("TODO add MSAA"). So no new registers: a 2x / 4x texture is stored at 2x1 / 2x2 its size
  (op2_texture.ssx/ssy), the pass draws into that, and the resolve is a linear 2:1 blit (`op2mtl_texture_resolve`,
  u_blitter), whose sample point falls between each 2x2 block and averages it.
- A pipeline with `rasterSampleCount` 2 or 4: `[[position]]` is mapped back to the pixel's centre, `[[sample_id]]` is the
  sample's place in the pixel, point sizes are doubled. Viewports and scissors are scaled in such a pass; the
  resolve-only shortcut (drawing straight into the resolve texture) is off for it. `supportsTextureSampleCount:` says
  YES for 1, 2, 4. `OP2METAL_NOSSAA=1`: one sample, as before.
- Cost: 4x the pixels and memory in a multisampled pass. Not done: lines stay one big-target pixel wide (half a pixel
  after the resolve); `texture2d_ms` reads in shaders.
- Phone 19 December 01:02 (OP2Metal 297b2054, op2mtl 7165e303, out/deploy-20261219-ssaa): **83 pass, 10 fail**,
  0 crashed, 5 skipped. metal.msaa and metal.msaa.memoryless pass (64 grey edge pixels), and the other nine MSAA tests
  now report grey edges too. No other change, no GPU fault beyond the boot self-test, peak 49 C.

## Non-uniform threadgroups (19 December)

- `dispatchThreads:` with a grid that does not divide into its groups was rounded up to whole groups: the extra
  threads wrote past the app's buffers or over other threads' results, and kernels saw the rounded grid.
- The A4xx has no partial groups, so `op2mtl_dispatch_threads` runs such a grid as up to 8 launches: the whole groups,
  then the edge rows and columns in smaller groups. `lower_grid` (op2mtl.c, before finalize_for_gallium) makes each
  launch read the whole grid from a hidden constant buffer (16 words: the launch's first group, the grid's groups, its
  threads, the full group size): threadgroup_position_in_grid, thread_position_in_grid, threadgroups_per_grid and
  threads_per_grid come out as Metal's, threads_per_threadgroup is the edge group's own size. No new registers.
  `OP2MTL_NOGRID=1`: as before.
- Phone 19 December 01:33 (OP2Metal 27ee1a90, op2mtl bd4aba3e, out/deploy-20261219-nonuniform): **85 pass, 8 fail**,
  0 crashed, 5 skipped; both nonuniform tests pass, nothing else changed. SpringBoard runs no compute kernels.
- Seen on the way, not from this change: the App Library's background is a light blur with the home screen's icons
  readable through it (a heavy blur on 17 December 19:24). A folder's blur is the same as on 18 December 17:56.
  Visual, left for after the Metal work.


## Where a late frame loses its time (19 December, kernel `frames1`, log only)

- **New line `OP2 FB FRAMES`** (`OP2Framebuffer.cpp`, `OP2GPU.cpp`; `op2frames=0`: off): every 120 frames of the render thread (the thread
  that ends swaps), split into on-time frames and late ones (20 ms or more since the one before; 50 ms or more is an idle gap, not counted).
  Parts: `cpu` (running), `held` (HOLD in gemSubmit), `gpu wait` (cpu_prep, wait_fence), `swapwait`, `no core`, `asleep`.
  **`no core` includes the running time** (the thread's runnable timer counts both): the real wait for a core is `no core` minus `cpu`.
  Fix that in the line when the kernel is next built for another reason.
- **Result (10:47 boot, 390 MHz, peak 50 C, disk OK), the same scenes driven by remote:**

  | Scene | Late frames | Late frame: cpu | held | gpu wait | Real wait for a core |
  |---|---|---|---|---|---|
  | Swiping between home pages | 23-43 % | 12-16 ms | 5-13 ms | 0.3-3 ms | about 1 ms |
  | Scrolling the App Library | 56-92 % | 23-26 ms | 0-1 ms | 0.2 ms | under 1 ms |
  | Flappy Bird title screen | 0-4 % | 4.4 ms | 9-15 ms | 1.3 ms | about 0.3 ms |

  On-time frames: cpu 4-7 ms, held under 2 ms, gpu wait under 2 ms. SwapWait never blocks.
- **So there are two different limits.** Home page swipes and the odd late frame in games lose their refresh to the hold: the CPU part alone
  would fit. The App Library is limited by the render thread's own CPU work (25 ms a frame); the hold plays no part there.
- **App Library profile (backboardd's user samples by library):** QuartzCore 35-54 %, op2mtl 11-21 %, malloc 10-12 %, OP2Metal 1-3 %.
  About half of backboardd's samples are in the kernel; the top address is `ml_set_interrupts_enabled` (samples land where interrupts come
  back on, so it hides the real place), then `gemSubmit+0x81c`.
- **`op2hold=0` tried (11:04 boot, the same image and scenes, set in the saved boot settings):** swipes 11-22 % late (23-43 % with the hold),
  App Library unchanged (56-82 %, cpu 24-27 ms), Flappy Bird 0 late. The late swipe frames still have 14-16 ms of cpu. TEARPROOF: 17-26 jobs a
  window drew into the page during its transfer (0 with the hold). **The user: "nothing much changed and there is more tearing".** The hold stays on.
- **Next:** less CPU per frame on the render thread: it decides both the swipes and the App Library. A third page would let the hold go without
  tearing, but would win little while the CPU part is this close to 16.7 ms.

## The big cores (19 December, afternoon; parked, `op2big` off by default)

The user's idea: bring up the four Cortex-A57s one per boot (`op2_cpuboost` off). The render thread is one thread, so the gain is an
A57's speed per clock, not more cores. Steps from the OnePlus 2 kernel (OnePlusOSS `android_kernel_oneplus_msm8994`, `oneplus/6.0.1`,
downloaded to the session scratch only): `clock-cpu-8994.c`, `spm_devices.c`, `cpu_pwr_ctl.c`, `cpu_ops.c`, `msm8994*.dtsi`.

**Code (in the tree, off):** `OP2CPU.cpp` (`op2_a57_cluster_on`, `unclamp_a57_cpu`, `op2_a57_dump`, `op2_scm_io_*`), `start.s`
(MPIDR match with Aff1 on MSM8994), `tools/mkadt.py` (the 4th CPU node is the A57 0x100, compatible `arm,cortex-a57` + `arm,cortex-a53`,
so `cpus=4` = three A53 + one A57), `OP2Framebuffer.cpp` (`op2_pin_render`: the render thread bound to the A57, `op2pin=0` off). Boot-arg
`op2big`: 0 off (default), 1 read and log only, 2 power up. A core that does not start no longer panics `startAll`.

**Power-up, with the user's OK for each register:** `SAW2_CFG` 0x01 (0xf9013008; LK leaves the A57 SAW, v3.0, unconfigured), A57 mux on
GPLL0 600 MHz (0xf900f054 = 6), Q2S (0xf900f210 = 2), VCTL 0xb8 then 0x30080 (0xf901301c; the rail: S9-S11 read back on at b8), the
L2 sequence at 0xf900f000 (+0x284, +0x0c, +0x14), the core's ACC (0xf90cb000 +0x14/+0x04), the TZ boot address with aff1 bit 1, and
the L2 kick bit 0 cleared through TZ (0xf911210c; it was 0).

| Boot | Image | Result |
|---|---|---|
| 11:29 | a57one | 3/4 registered: OP2CPU matched `arm,cortex-a53` only; A57 not touched |
| 11:44 | a57two | reset within a minute: a CCI-400 read (0xf9100000) for the log, dropped since |
| 11:49 | a57dry | reads only: L2 off (0x109506), SAW v3.0 CFG 0 |
| 11:57 | a57pwr | **the A57 ran** as cpu 3 (MPIDR 0x100). Not pinned: App Library late 74 -> 50 %, swipes 28 -> 22 %; peak 64 C (warm start) |
| 12:07 | a57pin | core never started (crumbs 0); L2 STATUS 0x261a00 at release |
| 12:22 | a57kick | same; 0x261a00 at release, 0x221600 two seconds later: **released before the L2 was up** (11:57 had 0x221600 there) |
| 12:31 | a57wait | polling L2 STATUS from 1 us after the sequence: the first start froze (no USB log, about 10 min), the image started again and hung its start thread at "A57: 7 l2" until the deadline |

**Not tried:** `a57wait2` (out/snapshots/20261219-124640-a57wait2): 2 ms fixed wait, one STATUS read (+10 ms and one more if bit 18 is set),
no release while busy. **Lessons:** no CCI-400 reads; no reads of 0xf900f018 right after the L2 sequence; a freeze in the core start is
not caught by `op2_deadline`. The A57 rail stays on once up (no SPM power collapse), so expect more heat. Back on frames1 (12:55).

## Where the drawing thread's CPU goes (19 December, kernel `ktime`, log only)

`ktime` adds to the profiler the kernel call chain of each backboardd kernel sample (`kchain`: lr and two frames up), and to FRAMES
the kernel part of each frame's CPU time. Same scenes as `frames1`; this boot had the saved settings (390 MHz GPU, 60 Hz tick).

| Scene | Late frames | Late frame: cpu | of it kernel |
|---|---|---|---|
| home-page swipes | 11 % | 9-13 ms | 2.5-3.5 ms |
| App Library | 90 % | 24-26 ms | 4.7-5.1 ms |
| Flappy Bird | 8 % (mostly held) | 4-6 ms | 1.4 ms |

**The kernel is a fifth of it, not a half.** The 52 % of kernel samples on `ml_set_interrupts_enabled` are an artefact: they come
from `delay_for_interval` (`assert_wait_deadline`, `thread_block_reason`, mostly from `OP2GPU::waitForFence`): a short sleep
arms the timer with interrupts off, so the profiler's timer interrupt fires the moment they come back on. They count sleeps, not
CPU. The real kernel time: Mach message work for our IOKit calls (`ipc_kmsg_send`, `ipc_kmsg_free`, `kfree`/`zfree`,
`ikm_sign`; about a third), `gemSubmit`'s cache clean of the pool buffers (1.3 MB a job), `releaseBuffer` and the framebuffer's
calls.

**User time (App Library, about 20 ms a slow frame):** QuartzCore 35 %, op2mtl 22 %, libsystem_malloc 11 %, objc and memmove the
rest. op2mtl's part is spread over the ordinary draw path (`fd4_emit_state`, `fd_bo_*` fence bookkeeping, `fd_set_*`, the sysmem
pass setup, `bind_for_draw`); no shader is built in steady state (9 pipelines on entering the App Library, none after), and tiling is
already off (`FD_MESA_DEBUG=sysmem`). No single fix: halving both our driver's and the kernel's part would still leave the App
Library above 16.7 ms. The one big step seen so far is the A57 (74 -> 50 % late, unpinned; "The big cores").

## GPU job merging (19 December, op2mtl `fd-submit-merge.patch`, kernel `ktime`)

In the App Library a frame was about 10 GPU jobs and so 10 kernel calls (`jobs` lines: 1252 jobs for 116 commits in 5 s), each
with a Mach message, a buffer list of 50-60 and 1.3 MB of pool buffers cleaned. Mesa merges jobs (`fd_submit_sp_flush`,
`should_defer`) but only of up to 30 buffers and none with a shared buffer; OP2GPU has one ring in order and no implicit sync, so
the patch defers jobs of up to 240 buffers, shared ones too, flushes the list before it passes 100 commands or 240 buffers (OP2GPU:
128 and 256) and `op2mtl_commit` flushes it at each commit. `OP2MTL_NOMERGE=1`: as before. The shader cache id is kept
(`cache-id-known.txt`: only the submit file differs). Same scenes as `ktime` without merging (13:19):

| Scene | Late before | Late merged | Late frame cpu (kernel) | gpu wait in late frames |
|---|---|---|---|---|
| App Library | 90 % | **74 %** | 25.2 (4.7-5.1) -> 22.5 (3.5-4.4) ms | 0.1-0.3 -> 1.8-2.6 ms |
| home-page swipes | 11 % | **32 %** | 11.2 -> 13.6 ms | 0.1-0.5 -> 3.3-6.2 ms |
| Flappy Bird | 8 % | 5 % | (one job a frame: nothing to merge) | |

Kernel calls in the App Library went down 3x. But the GPU now gets a frame only once it is fully built, so the next frame waits for
it longer: the swipes lost more than the App Library gained. Next: merge only small jobs and send a job with many draws (the barrier
patch's 32) at once, with the list before it, so the GPU starts on big work early.

**Second version (16:03, `deploy-20261219-merge2`):** small jobs merge; a job of 16 draws or more goes to the kernel at once,
with the small ones before it (`OP2MTL_MERGE_DRAWS`, `flush_ring` in `freedreno_gmem.c`). Same kernel, scenes and settings:

| Scene | No merging (13:19) | Merge all (15:36) | Small only (16:03) |
|---|---|---|---|
| App Library late | 90 % | 74 % | **54 %** |
| swipes late | 11 % | 32 % | 31 % |
| Flappy Bird late | 8 % | 5 % | 8 % |

The GPU wait in the late swipe frames is back to 0.6-0.7 ms, but they now lose 6-14 ms to the hold. Kernel calls in the App
Library stay 3x fewer. Boots vary a lot: without merging the swipes were 28 % late in `frames1` (10:47) and 11 % at 13:19,
and the App Library 74 % and 90 %. The App Library gain is beyond that spread; the swipe loss may not be.

## The hold on the GPU (19 December, kernel `gpuhold`, driver `merge2`)

Held in `gemSubmit`, a job that draws into the page on the panel kept its thread, backboardd's render thread, waiting up to 29 ms
(FRAMES `held`: 6-14 ms of each late swipe frame). `op2hold=2`, now the default: `gemSubmit` puts a `CP_WAIT_REG_MEM` on the
always-on counter (`POLL_REGISTER`, `>=`, the same packet as the boot hang test) in the ring before the job and returns; the CP
waits until the page's rows are out. Near the counter's wrap (every 223 s) the CPU hold is used. `op2hold=1`: on the CPU as before.

**Result (17:23 boot, same scenes and settings):** no GPU recovery apart from the boot self-tests; TEARPROOF 0 jobs during a
transfer (of 747); waits on the GPU 11.7-14.6 ms on average, 21 ms at most.

| Late frames | merge2, CPU hold (16:03) | GPU hold (17:23) |
|---|---|---|
| home-page swipes | 31 % | **25 %** |
| App Library | 54 % | 61 % (no hold there: boot-to-boot spread) |
| Flappy Bird | 8 % | 4 % |

`held` is 0 now, but the late swipe frames wait for the GPU instead: `gpu wait` 4.5-6 ms (19.7 ms in the first group), cpu still
12-14 ms. So the render thread runs into the held job later (a fence wait or a buffer the job uses). Next: which wait that is.

**What the render thread waits for (17:38 boot, kernel `waits`, log only):** all its waits for the GPU are `wait_fence`, none
`cpu_prep` (only 40 surface preps, none longer than 5 us). In the swipes 299 of 378 ms of them were behind a GPU-held job, in the
App Library 206 of 236 ms. The cause is in OP2Metal: backboardd's commits always wait for the GPU (`gpuCommit(wait)`; running
ahead is never on in backboardd and SpringBoard, comment RUNNING AHEAD). So a hold on the GPU only moves backboardd's wait from
`gemSubmit` to the end of its commit. It still helped the swipes somewhat: the jobs before the held one run meanwhile and the
commit's own GPU time overlaps the hold. Late frames this boot: swipes 15 %, App Library 48 %, Flappy Bird 8 %.
The two real ways out: let backboardd's commit return before the GPU is done (the kernel already holds the scan-out until a page's
fence has passed), or a third page, so that the page drawn into is never the one being sent.

## Display pacing, Metal breadth, OpenGL ES bridge, and SystemCheck 1.8 (23 December)

- **GPU hold margin (`OP2GPU.cpp`, commit `41f1504`):** added boot-arg `op2holdmargin` (microseconds after transfer end, default `2700` = 2.7 ms, just past scan end at 14.69 ms; 0.3 ms glitched at the bottom).
- **TE-locked vsync and thermal curve (`OP2Framebuffer.cpp`, commit `41f1504`):** added TE-derived vsync timestamps/period (`op2tevsync`), present stage timers (`gw`/`kick`/`head`/`mid`), and a CPU thermal curve (55–70 °C mux duty at TURBO V).
- **Direct/copy split logging (`OP2Framebuffer.cpp`, commit `8914ebc`):** `FB PERF` now counts direct scanouts and CPU copy time, and logs why `directOK` fails.
- **Metal breadth (`userland/op2mtl/op2mtl.c`, `userland/OP2Metal/OP2Metal.m`, commit `41f1504`):** added subgroup NIR intrinsics, PVRTC formats, buffer offsets, and an `initWithAcceleratorPort` stub.
- **OpenGL ES bridge prototype (`userland/op2gles/`, commit `41f1504`):** added the EAGL bridge prototype (`op2gles.c`, `eagl_bridge.m`, `slots.c`, `eagl_slots_ios15.txt`, `build-ios15.sh`).
- **SystemCheck 1.8 (`out/systemcheck/`, `ipa/SystemCheck.ipa`, commit `060d682`):** updated from 1.4 (`a12ce46`) to upstream **1.8 (build 58, `c71696e`)**, compiled with Xcode 13.4.1's iPhoneOS 15.5 SDK (`minos 15.0`), with `effects.m` camera calls via KVC and `MTLGPUFamilyMetal3` written as `(MTLGPUFamily)5001` (`out/systemcheck/op2-ios15sdk.patch`). Also packaged `ipa/` (`SystemCheck.ipa`, `FlappyBird.ipa`, `TrollStore.ipa`) with licenses in `ipa/licenses/` and source/ToS notes in root `LICENSE` (commit `8914ebc`).
