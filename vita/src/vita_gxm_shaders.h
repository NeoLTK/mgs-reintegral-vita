/* Cg sources of the GXM renderer (vita_render_gxm.c), compiled on the console
 * by vita_shader.c and cached as GXP. Editing a source recompiles it.
 *
 * Two paths: the fast path (below psx_f) for the common primitives, and
 * psx_f, the exact but slow per-pixel emulation kept for the rare ones the
 * texture unit cannot express (texture windows, pages wrapping around).
 *
 * psx_f emulates the PS1 GPU's per-pixel work, as psyz's software rasterizer
 * does (sdl3_software.c): texture page and CLUT fetches from the native VRAM
 * (raw 16-bit words), texture window, modulation, dithering,
 * semi-transparency and the mask bit. Blending reads the destination pixel
 * through __nativecolor (programmable blending, needs SceShaccCgExt at
 * compile time), so the PS1 formulas are applied exactly.
 *
 * The scaled framebuffer stores each 5-bit channel as (v << 3) | (v >> 2)
 * and the mask bit as alpha 0 or 255. */
#ifndef VITA_GXM_SHADERS_H
#define VITA_GXM_SHADERS_H

/* vertex: VRAM coordinates in, NDC out (the viewport maps the target) */
static const char psx_v_cg[] =
    "void main(float4 aPosUV, float4 aColor, float2 aExtra, float4 aTwin,\n"
    "    out float4 oPosition : POSITION,\n"
    "    out float4 vColor : TEXCOORD0,\n"
    "    out float4 vTex : TEXCOORD1,\n"
    "    out float4 vTwin : TEXCOORD2)\n"
    "{\n"
    "    oPosition = float4(aPosUV.x * (1.0 / 512.0) - 1.0,\n"
    "                       aPosUV.y * (1.0 / 256.0) - 1.0, 0.5, 1.0);\n"
    "    vColor = aColor;\n"
    "    vTex = float4(aPosUV.z, aPosUV.w, aExtra.x, aExtra.y);\n"
    "    vTwin = aTwin;\n"
    "}\n";

/* ===== perspective-correct textures (--texture-correction) =====
 *
 * The "_w" programs replace the others while the option is on. A model
 * polygon's vertices carry w, their camera-space depth (scaled by the
 * polygon's largest, which leaves the ratios unchanged), and the clip-space
 * position is multiplied by it: the rasterised position stays the same and
 * the GPU, which interpolates every varying in perspective, then corrects the
 * texture coordinates. Vertex colours stay affine as on the PS1 (and in
 * RE:INTEGRAL's modern renderer): the vertex program outputs colour * w with
 * w in vColor.a, and the textured fragment programs divide by it. Every
 * other primitive has w = 1, which leaves it as before. */
static const char psx_v_w_cg[] =
    "void main(float4 aPosUV, float4 aColor, float2 aExtra, float4 aTwin, float aW,\n"
    "    out float4 oPosition : POSITION,\n"
    "    out float4 vColor : TEXCOORD0,\n"
    "    out float4 vTex : TEXCOORD1,\n"
    "    out float4 vTwin : TEXCOORD2)\n"
    "{\n"
    "    oPosition = float4((aPosUV.x * (1.0 / 512.0) - 1.0) * aW,\n"
    "                       (aPosUV.y * (1.0 / 256.0) - 1.0) * aW, 0.5 * aW, aW);\n"
    "    vColor = float4(aColor.rgb * aW, aW);\n"
    "    vTex = float4(aPosUV.z, aPosUV.w, aExtra.x, aExtra.y);\n"
    "    vTwin = aTwin;\n"
    "}\n";

/* flags (vTex.w): bits 0-8 texture page, 0x400 semi-transparent, 0x800 raw
 * texture, 0x1000 dither, 0x2000 untextured, 0x4000 VRAM copy, 0x8000 fill */
/* VRAM words: the profile has no integer fetch, and a U16 texture comes back
 * through half precision (0x20BF read as 0x20C0). The same memory read as
 * ABGR1555 -- the PS1's own layout -- returns each 5-bit field exactly, and
 * the word is rebuilt from them. */
