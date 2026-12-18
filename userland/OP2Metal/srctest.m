/* srctest BUNDLE: shaders as source through OP2Metal's device (host: the bundle and pretend driver of tools/waittest.sh) */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>

static int failed;
static void
check(const char *what, BOOL ok, NSString *more)
{
	printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what, more ? ": " : "", more ? more.UTF8String : "");
	failed += !ok;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc != 2 || !dlopen(argv[1], RTLD_NOW | RTLD_LOCAL))
			return printf("usage: srctest BUNDLE (%s)\n", dlerror()), 2;
		id<MTLDevice> d = (id)[NSClassFromString(@"OP2MetalDevice") alloc];
		NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
		    "kernel void k(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i * N; }\n";
		NSError *e = nil;
		MTLCompileOptions *o = [MTLCompileOptions new];
		o.preprocessorMacros = @{ @"N": @3 };
		id<MTLLibrary> l = [d newLibraryWithSource:src options:o error:&e];
		check("a macro, a number", l && !e && [l.functionNames isEqual:@[ @"k" ]], e.localizedDescription);
		check("its function", [l newFunctionWithName:@"k"].functionType == MTLFunctionTypeKernel, nil);
		o.preprocessorMacros = @{ @"N": @"(1 +\n 2)", @"EMPTY": @"" };
		o.fastMathEnabled = NO;
		o.languageVersion = MTLLanguageVersion2_0;
		l = [d newLibraryWithSource:src options:o error:&e];
		check("macros of two lines and of nothing, no fast math, Metal 2.0", l && !e, e.localizedDescription);
		l = [d newLibraryWithSource:src options:nil error:&e];
		check("without its macro: an error at line 3", !l && e.code == 3 && [e.localizedDescription containsString:@":3:"],
		      e.localizedDescription);
		l = [d newLibraryWithSource:src options:nil error:NULL];
		check("the same, no place for the error", !l, nil);
		l = [d newLibraryWithSource:@"kernel void k(device int *o [[buffer(0)]]) { int unused; o[0] = 1; }" options:nil error:&e];
		check("a source with a warning still gives a library", l != nil, e.localizedDescription);
		l = [d newLibraryWithSource:@"" options:nil error:&e];
		check("an empty source", (l && l.functionNames.count == 0) || (!l && e), e.localizedDescription);
		dispatch_group_t g = dispatch_group_create();
		__block int good = 0;
		for (int i = 0; i < 8; i++) {
			MTLCompileOptions *each = [MTLCompileOptions new];
			each.preprocessorMacros = @{ @"N": @(i) };
			dispatch_group_enter(g);
			[d newLibraryWithSource:src options:each completionHandler:^(id<MTLLibrary> lib, NSError *err) {
				if (lib && !err) __sync_fetch_and_add(&good, 1);
				dispatch_group_leave(g);
			}];
		}
		dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
		check("eight at once", good == 8, nil);
	}
	puts(failed ? "FAILED" : "all passed");
	return failed != 0;
}
