/*
 * OP2Metal: Metal shader source to a metallib, with iOS's own compiler.
 */
#ifndef OP2_MSL_H
#define OP2_MSL_H

#include <stddef.h>

/*
 * Compile SOURCE with ARGS (one string of compiler options, as Metal.framework makes it). 0: *out (malloc, the caller's)
 * is a metallib of *out_size bytes. Not 0: no library. *log (malloc, or NULL) is what the compiler said, also on success.
 */
int op2_msl_compile(const char *source, const char *args, void **out, size_t *out_size, char **log);

#endif /* OP2_MSL_H */
