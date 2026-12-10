/* Cg shaders compiled on the console itself, with the user's SceShaccCg
 * (ur0:data/libshacccg.suprx), and cached as GXP in ux0:data/mgs/shaders.
 * A cached program is reused as long as its source text is unchanged. */
#ifndef VITA_SHADER_H
#define VITA_SHADER_H

#include <psp2/gxm.h>

enum { VITA_SHADER_VERTEX = 0, VITA_SHADER_FRAGMENT = 1 };

/* Returns a malloc'ed GXP program (kept for the life of the process), or
 * NULL after logging the compiler's diagnostics. */
const SceGxmProgram* Vita_ShaderGet(const char* name, const char* source,
                                    int profile);

/* Drops the compiler module once every program exists (3.4 MB). */
void Vita_ShaderReleaseCompiler(void);

/* --vita-shadertest: compiles the probe shaders and reports what the
 * console's compiler accepts. */
int Vita_ShaderTest(void);

#endif