/* C8: the vertex colour in 0-255 (the "_w" variant divides out w) */
#define PSX_F_SOURCE(C8) \
    "int VramWord(sampler2D vram, int x, int y)\n" \
    "{\n" \
    "    float2 uv = (float2(x & 1023, y & 511) + 0.5) * float2(1.0 / 1024.0, 1.0 / 512.0);\n" \
    "    float4 t = tex2D<float4>(vram, uv);\n" \
    "    int4 c = int4(floor(t * float4(31.0, 31.0, 31.0, 1.0) + 0.5));\n" \
    "    return c.x | (c.y << 5) | (c.z << 10) | (c.w << 15);\n" \
    "}\n" \
    "int3 Min31(int3 v)\n" \
    "{\n" \
    "    return int3(v.x < 31 ? v.x : 31, v.y < 31 ? v.y : 31, v.z < 31 ? v.z : 31);\n" \
    "}\n" \
    "int3 Max0(int3 v)\n" \
    "{\n" \
    "    return int3(v.x > 0 ? v.x : 0, v.y > 0 ? v.y : 0, v.z > 0 ? v.z : 0);\n" \
    "}\n" \
    "int3 Min255(int3 v)\n" \
    "{\n" \
    "    return int3(v.x < 255 ? v.x : 255, v.y < 255 ? v.y : 255, v.z < 255 ? v.z : 255);\n" \
    "}\n" \
    "__nativecolor void main(\n" \
    "    float4 vColor : TEXCOORD0,\n" \
    "    float4 vTex : TEXCOORD1,\n" \
    "    float4 vTwin : TEXCOORD2,\n" \
    "    uniform sampler2D vram,\n" \
    "    uniform float4 uParams,\n" \
    "    uniform float4 uClip,\n" \
    "    __regformat unsigned char4 fragColor : FRAGCOLOR,\n" \
    "    out __regformat unsigned char4 outColor : COLOR0)\n" \
    "{\n" \
    "    float px = (float)__pixel_x();\n" \
    "    float py = (float)__pixel_y();\n" \
    "    if (px < uClip.x || py < uClip.y || px >= uClip.z || py >= uClip.w)\n" \
    "        discard;\n" \
    "    int flags = (int)floor(vTex.w + 0.5);\n" \
    "    int clut = (int)floor(vTex.z + 0.5);\n" \
    "    int tpage = flags & 511;\n" \
    "    int abr = (tpage >> 5) & 3;\n" \
    "    bool semi = (flags & 1024) != 0;\n" \
    "    bool raw = (flags & 2048) != 0;\n" \
    "    bool dither = (flags & 4096) != 0;\n" \
    "    bool untextured = (flags & 8192) != 0;\n" \
    "    bool copy = (flags & 16384) != 0;\n" \
    "    bool fill = (flags & 32768) != 0;\n" \
    "    int3 c8 = int3(floor(" C8 " + 0.5));\n" \
    "    if (fill) {\n" \
    "        int3 f5 = c8 >> 3;\n" \
    "        outColor = unsigned char4(int4((f5 << 3) | (f5 >> 2), 0));\n" \
    "        return;\n" \
    "    }\n" \
    "    if (uParams.y > 0.5 && fragColor.a >= 128)\n" \
    "        discard;\n" \
    "    int word = 0;\n" \
    "    if (copy) {\n" \
    "        if (uParams.w > 0.5) {\n" \
    "            float2 duv = (floor(vTex.xy) + 0.5) * float2(1.0 / 1024.0, 1.0 / 512.0);\n" \
    "            float4 dt = tex2D<float4>(vram, duv);\n" \
    "            outColor = unsigned char4(int4(floor(dt * float4(31.0, 31.0, 31.0, 1.0) + 0.5)));\n" \
    "            return;\n" \
    "        }\n" \
    "        word = VramWord(vram, (int)floor(vTex.x), (int)floor(vTex.y));\n" \
    "    } else if (!untextured) {\n" \
    "        int u = ((int)floor(vTex.x + 0.0009765625)) & 255;\n" \
    "        int v = ((int)floor(vTex.y + 0.0009765625)) & 255;\n" \
    "        u = (u & (int)floor(vTwin.x + 0.5)) | (int)floor(vTwin.z + 0.5);\n" \
    "        v = (v & (int)floor(vTwin.y + 0.5)) | (int)floor(vTwin.w + 0.5);\n" \
    "        int pagex = (tpage & 15) * 64;\n" \
    "        int pagey = ((tpage >> 4) & 1) * 256;\n" \
    "        int depth = (tpage >> 7) & 3;\n" \
    "        int clutx = (clut & 63) * 16;\n" \
    "        int cluty = (clut >> 6) & 511;\n" \
    "        if (depth == 0) {\n" \
    "            int halfword = VramWord(vram, pagex + (u >> 2), pagey + v);\n" \
    "            int index = (halfword >> ((u & 3) * 4)) & 15;\n" \
    "            word = VramWord(vram, clutx + index, cluty);\n" \
    "        } else if (depth == 1) {\n" \
    "            int halfword = VramWord(vram, pagex + (u >> 1), pagey + v);\n" \
    "            int index = (halfword >> ((u & 1) * 8)) & 255;\n" \
    "            word = VramWord(vram, clutx + index, cluty);\n" \
    "        } else {\n" \
    "            word = VramWord(vram, pagex + u, pagey + v);\n" \
    "        }\n" \
    "        if (word == 0)\n" \
    "            discard;\n" \
    "    }\n" \
    "    int3 tex5 = int3(word & 31, (word >> 5) & 31, (word >> 10) & 31);\n" \
    "    bool stp = (word & 32768) != 0;\n" \
    "    int d = 0;\n" \
    "    if (dither) {\n" \
    "        int dx = ((int)floor(px / uParams.z)) & 3;\n" \
    "        int dy = ((int)floor(py / uParams.z)) & 3;\n" \
    "        int4 line = dy == 0 ? int4(-4, 0, -3, 1) : dy == 1 ? int4(2, -2, 3, -1)\n" \
    "                  : dy == 2 ? int4(-3, 1, -4, 0) : int4(3, -1, 2, -2);\n" \
    "        d = dx == 0 ? line.x : dx == 1 ? line.y : dx == 2 ? line.z : line.w;\n" \
    "    }\n" \
    "    int3 c5;\n" \
    "    if (copy || (raw && !untextured)) {\n" \
    "        c5 = tex5;\n" \
    "    } else if (untextured) {\n" \
    "        c5 = Min31(Max0((c8 + d) >> 3));\n" \
    "    } else if (dither) {\n" \
    "        c5 = Min31(Max0((Min255((tex5 * c8) >> 4) + d) >> 3));\n" \
    "    } else {\n" \
    "        c5 = Min31((tex5 * c8) >> 7);\n" \
    "    }\n" \
    "    if (semi && !copy && (untextured || stp)) {\n" \
    "        int3 dst = int3(fragColor.rgb) >> 3;\n" \
    "        if (abr == 0)\n" \
    "            c5 = (dst + c5) >> 1;\n" \
    "        else if (abr == 1)\n" \
    "            c5 = Min31(dst + c5);\n" \
    "        else if (abr == 2)\n" \
    "            c5 = Max0(dst - c5);\n" \
    "        else\n" \
    "            c5 = Min31(dst + (c5 >> 2));\n" \
    "    }\n" \
    "    bool mask = uParams.x > 0.5 || (!untextured && stp);\n" \
    "    outColor = unsigned char4(int4((c5 << 3) | (c5 >> 2), mask ? 255 : 0));\n" \
    "}\n"
