/* Runtime Cg compilation on the console, cached as GXP.
 *
 * Sony's offline compiler is not available, so the programs are compiled by
 * SceShaccCg, the compiler of the PlayStation Mobile runtime that the user
 * already extracted to ur0:data (ShaRKF00D / ShaRKBR33D). The module is only
 * loaded when a program is missing from ux0:data/mgs/shaders, and unloaded
 * once the renderer has what it needs.
 *
 * SceShaccCg keeps pointers to its inputs until the output is destroyed:
 * options, callbacks and the source descriptor are therefore static. */

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/shacccg.h>
#include <shacccg_ext.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vita_port.h"
#include "vita_shader.h"

#define SHADER_DIR VITA_DATA_DIR "/shaders"

/* not in vita-headers' gxm.h; NID 0xA4297E57 in db/360/SceGxm.yml */
SceBool sceGxmProgramIsNativeColorUsed(const SceGxmProgram* program);

static SceUID compiler_module = -1;
static SceShaccCgSourceFile source_file;
static SceShaccCgCompileOptions options;
static SceShaccCgCallbackList callbacks;

/* what the compiler is asked besides the source: the cache's key covers it
 * too, so that a program compiled otherwise is not taken from the cache */
static const struct {
    int optimization, fastmath, fastprecision, fastint;
} compile_flags = {3, 1, 0, 1};

static uint64_t Fnv1a64(uint64_t hash, const void* data, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ ((const unsigned char*)data)[i]) * 1099511628211ull;
    }
    return hash;
}

static uint64_t CacheKey(const char* source) {
    uint64_t hash = Fnv1a64(14695981039346656037ull, source, strlen(source));
    return Fnv1a64(hash, &compile_flags, sizeof(compile_flags));
}

static void* AllocCb(unsigned int size) { return malloc(size); }
static void FreeCb(void* p) { free(p); }

static SceShaccCgSourceFile* OpenFileCb(const char* file_name,
                                        const SceShaccCgSourceLocation* includedFrom,
                                        const SceShaccCgCompileOptions* compileOptions,
                                        const char** errorString) {
    (void)file_name;
    (void)includedFrom;
    (void)compileOptions;
    (void)errorString;
    return &source_file; /* every program is a single file */
}

static int LoadCompiler(void) {
    static const char* const paths[] = {"ur0:data/libshacccg.suprx",
                                        "ur0:data/external/libshacccg.suprx"};
    if (compiler_module >= 0) {
        return 1;
    }
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        int status = 0;
        SceUID module = sceKernelLoadStartModule(paths[i], 0, NULL, 0, NULL, &status);
        if (module >= 0) {
            compiler_module = module;
            sceShaccCgSetDefaultAllocator(AllocCb, FreeCb);
            printf("[shader] compiler %s loaded from %s\n",
                   sceShaccCgGetVersionString(), paths[i]);
            /* SceShaccCgExt (bythos14): turns the Vita language extensions
             * back on (__nativecolor, __regformat...), which the PSM build of
             * the compiler ships disabled */
            printf("[shader] extensions: %s\n",
                   sceShaccCgExtEnableExtensions() == 0 ? "enabled" : "FAILED");
            return 1;
        }
        printf("[shader] cannot load %s: 0x%08X\n", paths[i], (unsigned)module);
    }
    printf("[shader] libshacccg.suprx is not installed: run ShaRKBR33D\n");
    return 0;
}

void Vita_ShaderReleaseCompiler(void) {
    if (compiler_module >= 0) {
        int status = 0;
        sceShaccCgExtDisableExtensions();
        sceShaccCgReleaseCompiler();
        sceKernelStopUnloadModule(compiler_module, 0, NULL, 0, NULL, &status);
        compiler_module = -1;
    }
}

static int IsGxp(const void* data, size_t size) {
    return size >= 0x9C && memcmp(data, "GXP", 4) == 0;
}

