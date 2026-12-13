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

**Newest build:** `out/deploy-20261213-fcmemo`. No results yet.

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

### What causes the remaining GPU jobs

- Effects still needs about 10 jobs a frame. The slowest stretch needs 26.
- The counters printed only once on the 20:21 boot, because backboardd had used up its 700 log lines.
- The fcmemo build fixes the counters.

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
| `out/deploy-20261213-fcmemo` | Saved shaders load faster, counters fixed | no results yet |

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