static const char psx_f_cg[] = PSX_F_SOURCE("vColor.rgb * 255.0");
static const char psx_f_w_cg[] = PSX_F_SOURCE("vColor.rgb * (255.0 / vColor.a)");

/* ===== fast path =====
 *
 * The common primitives skip the per-pixel PS1 emulation above: the texture
 * unit reads the VRAM directly through three views of the same memory -- P4
 * and P8 paletted textures (the PS1's 4- and 8-bit layouts, low nibble
 * first, with the CLUT converted into a GXM palette) and ABGR1555 for 15-bit
 * pages -- and the arithmetic is done in floating point, in 8-bit precision
 * (no dithering: the output keeps 24-bit colour). Clipping to the drawing
 * area is done on the CPU.
 *
 * Texel encoding, the same in all three views: alpha is the STP bit (0 or 1),
 * and a texel whose four channels are all 0 is the PS1's transparent 0x0000.
 *
 * Uniforms: uMode.x modulation scale (255/128: a vertex colour of 128 leaves
 * the texel unchanged), uMode.y mask bit written by every pixel (set-mask),
 * uMode.z the destination alpha above which pixels are kept (check-mask:
 * 0.5, otherwise 2.0); uBlend = destination and source factors of the
 * semi-transparency mode, or (0, 1) to keep the source. */
