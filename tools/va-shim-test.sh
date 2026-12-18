#!/usr/bin/env bash
# Mac test of userland/op2audio/virtualaudio: the bundle loads a stand-in for Apple's VirtualAudio. Checks that the
# stand-in's imports are changed before its constructors run, that its messages are decoded, and the guard.
#   bash tools/va-shim-test.sh WORKDIR
set -euo pipefail
R="$(cd "$(dirname "$0")/.." && pwd)"; W="$1/va-shim-test"; rm -rf "$W"; mkdir -p "$W"; cd "$W"
cat > mg.c <<'X'
unsigned long long MGGetProductType(void) { return ~0ull; }
X
cat > real.c <<'X'
#include <os/log.h>
#include <CoreFoundation/CoreFoundation.h>
extern unsigned long long MGGetProductType(void);
__attribute__((used, section("__TEXT,__op2test"))) static const char mark[] = "x";
struct { unsigned model; unsigned char known; } op2_model;
static unsigned long long early;
__attribute__((constructor)) static void c(void) { early = MGGetProductType(); op2_model.known = early == 0x0f16befd; op2_model.model = 94; }
__attribute__((visibility("default"))) void *New_VirtualAudio_PlugIn(CFAllocatorRef a, CFUUIDRef t) {
	os_log_t l = os_log_create("x", "y");
	for (int i = 0; i < 40; i++) os_log(l, "%25s:%-5d round %{public}s %d", "Real.cpp", 12, "abc", i);
	os_log_error(l, "%s %u early 0x%llx", "bad", 7u, early);
	return &op2_model;
}
X
cat > main.c <<'X'
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdio.h>
int main(void) { void *h = dlopen("shim.bundle", 2); if (!h) { puts(dlerror()); return 1; }
	void *(*f)(CFAllocatorRef, CFUUIDRef) = dlsym(h, "New_VirtualAudio_PlugIn"); printf("object: %s\n", f(0, 0) ? "yes" : "no"); return 0; }
X
clang -Wall -dynamiclib -install_name "$W/libmg.dylib" -o libmg.dylib mg.c
clang -Wall -dynamiclib -o real.dylib real.c libmg.dylib -framework CoreFoundation
AT=$(nm real.dylib | awk '$3=="_op2_model"{print "0x"$1}')
clang -Wall -Wextra -bundle -fvisibility=hidden -DOP2VA_TEST -DREAL="\"$W/real.dylib\"" -DSTATE="\"$W/state\"" -DOFF="\"$W/off\"" -DMODELAT=$AT \
  -o shim.bundle "$R/userland/op2audio/virtualaudio/OP2VirtualAudio.c" -framework CoreFoundation -framework IOKit
clang -Wall -o main main.c libmg.dylib -framework CoreFoundation
: > /private/var/tmp/op2va.log
for i in 1 2 3; do echo "== start $i"; ./main; done
touch off; echo "== switched off"; ./main; rm off
sed "s#$W#W#g" /private/var/tmp/op2va.log | cut -d' ' -f2- | uniq -c; rm -f /private/var/tmp/op2va.log
