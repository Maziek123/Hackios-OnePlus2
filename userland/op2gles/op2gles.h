#ifndef OP2GLES_H
#define OP2GLES_H

#ifdef __cplusplus
extern "C" {
#endif

void *op2gl_create(int api, void *shared_st);
int op2gl_make_current(void *handle);
void op2gl_destroy(void *handle);
void *op2gl_st_context(void *handle);

#ifdef __cplusplus
}
#endif

#endif