static const char fast_v_cg[] =
    "void main(float4 aPosUV, float4 aColor,\n"
    "    out float4 oPosition : POSITION,\n"
    "    out float4 vColor : TEXCOORD0,\n"
    "    out float2 vUV : TEXCOORD1)\n"
    "{\n"
    "    oPosition = float4(aPosUV.x * (1.0 / 512.0) - 1.0,\n"
    "                       aPosUV.y * (1.0 / 256.0) - 1.0, 0.5, 1.0);\n"
    "    vColor = aColor;\n"
    "    vUV = aPosUV.zw;\n"
    "}\n";

/* the same with w (see psx_v_w_cg) */
static const char fast_v_w_cg[] =
    "void main(float4 aPosUV, float4 aColor, float aW,\n"
    "    out float4 oPosition : POSITION,\n"
    "    out float4 vColor : TEXCOORD0,\n"
    "    out float2 vUV : TEXCOORD1)\n"
    "{\n"
    "    oPosition = float4((aPosUV.x * (1.0 / 512.0) - 1.0) * aW,\n"
    "                       (aPosUV.y * (1.0 / 256.0) - 1.0) * aW, 0.5 * aW, aW);\n"
    "    vColor = float4(aColor.rgb * aW, aW);\n"
    "    vUV = aPosUV.zw;\n"
    "}\n";

/* MOD, in the textured programs below: the modulation colour, vertex colour
 * times uMode.x; the "_w" variants divide out w (see psx_v_w_cg) */
#define MOD_AFFINE "vColor.rgb * uMode.x"
#define MOD_W "vColor.rgb * (uMode.x / vColor.a)"

/* textured, opaque, no mask test. Transparent texel: the PS1's 0x0000, i.e.
 * no STP bit and every 5-bit channel 0 -- below 8/255 in 8 bits, which also
 * covers texels sampled from fb itself (24-bit colour). */
#define TEX_F_SOURCE(MOD) \
    "float4 main(float4 vColor : TEXCOORD0, float2 vUV : TEXCOORD1,\n" \
    "    uniform sampler2D tex, uniform float4 uMode) : COLOR\n" \
    "{\n" \
    "    float4 t = tex2D(tex, vUV);\n" \
    "    if (t.a < 0.5 && max(max(t.r, t.g), t.b) < (7.5 / 255.0))\n" \
    "        discard;\n" \
    "    return float4(min(t.rgb * " MOD ", 1.0), max(t.a, uMode.y));\n" \
    "}\n"
static const char tex_f_cg[] = TEX_F_SOURCE(MOD_AFFINE);
static const char tex_f_w_cg[] = TEX_F_SOURCE(MOD_W);

/* textured and opaque: for paletted textures whose CLUT holds no 0x0000
 * word, no texel can be transparent; without discard the GPU removes hidden
 * fragments before shading them */
#define TEX_OPAQUE_F_SOURCE(MOD) \
    "float4 main(float4 vColor : TEXCOORD0, float2 vUV : TEXCOORD1,\n" \
    "    uniform sampler2D tex, uniform float4 uMode) : COLOR\n" \
    "{\n" \
    "    float4 t = tex2D(tex, vUV);\n" \
    "    return float4(min(t.rgb * " MOD ", 1.0), max(t.a, uMode.y));\n" \
    "}\n"
static const char tex_opaque_f_cg[] = TEX_OPAQUE_F_SOURCE(MOD_AFFINE);
static const char tex_opaque_f_w_cg[] = TEX_OPAQUE_F_SOURCE(MOD_W);

/* textured, semi-transparent and/or mask test: programmable blending, the
 * blend applying to STP texels only. A transparent texel or a masked pixel
 * writes back the colour already there, which leaves what a discard would,
 * without making the primitive punch-through (measured neutral to slightly
 * faster with "abtest 7" on 2026-12-10; the same trick on opaque textured
 * primitives made them slower: translucent costs more than punch-through) */