static void* ReadCache(const char* path, size_t* size) {
    SceIoStat st;
    void* data;
    SceUID fd;
    if (sceIoGetstat(path, &st) < 0 || st.st_size < 0x9C ||
        st.st_size > 1024 * 1024) {
        return NULL;
    }
    data = malloc((size_t)st.st_size);
    fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (!data || fd < 0 ||
        sceIoRead(fd, data, (SceSize)st.st_size) != (int)st.st_size ||
        !IsGxp(data, (size_t)st.st_size)) {
        if (fd >= 0) {
            sceIoClose(fd);
        }
        free(data);
        return NULL;
    }
    sceIoClose(fd);
    *size = (size_t)st.st_size;
    return data;
}

static void WriteCache(const char* path, const void* data, size_t size) {
    char temp[300];
    SceUID fd;
    sceIoMkdir(SHADER_DIR, 0777);
    snprintf(temp, sizeof(temp), "%s.tmp", path);
    fd = sceIoOpen(temp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) {
        return;
    }
    if (sceIoWrite(fd, data, size) != (int)size) {
        sceIoClose(fd);
        sceIoRemove(temp);
        return;
    }
    sceIoClose(fd);
    sceIoRemove(path);
    sceIoRename(temp, path);
}

static void* Compile(const char* name, const char* source, int profile,
                     size_t* size) {
    const SceShaccCgCompileOutput* output;
    void* program = NULL;

    if (!LoadCompiler()) {
        return NULL;
    }
    source_file.fileName = name;
    source_file.text = source;
    source_file.size = (SceUInt32)strlen(source);
    sceShaccCgInitializeCallbackList(&callbacks, SCE_SHACCCG_TRIVIAL);
    callbacks.openFile = OpenFileCb;
    sceShaccCgInitializeCompileOptions(&options);
    options.mainSourceFile = name;
    options.targetProfile =
        profile == VITA_SHADER_FRAGMENT ? SCE_SHACCCG_PROFILE_FP : SCE_SHACCCG_PROFILE_VP;
    options.entryFunctionName = "main";
    options.locale = SCE_SHACCCG_ENGLISH;
    options.optimizationLevel = compile_flags.optimization;
    options.useFastmath = compile_flags.fastmath;
    options.useFastprecision = compile_flags.fastprecision;
    options.useFastint = compile_flags.fastint;
    options.warningLevel = 1;

    output = sceShaccCgCompileProgram(&options, &callbacks, 0);
    if (!output) {
        printf("[shader] %s: the compiler returned nothing\n", name);
        return NULL;
    }
    for (int i = 0; i < output->diagnosticCount; ++i) {
        const SceShaccCgDiagnosticMessage* d = &output->diagnostics[i];
        static const char* const levels[] = {"info", "warning", "error"};
        printf("[shader] %s:%u: %s %u: %s\n", name,
               d->location ? (unsigned)d->location->lineNumber : 0u,
               d->level <= 2 ? levels[d->level] : "?", (unsigned)d->code,
               d->message ? d->message : "");
    }
    if (output->programData && output->programSize) {
        program = malloc(output->programSize);
        if (program) {
            memcpy(program, output->programData, output->programSize);
            *size = output->programSize;
        }
    }
    sceShaccCgDestroyCompileOutput(output);
    return program;
}

const SceGxmProgram* Vita_ShaderGet(const char* name, const char* source,
                                    int profile) {
    char path[256];
    size_t size = 0;
    void* program;
    int err;

    snprintf(path, sizeof(path), SHADER_DIR "/%s-%016llx.gxp", name,
             (unsigned long long)CacheKey(source));
    program = ReadCache(path, &size);
    if (!program) {
        program = Compile(name, source, profile, &size);
        if (!program) {
            return NULL;
        }
        WriteCache(path, program, size);
        printf("[shader] %s compiled (%u bytes)\n", name, (unsigned)size);
    }
    err = sceGxmProgramCheck((const SceGxmProgram*)program);
    if (err < 0) {
        printf("[shader] %s: sceGxmProgramCheck 0x%08X\n", name, (unsigned)err);
        free(program);
        return NULL;
    }
    return (const SceGxmProgram*)program;
}

/* ===== probe: which language features does this compiler accept? ===== */

