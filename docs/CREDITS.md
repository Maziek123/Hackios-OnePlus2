# Credits

| Project | Licence | What we use |
|---|---|---|
| [Apple open source](https://github.com/apple-oss-distributions) | APSL 2.0 | The kernel `xnu-8020.140.41`. Built into it: `libpthread-486.100.11` and the file system `hfs-627.100.6` |
| [ios-sweet](https://github.com/dipa-studio/ios-sweet) (dipa-studio) | see the project | The method this port started from, and how to build Apple's HFS into a kernel without kexts |
| [hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel), hakios-metal | MIT | The Metal shader front end for Mesa, the libdrm stand-in, and the RTC clock-offset design (`op2_clock.c`, HakiOS commit `6d5139e9`) |
| [Mesa](https://mesa3d.org) | MIT | freedreno, ir3 and NIR. Fetched and patched when building |
| [FFmpeg](https://ffmpeg.org) 6.1.2 | LGPL | The H.264 and HEVC decoders in `userland/op2video` |
| [Veerhooda/xnu](https://github.com/Veerhooda/xnu) | APSL 2.0 | The iOS 12 port this work began with |
| Linux kernel for the OnePlus 2 (Qualcomm, OnePlus) | GPL 2.0 | Read for register values, clocks and pins. The code here is our own |
| Tested IPAs (`ipa/`) | MIT / MIT-Edited / MIT + BSD-4-Clause | SystemCheck 1.8 (build 58, `c71696e`), FlappyBird 4.5, TrollStore 2.1.1 (`trollstorehelper` statically links OpenSSL 3.x, Apache-2.0). Full terms and Apple ToS notes in [`../LICENSE`](../LICENSE) |

Apple's IPSW files, frameworks and device trees are not part of this repository. You need your own copy.
