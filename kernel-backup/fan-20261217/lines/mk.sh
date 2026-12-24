cd /private/tmp/claude-501/s/897412136173/scratchpad/fan-lines
for p in "a tearproof.patch" "b wholeshot.patch"; do set -- $p; : > $2; for f in iokit/Kernel/arm/OP2Framebuffer.cpp iokit/Kernel/arm/OP2GPU.cpp bsd/dev/op2_usb.c; do diff -u --label a/$f --label b/$f orig/$f $1/$f >> $2; done; done