#define TEX_NATIVE_F_SOURCE(MOD) \
    "__nativecolor void main(float4 vColor : TEXCOORD0, float2 vUV : TEXCOORD1,\n" \
    "    uniform sampler2D tex, uniform float4 uMode, uniform float4 uBlend,\n" \
    "    __regformat unsigned char4 fragColor : FRAGCOLOR,\n" \
    "    out __regformat unsigned char4 outColor : COLOR0)\n" \
    "{\n" \
    "    float4 t = tex2D(tex, vUV);\n" \
    "    float4 dst = float4(fragColor) * (1.0 / 255.0);\n" \
    "    float3 c = min(t.rgb * " MOD ", 1.0);\n" \
    "    if (t.a > 0.5)\n" \
    "        c = saturate(dst.rgb * uBlend.x + c * uBlend.y);\n" \
    "    float4 o = float4(c, max(t.a, uMode.y));\n" \
    "    if ((t.a < 0.5 && max(max(t.r, t.g), t.b) < (7.5 / 255.0)) || dst.a > uMode.z)\n" \
    "        outColor = fragColor;\n" \
    "    else\n" \
    "        outColor = unsigned char4(int4(floor(o * 255.0 + 0.5)));\n" \
    "}\n"
static const char tex_native_f_cg[] = TEX_NATIVE_F_SOURCE(MOD_AFFINE);
static const char tex_native_f_w_cg[] = TEX_NATIVE_F_SOURCE(MOD_W);

/* the same for a polygon whose texels are the pixels it covers (the stealth
 * camouflage in 16:9, see fb_self): the texel is the pixel already there,
 * read from the tile being drawn rather than from fb in memory. A pixel is
 * drawn once: the alpha written is 64, or 192 with the mask bit (the mask
 * bit stays alpha's top bit for every reader), and a pixel that has one of
 * them is left as it is, as when every polygon sampled the frame from
 * before the camouflage; otherwise the overlapping parts (the far side of
 * the body, the limbs) tinted each other into big bright facets. Opaque
 * draws write alpha 0 or 255, which ends the mark. */
static const char tex_fbself_f_cg[] =
    "__nativecolor void main(float4 vColor : TEXCOORD0, float2 vUV : TEXCOORD1,\n"
    "    uniform float4 uMode, uniform float4 uBlend,\n"
    "    __regformat unsigned char4 fragColor : FRAGCOLOR,\n"
    "    out __regformat unsigned char4 outColor : COLOR0)\n"
    "{\n"
    "    float4 px = float4(fragColor);\n"
    "    float4 dst = px * (1.0 / 255.0);\n"
    "    float3 c = min(dst.rgb * " MOD_AFFINE ", 1.0);\n"
    "    if (dst.a > 0.5)\n"
    "        c = saturate(dst.rgb * uBlend.x + c * uBlend.y);\n"
    "    float4 o = float4(c * 255.0, max(dst.a, uMode.y) > 0.5 ? 192.0 : 64.0);\n"
    "    if (abs(px.a - 64.0) < 0.5 || abs(px.a - 192.0) < 0.5 ||\n"
    "        (dst.a < 0.5 && max(max(dst.r, dst.g), dst.b) < (7.5 / 255.0)) || dst.a > uMode.z)\n"
    "        outColor = fragColor;\n"
    "    else\n"
    "        outColor = unsigned char4(int4(floor(o + 0.5)));\n"
    "}\n";

/* textured and semi-transparent with a palette whose every entry is 0x0000
 * or has the STP bit (smoke, blasts, splashes): every texel blends, so the
 * GPU's fixed-function blending does the PS1 mode, one program per mode
 * (BlendInfoOf), much shorter than the programmable blending above. A
 * transparent texel (alpha 0) adds nothing. uBlend.y: the mode's source
 * factor (premultiplied here), uBlend.z: the alpha written, which sets the
 * mask bit as the STP texel does and, for B/2+F/2, is the destination's
 * factor (1 - 128/255). */
#define TEX_BLEND_F_SOURCE(MOD) \
    "float4 main(float4 vColor : TEXCOORD0, float2 vUV : TEXCOORD1,\n" \
    "    uniform sampler2D tex, uniform float4 uMode, uniform float4 uBlend) : COLOR\n" \
    "{\n" \
    "    float4 t = tex2D(tex, vUV);\n" \
    "    return float4(min(t.rgb * " MOD ", 1.0) * (t.a * uBlend.y), t.a * uBlend.z);\n" \
    "}\n"