static const struct {
    const char* name;
    int profile;
    const char* source;
} probes[] = {
    {"probe_vertex", VITA_SHADER_VERTEX,
     "void main(float2 position : POSITION, float4 color : COLOR,\n"
     "          out float4 oPosition : POSITION, out float4 oColor : COLOR)\n"
     "{\n"
     "    oPosition = float4(position, 0.0, 1.0);\n"
     "    oColor = color;\n"
     "}\n"},
    {"probe_native_u8", VITA_SHADER_FRAGMENT,
     "__nativecolor void main(float4 vColor : COLOR,\n"
     "    __regformat unsigned char4 fragColor : FRAGCOLOR,\n"
     "    out __regformat unsigned char4 outColor : COLOR0)\n"
     "{\n"
     "    unsigned char4 src = (unsigned char4)(vColor * 255.0);\n"
     "    outColor = (fragColor >> 1) + (src >> 1);\n"
     "}\n"},
    {"probe_native_float", VITA_SHADER_FRAGMENT,
     "__nativecolor void main(float4 vColor : COLOR,\n"
     "    __regformat unsigned char4 fragColor : FRAGCOLOR,\n"
     "    out __regformat unsigned char4 outColor : COLOR0)\n"
     "{\n"
     "    float4 dst = (float4)fragColor;\n"
     "    outColor = (unsigned char4)((dst + vColor * 255.0) * 0.5);\n"
     "}\n"},
    {"probe_fetch_uint", VITA_SHADER_FRAGMENT,
     "float4 main(float2 uv : TEXCOORD0, uniform usampler2D vram) : COLOR\n"
     "{\n"
     "    uint4 t = tex2Dfetch(vram, int4((int2)uv, 0, 0));\n"
     "    uint index = (t.x >> 4) & 15;\n"
     "    return float4(index / 15.0, 0.0, 0.0, 1.0);\n"
     "}\n"},
    {"probe_fetch_float", VITA_SHADER_FRAGMENT,
     "float4 main(float2 uv : TEXCOORD0, uniform sampler2D vram) : COLOR\n"
     "{\n"
     "    float4 t = tex2Dfetch(vram, int4((int2)uv, 0, 0), 0);\n"
     "    float w = floor(t.r * 65535.0 + 0.5);\n"
     "    float index = fmod(floor(w / 16.0), 16.0);\n"
     "    return float4(index / 15.0, 0.0, 0.0, 1.0);\n"
     "}\n"},
    {"probe_native_full", VITA_SHADER_FRAGMENT,
     "__nativecolor void main(float4 vColor : COLOR, float2 uv : TEXCOORD0,\n"
     "    uniform usampler2D vram, uniform float4 params,\n"
     "    __regformat unsigned char4 fragColor : FRAGCOLOR,\n"
     "    out __regformat unsigned char4 outColor : COLOR0)\n"
     "{\n"
     "    uint4 t = tex2Dfetch(vram, int4((int2)uv, 0, 0));\n"
     "    int3 dst = (int3)fragColor.rgb >> 3;\n"
     "    int3 src = int3(t.x & 31, (t.x >> 5) & 31, (t.x >> 10) & 31);\n"
     "    if (params.x > 0.5 && fragColor.a > 127) discard;\n"
     "    int3 res = clamp(dst + src, 0, 31);\n"
     "    outColor = unsigned char4((res << 3) | (res >> 2), (t.x >> 15) * 255);\n"
     "}\n"},
    {"probe_discard_uniform", VITA_SHADER_FRAGMENT,
     "float4 main(float4 vColor : COLOR, uniform float4 params) : COLOR\n"
     "{\n"
     "    if (vColor.a < params.x) discard;\n"
     "    return vColor * params.y;\n"
     "}\n"},
};

int Vita_ShaderTest(void) {
    printf("[shader] probe start\n");
    for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); ++i) {
        const SceGxmProgram* program =
            Vita_ShaderGet(probes[i].name, probes[i].source, probes[i].profile);
        if (!program) {
            printf("[shader] PROBE %s: FAILED\n", probes[i].name);
            continue;
        }
        printf("[shader] PROBE %s: ok, %u bytes, native color %s, "
               "%u parameters\n",
               probes[i].name, (unsigned)sceGxmProgramGetSize(program),
               sceGxmProgramIsNativeColorUsed(program) ? "yes" : "no",
               (unsigned)sceGxmProgramGetParameterCount(program));
    }
    Vita_ShaderReleaseCompiler();
    printf("[shader] probe done\n");
    return 0;
}
