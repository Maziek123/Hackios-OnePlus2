# iOS 15 shared-cache tools

Small readers for iOS 15's split dyld shared cache (`dyld_shared_cache_arm64` + `.1`…`.N` + `.symbols`), used to
turn crash addresses from the phone's log into function names and to read the code around them. Run them from the
repository root (dis15.py imports `tools/disas_cache.py`).

Mount the root image read-only first, e.g.
`hdiutil attach -readonly -nobrowse -mountpoint /tmp/ios15root out/ios15-userdata.dmg`; the cache is then
`/tmp/ios15root/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64` (`$C` below).

Addresses in `OP2 CRASH` lines are slid: subtract the `cache slide` printed on the same line first.

| Tool | Use |
|---|---|
| `dscmap.py $C ADDR...` | which image an (unslid) address is in, and the offset into it |
| `symdump.py $C LO HI` | local symbols (from `.symbols`) between two addresses: the last one at or below an address is its function |
| `dis15.py tools/dsc15 $C LO HI` | disassemble a range; `adrp+add` string references are annotated (`; "..."`) |
| `sects.py tools/dsc15 $C IMAGE_BASE` | an image's sections (e.g. its `__cfstring` and `__text` ranges) |
| `dsc15.py` | the reader the others use: `Cache(path).rd(va, n)` reads bytes at a virtual address across all cache files |

Exported names are not in `.symbols` (only locals): for an export, disassemble the image and search for the string
or the call instead. Written during the iOS 15 bring-up (2026-12-04/05).