static const char tex_blend_f_cg[] = TEX_BLEND_F_SOURCE(MOD_AFFINE);
static const char tex_blend_f_w_cg[] = TEX_BLEND_F_SOURCE(MOD_W);

/* the same for B+F, B-F and B+F/4 with the PS1's arithmetic: the texel's
 * 5-bit channels times the colour, truncated to 5 bits (at most 31), then the
 * quarter of B+F/4 truncated too (uBlend.y), as the PS1 writes each primitive
 * into its 15-bit frame buffer. The 8-bit frame buffer otherwise keeps what
 * the PS1 drops: the dim texels of an explosion's many overlapping layers
 * added up into white rectangles. 1/256 covers the rounding of the colour
 * (its products are multiples of 1/128). */
#define TEX_QBLEND_F_SOURCE(MOD) \
    "float4 main(float4 vColor : TEXCOORD0, float2 vUV : TEXCOORD1,\n" \
    "    uniform sampler2D tex, uniform float4 uMode, uniform float4 uBlend) : COLOR\n" \
    "{\n" \
    "    float4 t = tex2D(tex, vUV);\n" \
    "    float3 f = min(floor(floor(t.rgb * 31.0 + 0.5) * " MOD " + (1.0 / 256.0)), 31.0);\n" \
    "    return float4(floor(f * uBlend.y) * (1.0 / 31.0), t.a * uBlend.z);\n" \
    "}\n"
static const char tex_qblend_f_cg[] = TEX_QBLEND_F_SOURCE(MOD_AFFINE);
static const char tex_qblend_f_w_cg[] = TEX_QBLEND_F_SOURCE(MOD_W);

/* untextured (flat or gouraud), opaque, no mask test; also VRAM fills */
static const char flat_f_cg[] =
    "float4 main(float4 vColor : TEXCOORD0, uniform float4 uMode) : COLOR\n"
    "{\n"
    "    return float4(vColor.rgb, uMode.y);\n"
    "}\n";

/* untextured, semi-transparent and/or mask test (masked: written back) */
static const char flat_native_f_cg[] =
    "__nativecolor void main(float4 vColor : TEXCOORD0,\n"
    "    uniform float4 uMode, uniform float4 uBlend,\n"
    "    __regformat unsigned char4 fragColor : FRAGCOLOR,\n"
    "    out __regformat unsigned char4 outColor : COLOR0)\n"
    "{\n"
    "    float4 dst = float4(fragColor) * (1.0 / 255.0);\n"
    "    float3 c = saturate(dst.rgb * uBlend.x + vColor.rgb * uBlend.y);\n"
    "    float4 o = float4(c, uMode.y);\n"
    "    if (dst.a > uMode.z)\n"
    "        outColor = fragColor;\n"
    "    else\n"
    "        outColor = unsigned char4(int4(floor(o * 255.0 + 0.5)));\n"
    "}\n";

/* VRAM -> fb copy of CPU transfers: the 15-bit view as is, mask included */
static const char copy_f_cg[] =
    "float4 main(float2 vUV : TEXCOORD1, uniform sampler2D tex) : COLOR\n"
    "{\n"
    "    return tex2D(tex, vUV);\n"
    "}\n";

/* presentation: a textured quad, positions already in NDC */
static const char present_v_cg[] =
    "void main(float4 aPosUV,\n"
    "    out float4 oPosition : POSITION,\n"
    "    out float2 vUV : TEXCOORD0)\n"
    "{\n"
    "    oPosition = float4(aPosUV.xy, 0.5, 1.0);\n"
    "    vUV = aPosUV.zw;\n"
    "}\n";

static const char present_f_cg[] =
    "float4 main(float2 vUV : TEXCOORD0, uniform sampler2D tex) : COLOR\n"
    "{\n"
    "    return float4(tex2D(tex, vUV).rgb, 1.0);\n"
    "}\n";

static const char clear_f_cg[] =
    "float4 main(uniform float4 uColor) : COLOR\n"
    "{\n"
    "    return uColor;\n"
    "}\n";

#endif
