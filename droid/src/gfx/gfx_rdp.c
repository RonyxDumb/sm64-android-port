/*
 * DroidNew renderer: a high level emulation of the RSP (F3DEX2 microcode) and
 * the RDP, drawing with OpenGL ES 3.0.
 *
 *  - vertices are transformed and lit on the CPU (like the RSP did) and sent
 *    to the GPU in clip space, so the GPU does clipping and perspective
 *  - the colour combiner is compiled into GLSL programs on demand
 *  - textures are decoded from the N64 formats once and cached
 *  - the game image is rendered into an off-screen target (render scale,
 *    MSAA) and then scaled to the screen, where the touch UI is drawn on top
 */
#include <ultra64.h>
#include <PR/gbi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "droid/platform.h"
#include "droid/runtime.h"
#include "gfx_gl.h"

void guMtxL2F(float mf[4][4], Mtx *m);

#define MAX_VERTICES 64
#define MAX_BATCH_VERTS 3072
#define MAT_STACK 32
#define MAX_LIGHTS 8
#define FLOATS_PER_VERT 13

int gScreenWidth = 1280, gScreenHeight = 720;

/* ------------------------------------------------------------------ state */

struct RVertex {
    float x, y, z, w;
    float r, g, b, a;
    float s, t; /* texture coordinates in texels (before tile offset) */
    float fog;
};

struct Tile {
    uint8_t fmt, siz, cms, cmt, masks, maskt, shifts, shiftt, palette;
    uint16_t line, tmem;
    uint16_t uls, ult, lrs, lrt; /* 10.2 */
};

struct TmemLoad {
    const uint8_t *addr;
    uint32_t stride; /* bytes per row in RAM; 0 for block loads (use tile line) */
    uint8_t loadSiz;
};

static struct {
    float modelview[MAT_STACK][4][4];
    int mvDepth;
    float projection[4][4];
    float mvp[4][4];
    bool mvpDirty;

    struct RVertex verts[MAX_VERTICES];

    uint32_t geometryMode;
    uint32_t otherModeL, otherModeH;
    uint32_t combineW0, combineW1;

    int numLights;
    float lightColor[MAX_LIGHTS + 1][3];
    float lightDir[MAX_LIGHTS + 1][3]; /* eye space */
    float lookAt[2][3];
    float lightModel[MAX_LIGHTS + 1][3]; /* model space, recomputed lazily */
    float lookAtModel[2][3];
    bool lightsDirty;

    float fogMul, fogOff;

    float texScaleS, texScaleT;
    int texTile;
    bool texOn;

    struct Tile tiles[8];
    struct TmemLoad tmem[512];
    const uint8_t *tlut;

    const uint8_t *timgAddr;
    uint8_t timgFmt, timgSiz;
    uint16_t timgWidth;

    const void *colorImage, *depthImage;

    float prim[4], env[4], fogColor[4], blend[4];
    float primLodFrac;
    uint32_t fillColor;

    /* viewport in logical 320x240 space */
    float vpX, vpY, vpW, vpH;
    float scX0, scY0, scX1, scY1;

    uint32_t rdpHalf1, rdpHalf2;
} R;

static struct GfxStats sStats;

/* ------------------------------------------------------------ output setup */

static int sFbW, sFbH;           /* render target size */
static GLuint sFbo, sFboColor, sFboDepth;
static GLuint sResolveFbo, sResolveColor;
static int sFboSamples;
static float sXScale = 1.0f;     /* widescreen projection correction */

static void fbo_destroy(void) {
    if (sFbo) glDeleteFramebuffers(1, &sFbo);
    if (sFboColor) glDeleteRenderbuffers(1, &sFboColor);
    if (sFboDepth) glDeleteRenderbuffers(1, &sFboDepth);
    if (sResolveFbo) glDeleteFramebuffers(1, &sResolveFbo);
    if (sResolveColor) glDeleteRenderbuffers(1, &sResolveColor);
    sFbo = sFboColor = sFboDepth = sResolveFbo = sResolveColor = 0;
}

static void fbo_ensure(void) {
    int scale = gDroidSettings.renderScale;
    int samples = gDroidSettings.msaa;
    int w, h;
    GLint maxSamples = 0;

    platform_get_drawable_size(&gScreenWidth, &gScreenHeight);
    if (platform_power_save() && gDroidSettings.batterySaver && scale > 75) {
        scale = 75;
    }
    w = gScreenWidth * scale / 100;
    h = gScreenHeight * scale / 100;
    if (w < 320) w = 320;
    if (h < 240) h = 240;
    glGetIntegerv(GL_MAX_SAMPLES, &maxSamples);
    if (samples > maxSamples) {
        samples = maxSamples;
    }
    if (w == sFbW && h == sFbH && samples == sFboSamples && sFbo != 0) {
        return;
    }
    fbo_destroy();
    sFbW = w;
    sFbH = h;
    sFboSamples = samples;

    glGenFramebuffers(1, &sFbo);
    glGenRenderbuffers(1, &sFboColor);
    glGenRenderbuffers(1, &sFboDepth);
    glBindRenderbuffer(GL_RENDERBUFFER, sFboColor);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, sFboDepth);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH_COMPONENT24, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, sFbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, sFboColor);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, sFboDepth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        platform_log("gfx: framebuffer incomplete (%dx%d, %d samples)", w, h, samples);
    }
    if (samples > 0) {
        glGenFramebuffers(1, &sResolveFbo);
        glGenRenderbuffers(1, &sResolveColor);
        glBindRenderbuffer(GL_RENDERBUFFER, sResolveColor);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
        glBindFramebuffer(GL_FRAMEBUFFER, sResolveFbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, sResolveColor);
    }
    platform_log("gfx: render target %dx%d, MSAA x%d", w, h, samples);
}

/* logical (320x240) -> render target pixels */
static float map_x_center(float x) {
    float s = sFbH / 240.0f;
    if (gDroidSettings.aspect == ASPECT_4_3 || sFbW < sFbH * 4 / 3) {
        s = sFbW / 320.0f < s ? sFbW / 320.0f : s;
    }
    return sFbW * 0.5f + (x - 160.0f) * s;
}

static float map_y(float y) {
    float s = sFbH / 240.0f;
    if (gDroidSettings.aspect == ASPECT_4_3 || sFbW < sFbH * 4 / 3) {
        float sx = sFbW / 320.0f;
        if (sx < s) {
            return sFbH * 0.5f + (y - 120.0f) * sx;
        }
    }
    return y * s;
}

static bool wide_mode(void) {
    return gDroidSettings.aspect != ASPECT_4_3 && sFbW > sFbH * 4 / 3;
}

/* Horizontal mapping honouring "full width" spans in widescreen. */
static void map_span_x(float x0, float x1, float *o0, float *o1) {
    if (wide_mode() && x0 <= 0.5f && x1 >= 319.5f) {
        *o0 = 0;
        *o1 = (float) sFbW;
    } else {
        *o0 = map_x_center(x0);
        *o1 = map_x_center(x1);
    }
}

/* ---------------------------------------------------------------- shaders */

struct ShaderKey {
    uint32_t cc0, cc1;
    uint32_t flags;
};

#define SH_2CYCLE    (1u << 0)
#define SH_FOG       (1u << 1)
#define SH_ALPHA_TEST_HALF (1u << 2) /* texture edge / alpha coverage */
#define SH_ALPHA_COMPARE   (1u << 3) /* G_AC_THRESHOLD against blend alpha */
#define SH_FILTER_3PT      (1u << 4)
#define SH_USE_TEX0  (1u << 5)
#define SH_USE_TEX1  (1u << 6)
#define SH_TEXRECT   (1u << 7)

struct Shader {
    struct ShaderKey key;
    GLuint prog;
    GLint uPrim, uEnv, uFogColor, uBlend, uLod, uTex0, uTex1, uTexSize0, uTexSize1;
};

#define MAX_SHADERS 256
static struct Shader sShaders[MAX_SHADERS];
static int sNumShaders;

static const char *kVertexShader =
    "#version 300 es\n"
    "layout(location=0) in vec4 aPos;\n"
    "layout(location=1) in vec4 aShade;\n"
    "layout(location=2) in vec4 aUV;\n"
    "layout(location=3) in float aFog;\n"
    "out vec4 vShade;\n"
    "out vec4 vUV;\n"
    "out float vFog;\n"
    "void main() {\n"
    "  vShade = aShade;\n"
    "  vUV = aUV;\n"
    "  vFog = aFog;\n"
    "  gl_Position = aPos;\n"
    "}\n";

static const char *cc_color_input(int v, int which, char *buf) {
    /* which: 0=A 1=B 2=C 3=D */
    switch (which) {
        case 0:
            switch (v) {
                case 0: return "cmb.rgb";
                case 1: return "t0.rgb";
                case 2: return "t1.rgb";
                case 3: return "uPrim.rgb";
                case 4: return "vShade.rgb";
                case 5: return "uEnv.rgb";
                case 6: return "vec3(1.0)";
                case 7: return "vec3(0.5)"; /* noise */
                default: return "vec3(0.0)";
            }
        case 1:
            switch (v) {
                case 0: return "cmb.rgb";
                case 1: return "t0.rgb";
                case 2: return "t1.rgb";
                case 3: return "uPrim.rgb";
                case 4: return "vShade.rgb";
                case 5: return "uEnv.rgb";
                default: return "vec3(0.0)";
            }
        case 2:
            switch (v) {
                case 0: return "cmb.rgb";
                case 1: return "t0.rgb";
                case 2: return "t1.rgb";
                case 3: return "uPrim.rgb";
                case 4: return "vShade.rgb";
                case 5: return "uEnv.rgb";
                case 7: return "vec3(cmb.a)";
                case 8: return "vec3(t0.a)";
                case 9: return "vec3(t1.a)";
                case 10: return "vec3(uPrim.a)";
                case 11: return "vec3(vShade.a)";
                case 12: return "vec3(uEnv.a)";
                case 13: return "vec3(uLod)";
                case 14: return "vec3(uLod)";
                default: return "vec3(0.0)";
            }
        default:
            switch (v) {
                case 0: return "cmb.rgb";
                case 1: return "t0.rgb";
                case 2: return "t1.rgb";
                case 3: return "uPrim.rgb";
                case 4: return "vShade.rgb";
                case 5: return "uEnv.rgb";
                case 6: return "vec3(1.0)";
                default: return "vec3(0.0)";
            }
    }
    (void) buf;
}

static const char *cc_alpha_input(int v, int which) {
    if (which == 2) {
        switch (v) {
            case 0: return "uLod";
            case 1: return "t0.a";
            case 2: return "t1.a";
            case 3: return "uPrim.a";
            case 4: return "vShade.a";
            case 5: return "uEnv.a";
            case 6: return "uLod";
            default: return "0.0";
        }
    }
    switch (v) {
        case 0: return "cmb.a";
        case 1: return "t0.a";
        case 2: return "t1.a";
        case 3: return "uPrim.a";
        case 4: return "vShade.a";
        case 5: return "uEnv.a";
        case 6: return "1.0";
        default: return "0.0";
    }
}

struct CCycle {
    int a, b, c, d;
    int aa, ab, ac, ad;
};

static void decode_combine(uint32_t w0, uint32_t w1, struct CCycle cyc[2]) {
    cyc[0].a = (w0 >> 20) & 0xF;
    cyc[0].c = (w0 >> 15) & 0x1F;
    cyc[0].aa = (w0 >> 12) & 0x7;
    cyc[0].ac = (w0 >> 9) & 0x7;
    cyc[1].a = (w0 >> 5) & 0xF;
    cyc[1].c = (w0 >> 0) & 0x1F;
    cyc[0].b = (w1 >> 28) & 0xF;
    cyc[1].b = (w1 >> 24) & 0xF;
    cyc[1].aa = (w1 >> 21) & 0x7;
    cyc[1].ac = (w1 >> 18) & 0x7;
    cyc[0].d = (w1 >> 15) & 0x7;
    cyc[0].ab = (w1 >> 12) & 0x7;
    cyc[0].ad = (w1 >> 9) & 0x7;
    cyc[1].d = (w1 >> 6) & 0x7;
    cyc[1].ab = (w1 >> 3) & 0x7;
    cyc[1].ad = (w1 >> 0) & 0x7;
}

static bool cycle_uses(const struct CCycle *c, int input) {
    return c->a == input || c->b == input || c->c == input || c->d == input || c->aa == input
           || c->ab == input || c->ac == input || c->ad == input
           || (input == 1 && c->c == 8) || (input == 2 && c->c == 9);
}

static void append(char **p, const char *s) {
    size_t n = strlen(s);
    memcpy(*p, s, n);
    *p += n;
    **p = '\0';
}

static struct Shader *shader_get(const struct ShaderKey *key) {
    struct CCycle cyc[2];
    char fs[8192], *p = fs, line[512];
    int ncyc, i;
    struct Shader *sh;

    for (i = 0; i < sNumShaders; i++) {
        if (memcmp(&sShaders[i].key, key, sizeof(*key)) == 0) {
            return &sShaders[i];
        }
    }
    if (sNumShaders == MAX_SHADERS) {
        /* extremely unlikely; recycle the oldest */
        glDeleteProgram(sShaders[0].prog);
        memmove(&sShaders[0], &sShaders[1], sizeof(sShaders[0]) * (MAX_SHADERS - 1));
        sNumShaders--;
    }

    decode_combine(key->cc0, key->cc1, cyc);
    ncyc = (key->flags & SH_2CYCLE) ? 2 : 1;

    append(&p, "#version 300 es\nprecision mediump float;\n"
               "in vec4 vShade;\nin vec4 vUV;\nin float vFog;\n"
               "uniform vec4 uPrim, uEnv, uFogColor, uBlend;\nuniform float uLod;\n"
               "uniform sampler2D uTex0, uTex1;\nuniform vec2 uTexSize0, uTexSize1;\n"
               "out vec4 fragColor;\n");
    if (key->flags & SH_FILTER_3PT) {
        append(&p, "vec4 sample3pt(sampler2D tex, vec2 uv, vec2 size) {\n"
                   "  vec2 c = uv * size - 0.5;\n"
                   "  vec2 f = fract(c);\n"
                   "  vec2 base = (floor(c) + 0.5) / size;\n"
                   "  vec2 px = 1.0 / size;\n"
                   "  vec4 a = texture(tex, base);\n"
                   "  vec4 b = texture(tex, base + vec2(px.x, 0.0));\n"
                   "  vec4 d = texture(tex, base + vec2(0.0, px.y));\n"
                   "  vec4 e = texture(tex, base + px);\n"
                   "  if (f.x + f.y < 1.0) return a + f.x * (b - a) + f.y * (d - a);\n"
                   "  return e + (1.0 - f.x) * (d - e) + (1.0 - f.y) * (b - e);\n"
                   "}\n");
    }
    append(&p, "void main() {\n");
    if (key->flags & SH_USE_TEX0) {
        append(&p, (key->flags & SH_FILTER_3PT) ? "  vec4 t0 = sample3pt(uTex0, vUV.xy, uTexSize0);\n"
                                                : "  vec4 t0 = texture(uTex0, vUV.xy);\n");
    } else {
        append(&p, "  vec4 t0 = vec4(1.0);\n");
    }
    if (key->flags & SH_USE_TEX1) {
        append(&p, (key->flags & SH_FILTER_3PT) ? "  vec4 t1 = sample3pt(uTex1, vUV.zw, uTexSize1);\n"
                                                : "  vec4 t1 = texture(uTex1, vUV.zw);\n");
    } else {
        append(&p, "  vec4 t1 = t0;\n");
    }
    append(&p, "  vec4 cmb = vec4(0.0);\n");
    for (i = 0; i < ncyc; i++) {
        const struct CCycle *c = &cyc[i];
        snprintf(line, sizeof(line), "  cmb.rgb = (%s - %s) * %s + %s;\n", cc_color_input(c->a, 0, NULL),
                 cc_color_input(c->b, 1, NULL), cc_color_input(c->c, 2, NULL), cc_color_input(c->d, 3, NULL));
        /* alpha must use the previous cmb, compute into temp */
        append(&p, "  {\n    vec4 prev = cmb;\n");
        snprintf(line, sizeof(line), "    vec3 rgb = (%s - %s) * %s + %s;\n",
                 cc_color_input(c->a, 0, NULL), cc_color_input(c->b, 1, NULL), cc_color_input(c->c, 2, NULL),
                 cc_color_input(c->d, 3, NULL));
        append(&p, line);
        snprintf(line, sizeof(line), "    float al = (%s - %s) * %s + %s;\n", cc_alpha_input(c->aa, 0),
                 cc_alpha_input(c->ab, 1), cc_alpha_input(c->ac, 2), cc_alpha_input(c->ad, 3));
        append(&p, line);
        append(&p, "    cmb = vec4(rgb, al);\n  }\n");
    }
    append(&p, "  cmb = clamp(cmb, 0.0, 1.0);\n");
    if (key->flags & SH_ALPHA_TEST_HALF) {
        append(&p, "  if (cmb.a < 0.5) discard;\n");
    }
    if (key->flags & SH_ALPHA_COMPARE) {
        append(&p, "  if (cmb.a <= uBlend.a) discard;\n");
    }
    if (key->flags & SH_FOG) {
        append(&p, "  cmb.rgb = mix(cmb.rgb, uFogColor.rgb, vFog);\n");
    }
    append(&p, "  fragColor = cmb;\n}\n");

    sh = &sShaders[sNumShaders];
    sh->key = *key;
    sh->prog = gl_compile_program(kVertexShader, fs);
    if (sh->prog == 0) {
        platform_log("gfx: shader failed for combine %08x %08x flags %x", key->cc0, key->cc1, key->flags);
    }
    sh->uPrim = glGetUniformLocation(sh->prog, "uPrim");
    sh->uEnv = glGetUniformLocation(sh->prog, "uEnv");
    sh->uFogColor = glGetUniformLocation(sh->prog, "uFogColor");
    sh->uBlend = glGetUniformLocation(sh->prog, "uBlend");
    sh->uLod = glGetUniformLocation(sh->prog, "uLod");
    sh->uTex0 = glGetUniformLocation(sh->prog, "uTex0");
    sh->uTex1 = glGetUniformLocation(sh->prog, "uTex1");
    sh->uTexSize0 = glGetUniformLocation(sh->prog, "uTexSize0");
    sh->uTexSize1 = glGetUniformLocation(sh->prog, "uTexSize1");
    glUseProgram(sh->prog);
    glUniform1i(sh->uTex0, 0);
    glUniform1i(sh->uTex1, 1);
    sNumShaders++;
    return sh;
}

GLuint gl_compile_program(const char *vs, const char *fs) {
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER), prog;
    GLint ok;
    char log[1024];
    glShaderSource(v, 1, &vs, NULL);
    glCompileShader(v);
    glGetShaderiv(v, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glGetShaderInfoLog(v, sizeof(log), NULL, log);
        platform_log("vertex shader: %s", log);
    }
    glShaderSource(f, 1, &fs, NULL);
    glCompileShader(f);
    glGetShaderiv(f, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glGetShaderInfoLog(f, sizeof(log), NULL, log);
        platform_log("fragment shader: %s\n%s", log, fs);
    }
    prog = glCreateProgram();
    glAttachShader(prog, v);
    glAttachShader(prog, f);
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    glDeleteShader(v);
    glDeleteShader(f);
    if (!ok) {
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        platform_log("link: %s", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

/* --------------------------------------------------------------- textures */

struct TexEntry {
    const uint8_t *addr;
    const uint8_t *tlut;
    uint32_t stride;
    uint16_t w, h;
    uint8_t fmt, siz, palette, tlutType;
    GLuint id;
    uint8_t wrapS, wrapT, filter; /* last applied sampler state */
};

#define TEX_CACHE_SIZE 8192
static struct TexEntry sTexCache[TEX_CACHE_SIZE];
static int sTexCount;

static uint32_t tex_hash(const struct TexEntry *e) {
    uintptr_t h = (uintptr_t) e->addr * 2654435761u;
    h ^= (uintptr_t) e->tlut * 40503u;
    h ^= ((uint32_t) e->w << 20) ^ ((uint32_t) e->h << 8) ^ ((uint32_t) e->fmt << 4) ^ e->siz ^ (e->stride << 3)
         ^ ((uint32_t) e->palette << 28);
    return (uint32_t) (h ^ (h >> 16)) & (TEX_CACHE_SIZE - 1);
}

static inline uint8_t c5to8(uint32_t v) {
    return (uint8_t) ((v << 3) | (v >> 2));
}

static void tlut_color(const uint8_t *tlut, int idx, int type, uint8_t *out) {
    uint16_t c = (uint16_t) (tlut[idx * 2] << 8 | tlut[idx * 2 + 1]);
    if (type == 3) { /* IA16 */
        out[0] = out[1] = out[2] = c >> 8;
        out[3] = c & 0xFF;
    } else {
        out[0] = c5to8((c >> 11) & 0x1F);
        out[1] = c5to8((c >> 6) & 0x1F);
        out[2] = c5to8((c >> 1) & 0x1F);
        out[3] = (c & 1) ? 255 : 0;
    }
}

static void decode_texture(const struct TexEntry *e, uint8_t *out) {
    int x, y;
    const uint8_t *src = e->addr;
    for (y = 0; y < e->h; y++) {
        const uint8_t *row = src + (size_t) y * e->stride;
        uint8_t *o = out + (size_t) y * e->w * 4;
        for (x = 0; x < e->w; x++, o += 4) {
            switch (e->fmt) {
                case G_IM_FMT_RGBA:
                    if (e->siz == G_IM_SIZ_32b) {
                        o[0] = row[x * 4]; o[1] = row[x * 4 + 1]; o[2] = row[x * 4 + 2]; o[3] = row[x * 4 + 3];
                    } else {
                        uint16_t c = (uint16_t) (row[x * 2] << 8 | row[x * 2 + 1]);
                        o[0] = c5to8((c >> 11) & 0x1F);
                        o[1] = c5to8((c >> 6) & 0x1F);
                        o[2] = c5to8((c >> 1) & 0x1F);
                        o[3] = (c & 1) ? 255 : 0;
                    }
                    break;
                case G_IM_FMT_IA:
                    if (e->siz == G_IM_SIZ_4b) {
                        uint8_t v = (x & 1) ? (row[x / 2] & 0xF) : (row[x / 2] >> 4);
                        uint8_t i = (uint8_t) (((v >> 1) * 255) / 7);
                        o[0] = o[1] = o[2] = i;
                        o[3] = (v & 1) ? 255 : 0;
                    } else if (e->siz == G_IM_SIZ_8b) {
                        uint8_t v = row[x];
                        o[0] = o[1] = o[2] = (uint8_t) ((v >> 4) * 17);
                        o[3] = (uint8_t) ((v & 0xF) * 17);
                    } else {
                        o[0] = o[1] = o[2] = row[x * 2];
                        o[3] = row[x * 2 + 1];
                    }
                    break;
                case G_IM_FMT_I:
                    if (e->siz == G_IM_SIZ_4b) {
                        uint8_t v = (x & 1) ? (row[x / 2] & 0xF) : (row[x / 2] >> 4);
                        o[0] = o[1] = o[2] = o[3] = (uint8_t) (v * 17);
                    } else {
                        o[0] = o[1] = o[2] = o[3] = row[x];
                    }
                    break;
                case G_IM_FMT_CI:
                    if (e->tlut == NULL) {
                        o[0] = o[1] = o[2] = o[3] = 255;
                    } else if (e->siz == G_IM_SIZ_4b) {
                        uint8_t v = (x & 1) ? (row[x / 2] & 0xF) : (row[x / 2] >> 4);
                        tlut_color(e->tlut, e->palette * 16 + v, e->tlutType, o);
                    } else {
                        tlut_color(e->tlut, row[x], e->tlutType, o);
                    }
                    break;
                default:
                    o[0] = 255; o[1] = 0; o[2] = 255; o[3] = 255;
                    break;
            }
        }
    }
}

static struct TexEntry *texture_get(int tileIdx) {
    const struct Tile *t = &R.tiles[tileIdx];
    const struct TmemLoad *ld = &R.tmem[t->tmem & 511];
    struct TexEntry key;
    uint32_t h, i;
    uint8_t *pixels;
    int bpp2; /* bits per texel */

    memset(&key, 0, sizeof(key));
    if (ld->addr == NULL) {
        return NULL;
    }
    key.w = (uint16_t) (((t->lrs - t->uls) >> 2) + 1);
    key.h = (uint16_t) (((t->lrt - t->ult) >> 2) + 1);
    if (key.w == 0 || key.w > 1024 || key.h == 0 || key.h > 1024) {
        return NULL;
    }
    key.addr = ld->addr;
    key.fmt = t->fmt;
    key.siz = t->siz;
    bpp2 = 4 << t->siz;
    if (ld->stride != 0) {
        key.stride = ld->stride;
    } else if (t->siz == G_IM_SIZ_32b) {
        key.stride = key.w * 4u;
    } else {
        key.stride = t->line ? t->line * 8u : (uint32_t) ((key.w * bpp2 + 7) / 8);
    }
    if (t->fmt == G_IM_FMT_CI) {
        key.tlut = R.tlut;
        key.palette = t->siz == G_IM_SIZ_4b ? t->palette : 0;
        key.tlutType = (uint8_t) ((R.otherModeH >> G_MDSFT_TEXTLUT) & 3);
    }

    h = tex_hash(&key);
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        struct TexEntry *e = &sTexCache[(h + i) & (TEX_CACHE_SIZE - 1)];
        if (e->id == 0) {
            break;
        }
        if (e->addr == key.addr && e->tlut == key.tlut && e->w == key.w && e->h == key.h && e->fmt == key.fmt
            && e->siz == key.siz && e->stride == key.stride && e->palette == key.palette) {
            return e;
        }
    }
    if (sTexCount >= TEX_CACHE_SIZE * 3 / 4) {
        /* cache full: drop everything (rare, e.g. very long sessions) */
        for (i = 0; i < TEX_CACHE_SIZE; i++) {
            if (sTexCache[i].id) {
                glDeleteTextures(1, &sTexCache[i].id);
            }
        }
        memset(sTexCache, 0, sizeof(sTexCache));
        sTexCount = 0;
        h = tex_hash(&key);
    }
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        struct TexEntry *e = &sTexCache[(h + i) & (TEX_CACHE_SIZE - 1)];
        if (e->id == 0) {
            *e = key;
            pixels = malloc((size_t) key.w * key.h * 4);
            decode_texture(e, pixels);
            glGenTextures(1, &e->id);
            glBindTexture(GL_TEXTURE_2D, e->id);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, key.w, key.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            free(pixels);
            e->wrapS = e->wrapT = e->filter = 0xFF;
            sTexCount++;
            sStats.textureUploads++;
            return e;
        }
    }
    return NULL;
}

static GLint wrap_mode(int cm, int mask, int size) {
    if (cm & G_TX_CLAMP) {
        return GL_CLAMP_TO_EDGE;
    }
    if (mask != 0 && (1 << mask) < size) {
        /* wraps inside the tile; approximating with repeat of the whole tile */
    }
    return (cm & G_TX_MIRROR) ? GL_MIRRORED_REPEAT : GL_REPEAT;
}

/* ------------------------------------------------------------------ batch */

struct DrawState {
    struct ShaderKey shader;
    GLuint tex[2];
    uint8_t wrap[2][2];
    uint8_t filter;
    uint8_t blend;     /* 0 none, 1 alpha */
    uint8_t depthTest, depthWrite, decal;
    uint8_t cull;      /* 0 none, 1 back, 2 front, 3 both */
    int32_t vp[4];
    int32_t sc[4];
    float prim[4], env[4], fog[4], blendc[4], lod;
    float texSize[2][2];
};

static struct DrawState sCur, sBatchState;
static float sBatch[MAX_BATCH_VERTS * FLOATS_PER_VERT];
static int sBatchVerts;
static GLuint sVao, sVbo;

/* DrawState keeps wrap modes as compact indices: 0 clamp, 1 mirror, 2 repeat. */
static GLint wrap_from_index(uint8_t idx) {
    return idx == 0 ? GL_CLAMP_TO_EDGE : idx == 1 ? GL_MIRRORED_REPEAT : GL_REPEAT;
}

static void apply_state(const struct DrawState *s) {
    struct Shader *sh = shader_get(&s->shader);
    int i;
    glUseProgram(sh->prog);
    glUniform4fv(sh->uPrim, 1, s->prim);
    glUniform4fv(sh->uEnv, 1, s->env);
    glUniform4fv(sh->uFogColor, 1, s->fog);
    glUniform4fv(sh->uBlend, 1, s->blendc);
    glUniform1f(sh->uLod, s->lod);
    glUniform2fv(sh->uTexSize0, 1, s->texSize[0]);
    glUniform2fv(sh->uTexSize1, 1, s->texSize[1]);
    for (i = 0; i < 2; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, s->tex[i]);
        if (s->tex[i]) {
            GLint f = s->filter == 1 ? GL_LINEAR : GL_NEAREST;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_from_index(s->wrap[i][0]));
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_from_index(s->wrap[i][1]));
        }
    }
    glActiveTexture(GL_TEXTURE0);
    if (s->blend) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    } else {
        glDisable(GL_BLEND);
    }
    if (s->depthTest || s->depthWrite) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(s->depthTest ? GL_LEQUAL : GL_ALWAYS);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    glDepthMask(s->depthWrite ? GL_TRUE : GL_FALSE);
    if (s->decal) {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(-2.0f, -2.0f);
    } else {
        glDisable(GL_POLYGON_OFFSET_FILL);
    }
    if (s->cull) {
        glEnable(GL_CULL_FACE);
        glCullFace(s->cull == 1 ? GL_BACK : s->cull == 2 ? GL_FRONT : GL_FRONT_AND_BACK);
    } else {
        glDisable(GL_CULL_FACE);
    }
    glViewport(s->vp[0], s->vp[1], s->vp[2], s->vp[3]);
    glEnable(GL_SCISSOR_TEST);
    glScissor(s->sc[0], s->sc[1], s->sc[2], s->sc[3]);
}

static void flush(void) {
    if (sBatchVerts == 0) {
        return;
    }
    apply_state(&sBatchState);
    glBindBuffer(GL_ARRAY_BUFFER, sVbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (sBatchVerts * FLOATS_PER_VERT * sizeof(float)), sBatch,
                 GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, sBatchVerts);
    sStats.drawCalls++;
    sStats.triangles += sBatchVerts / 3;
    sBatchVerts = 0;
}

/* --------------------------------------------------------- state building */

static uint32_t cycle_type(void) {
    return (R.otherModeH >> G_MDSFT_CYCLETYPE) & 3;
}

static void build_draw_state(bool texrect) {
    struct CCycle cyc[2];
    uint32_t rm = R.otherModeL;
    uint32_t ct = cycle_type();
    bool useT0, useT1;
    int i;

    memset(&sCur, 0, sizeof(sCur));
    decode_combine(R.combineW0, R.combineW1, cyc);

    sCur.shader.cc0 = R.combineW0 & 0xFFFFFF;
    sCur.shader.cc1 = R.combineW1;
    if (ct == G_CYC_2CYCLE) {
        sCur.shader.flags |= SH_2CYCLE;
        useT0 = cycle_uses(&cyc[0], 1) || cycle_uses(&cyc[1], 1);
        useT1 = cycle_uses(&cyc[0], 2) || cycle_uses(&cyc[1], 2);
    } else {
        useT0 = cycle_uses(&cyc[0], 1);
        useT1 = cycle_uses(&cyc[0], 2);
    }
    if (ct == G_CYC_COPY) {
        /* copy mode: straight texel output */
        /* colour = TEXEL0, alpha = TEXEL0 (all multiplicands zero, D = texel0) */
        sCur.shader.cc0 = (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9);
        sCur.shader.cc1 = (15u << 28) | (1u << 15) | (7u << 12) | (1u << 9);
        sCur.shader.flags &= ~SH_2CYCLE;
        useT0 = true;
        useT1 = false;
    }
    if (ct == G_CYC_COPY || ct == G_CYC_FILL) {
        /* alpha compare still applies in copy mode */
    }
    if (useT0) sCur.shader.flags |= SH_USE_TEX0;
    if (useT1) sCur.shader.flags |= SH_USE_TEX1;
    if (texrect) sCur.shader.flags |= SH_TEXRECT;

    /* fog: blender cycle 1 selects the fog colour as P input */
    if ((R.geometryMode & G_FOG) && ((rm >> 30) & 3) == G_BL_CLR_FOG && !texrect) {
        sCur.shader.flags |= SH_FOG;
    }
    if ((rm & CVG_X_ALPHA) && (rm & ALPHA_CVG_SEL)) {
        sCur.shader.flags |= SH_ALPHA_TEST_HALF;
    } else if ((rm & 3) == G_AC_THRESHOLD) {
        sCur.shader.flags |= SH_ALPHA_COMPARE;
    } else if (ct == G_CYC_COPY && (rm & 3) == G_AC_THRESHOLD) {
        sCur.shader.flags |= SH_ALPHA_COMPARE;
    }
    if (ct == G_CYC_COPY && (rm & 3) != 0) {
        sCur.shader.flags |= SH_ALPHA_TEST_HALF;
    }

    /* textures */
    {
        uint32_t tf = (R.otherModeH >> G_MDSFT_TEXTFILT) & 3;
        int filt;
        if (ct == G_CYC_COPY || tf == 0 /* G_TF_POINT */) {
            filt = 0;
        } else if (gDroidSettings.textureFilter == 2) {
            filt = 0;
        } else if (gDroidSettings.textureFilter == 0) {
            filt = 2; /* N64 3-point */
        } else {
            filt = 1;
        }
        if (filt == 2) {
            sCur.shader.flags |= SH_FILTER_3PT;
            sCur.filter = 0;
        } else {
            sCur.filter = (uint8_t) filt;
        }
    }
    for (i = 0; i < 2; i++) {
        if ((i == 0 && useT0) || (i == 1 && useT1)) {
            int tileIdx = (R.texTile + i) & 7;
            struct TexEntry *e = texture_get(tileIdx);
            const struct Tile *t = &R.tiles[tileIdx];
            if (e != NULL) {
                sCur.tex[i] = e->id;
                sCur.wrap[i][0] = wrap_mode(t->cms, t->masks, e->w) == GL_CLAMP_TO_EDGE ? 0
                                  : (t->cms & G_TX_MIRROR) ? 1 : 2;
                sCur.wrap[i][1] = wrap_mode(t->cmt, t->maskt, e->h) == GL_CLAMP_TO_EDGE ? 0
                                  : (t->cmt & G_TX_MIRROR) ? 1 : 2;
                sCur.texSize[i][0] = e->w;
                sCur.texSize[i][1] = e->h;
            }
        }
    }

    /* blending */
    if ((rm & FORCE_BL) && ct != G_CYC_FILL) {
        uint32_t m1b = (rm >> 18) & 3; /* cycle 1 B input */
        uint32_t m2b = (rm >> 16) & 3;
        uint32_t m1m = (rm >> 22) & 3, m2m = (rm >> 20) & 3;
        if ((m1m == G_BL_CLR_MEM && m1b == G_BL_1MA) || (m2m == G_BL_CLR_MEM && m2b == G_BL_1MA)) {
            sCur.blend = 1;
        }
    }

    sCur.depthTest = (R.geometryMode & G_ZBUFFER) && (rm & Z_CMP) && !texrect;
    sCur.depthWrite = (R.geometryMode & G_ZBUFFER) && (rm & Z_UPD) && !texrect;
    sCur.decal = (rm & ZMODE_DEC) == ZMODE_DEC;
    if (!texrect) {
        uint32_t cullBits = R.geometryMode & G_CULL_BOTH;
        sCur.cull = cullBits == G_CULL_BOTH ? 3 : cullBits == G_CULL_BACK ? 1 : cullBits == G_CULL_FRONT ? 2 : 0;
    }

    memcpy(sCur.prim, R.prim, sizeof(R.prim));
    memcpy(sCur.env, R.env, sizeof(R.env));
    memcpy(sCur.fog, R.fogColor, sizeof(R.fogColor));
    memcpy(sCur.blendc, R.blend, sizeof(R.blend));
    sCur.lod = R.primLodFrac;

    /* viewport & scissor in render-target pixels (GL origin bottom-left) */
    if (texrect) {
        sCur.vp[0] = 0; sCur.vp[1] = 0; sCur.vp[2] = sFbW; sCur.vp[3] = sFbH;
    } else {
        float x0, x1, y0 = map_y(R.vpY), y1 = map_y(R.vpY + R.vpH);
        map_span_x(R.vpX, R.vpX + R.vpW, &x0, &x1);
        sCur.vp[0] = (int32_t) lroundf(x0);
        sCur.vp[1] = (int32_t) lroundf(sFbH - y1);
        sCur.vp[2] = (int32_t) lroundf(x1 - x0);
        sCur.vp[3] = (int32_t) lroundf(y1 - y0);
    }
    {
        float x0, x1, y0 = map_y(R.scY0), y1 = map_y(R.scY1);
        map_span_x(R.scX0, R.scX1, &x0, &x1);
        sCur.sc[0] = (int32_t) floorf(x0);
        sCur.sc[1] = (int32_t) floorf(sFbH - y1);
        sCur.sc[2] = (int32_t) ceilf(x1 - x0);
        sCur.sc[3] = (int32_t) ceilf(y1 - y0);
    }
}


static void begin_prims(bool texrect) {
    build_draw_state(texrect);
    if (sBatchVerts > 0 && memcmp(&sCur, &sBatchState, sizeof(sCur)) != 0) {
        flush();
    }
    if (sBatchVerts == 0) {
        sBatchState = sCur;
    }
}

/* Per-vertex texture coordinate in normalized GL space for one tile. */
static void tile_uv(int tileIdx, float s, float t, float *u, float *v) {
    const struct Tile *tl = &R.tiles[tileIdx & 7];
    float w = (float) (((tl->lrs - tl->uls) >> 2) + 1);
    float h = (float) (((tl->lrt - tl->ult) >> 2) + 1);
    if (tl->shifts) {
        s = tl->shifts <= 10 ? s / (float) (1 << tl->shifts) : s * (float) (1 << (16 - tl->shifts));
    }
    if (tl->shiftt) {
        t = tl->shiftt <= 10 ? t / (float) (1 << tl->shiftt) : t * (float) (1 << (16 - tl->shiftt));
    }
    s -= tl->uls / 4.0f;
    t -= tl->ult / 4.0f;
    *u = s / w;
    *v = t / h;
}

static void emit_vertex(const struct RVertex *v, float s, float t) {
    float *o;
    if (sBatchVerts >= MAX_BATCH_VERTS) {
        flush();
        sBatchState = sCur;
    }
    o = &sBatch[sBatchVerts * FLOATS_PER_VERT];
    o[0] = v->x * (sCur.shader.flags & SH_TEXRECT ? 1.0f : sXScale);
    o[1] = v->y;
    o[2] = v->z;
    o[3] = v->w;
    o[4] = v->r; o[5] = v->g; o[6] = v->b; o[7] = v->a;
    tile_uv(R.texTile, s, t, &o[8], &o[9]);
    tile_uv(R.texTile + 1, s, t, &o[10], &o[11]);
    o[12] = v->fog;
    sBatchVerts++;
}

/* ----------------------------------------------------------------- matrix */

static void mat_mul(float out[4][4], const float a[4][4], const float b[4][4]) {
    float r[4][4];
    int i, j;
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            r[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + a[i][3] * b[3][j];
        }
    }
    memcpy(out, r, sizeof(r));
}

static void update_mvp(void) {
    if (R.mvpDirty) {
        mat_mul(R.mvp, R.modelview[R.mvDepth], R.projection);
        R.mvpDirty = false;
    }
}

static void normalize3(float *v) {
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0.0f) {
        v[0] /= l; v[1] /= l; v[2] /= l;
    }
}

/* model-space direction = MV^T * eye-space direction */
static void to_model_space(const float *in, float *out) {
    const float (*m)[4] = R.modelview[R.mvDepth];
    out[0] = m[0][0] * in[0] + m[0][1] * in[1] + m[0][2] * in[2];
    out[1] = m[1][0] * in[0] + m[1][1] * in[1] + m[1][2] * in[2];
    out[2] = m[2][0] * in[0] + m[2][1] * in[1] + m[2][2] * in[2];
    normalize3(out);
}

static void update_lights(void) {
    int i;
    if (!R.lightsDirty) {
        return;
    }
    for (i = 0; i < R.numLights; i++) {
        to_model_space(R.lightDir[i], R.lightModel[i]);
    }
    to_model_space(R.lookAt[0], R.lookAtModel[0]);
    to_model_space(R.lookAt[1], R.lookAtModel[1]);
    R.lightsDirty = false;
}

/* --------------------------------------------------------------- commands */

static void cmd_vertex(const Vtx *src, int n, int dst) {
    int i;
    update_mvp();
    if (R.geometryMode & (G_LIGHTING | G_TEXTURE_GEN)) {
        update_lights();
    }
    for (i = 0; i < n && dst + i < MAX_VERTICES; i++) {
        const Vtx_t *v = &src[i].v;
        struct RVertex *o = &R.verts[dst + i];
        float x = v->ob[0], y = v->ob[1], z = v->ob[2];
        o->x = x * R.mvp[0][0] + y * R.mvp[1][0] + z * R.mvp[2][0] + R.mvp[3][0];
        o->y = x * R.mvp[0][1] + y * R.mvp[1][1] + z * R.mvp[2][1] + R.mvp[3][1];
        o->z = x * R.mvp[0][2] + y * R.mvp[1][2] + z * R.mvp[2][2] + R.mvp[3][2];
        o->w = x * R.mvp[0][3] + y * R.mvp[1][3] + z * R.mvp[2][3] + R.mvp[3][3];

        o->s = v->tc[0] * R.texScaleS / 32.0f;
        o->t = v->tc[1] * R.texScaleT / 32.0f;

        if (R.geometryMode & G_LIGHTING) {
            const Vtx_tn *vn = &src[i].n;
            float nrm[3] = { vn->n[0], vn->n[1], vn->n[2] };
            float col[3];
            int l;
            normalize3(nrm);
            col[0] = R.lightColor[R.numLights][0];
            col[1] = R.lightColor[R.numLights][1];
            col[2] = R.lightColor[R.numLights][2];
            for (l = 0; l < R.numLights; l++) {
                float d = nrm[0] * R.lightModel[l][0] + nrm[1] * R.lightModel[l][1] + nrm[2] * R.lightModel[l][2];
                if (d > 0.0f) {
                    col[0] += d * R.lightColor[l][0];
                    col[1] += d * R.lightColor[l][1];
                    col[2] += d * R.lightColor[l][2];
                }
            }
            o->r = col[0] > 1.0f ? 1.0f : col[0];
            o->g = col[1] > 1.0f ? 1.0f : col[1];
            o->b = col[2] > 1.0f ? 1.0f : col[2];
            o->a = vn->a / 255.0f;
            if (R.geometryMode & G_TEXTURE_GEN) {
                float ds = nrm[0] * R.lookAtModel[0][0] + nrm[1] * R.lookAtModel[0][1] + nrm[2] * R.lookAtModel[0][2];
                float dt = nrm[0] * R.lookAtModel[1][0] + nrm[1] * R.lookAtModel[1][1] + nrm[2] * R.lookAtModel[1][2];
                if (R.geometryMode & G_TEXTURE_GEN_LINEAR) {
                    ds = acosf(-ds) / (float) M_PI * 2.0f - 1.0f;
                    dt = acosf(-dt) / (float) M_PI * 2.0f - 1.0f;
                }
                o->s = (ds + 1.0f) * 16384.0f * R.texScaleS / 32.0f;
                o->t = (dt + 1.0f) * 16384.0f * R.texScaleT / 32.0f;
            }
        } else {
            o->r = v->cn[0] / 255.0f;
            o->g = v->cn[1] / 255.0f;
            o->b = v->cn[2] / 255.0f;
            o->a = v->cn[3] / 255.0f;
        }

        o->fog = 0.0f;
        if (R.geometryMode & G_FOG) {
            float w = o->w;
            float zw = w != 0.0f ? o->z / w : 0.0f;
            float f;
            if (w < 0.0f) {
                zw = -zw;
            }
            f = zw * R.fogMul + R.fogOff;
            if (f < 0.0f) f = 0.0f;
            if (f > 255.0f) f = 255.0f;
            o->fog = f / 255.0f;
        }
    }
}

static void cmd_tri(int a, int b, int c) {
    if (a >= MAX_VERTICES || b >= MAX_VERTICES || c >= MAX_VERTICES) {
        return;
    }
    begin_prims(false);
    emit_vertex(&R.verts[a], R.verts[a].s, R.verts[a].t);
    emit_vertex(&R.verts[b], R.verts[b].s, R.verts[b].t);
    emit_vertex(&R.verts[c], R.verts[c].s, R.verts[c].t);
}

static void cmd_matrix(const Mtx *m, uint32_t params) {
    float mf[4][4];
    guMtxL2F(mf, (Mtx *) m);
    if (params & G_MTX_PROJECTION) {
        if (params & G_MTX_LOAD) {
            memcpy(R.projection, mf, sizeof(mf));
        } else {
            mat_mul(R.projection, mf, R.projection);
        }
    } else {
        if ((params & G_MTX_PUSH) && R.mvDepth < MAT_STACK - 1) {
            memcpy(R.modelview[R.mvDepth + 1], R.modelview[R.mvDepth], sizeof(mf));
            R.mvDepth++;
        }
        if (params & G_MTX_LOAD) {
            memcpy(R.modelview[R.mvDepth], mf, sizeof(mf));
        } else {
            mat_mul(R.modelview[R.mvDepth], mf, R.modelview[R.mvDepth]);
        }
        R.lightsDirty = true;
    }
    R.mvpDirty = true;
}

static void cmd_movemem(uint32_t idx, uint32_t ofs, const uint8_t *data) {
    switch (idx) {
        case G_MV_VIEWPORT: {
            const Vp_t *vp = (const Vp_t *) data;
            float sx = vp->vscale[0] / 4.0f, sy = vp->vscale[1] / 4.0f;
            float tx = vp->vtrans[0] / 4.0f, ty = vp->vtrans[1] / 4.0f;
            if (sx < 0) sx = -sx;
            if (sy < 0) sy = -sy;
            R.vpX = tx - sx;
            R.vpY = ty - sy;
            R.vpW = sx * 2.0f;
            R.vpH = sy * 2.0f;
            break;
        }
        case G_MV_LIGHT: {
            int n = (int) (ofs / 24);
            const Light_t *l = (const Light_t *) data;
            if (n < 2) {
                R.lookAt[n][0] = l->dir[0] / 127.0f;
                R.lookAt[n][1] = l->dir[1] / 127.0f;
                R.lookAt[n][2] = l->dir[2] / 127.0f;
                normalize3(R.lookAt[n]);
            } else if (n - 2 <= MAX_LIGHTS) {
                n -= 2;
                R.lightColor[n][0] = l->col[0] / 255.0f;
                R.lightColor[n][1] = l->col[1] / 255.0f;
                R.lightColor[n][2] = l->col[2] / 255.0f;
                R.lightDir[n][0] = l->dir[0] / 127.0f;
                R.lightDir[n][1] = l->dir[1] / 127.0f;
                R.lightDir[n][2] = l->dir[2] / 127.0f;
                normalize3(R.lightDir[n]);
            }
            R.lightsDirty = true;
            break;
        }
        default:
            break;
    }
}

static void cmd_moveword(uint32_t index, uint32_t offset, uint32_t data) {
    switch (index) {
        case G_MW_NUMLIGHT:
            R.numLights = (int) (data / 24);
            if (R.numLights > MAX_LIGHTS) {
                R.numLights = MAX_LIGHTS;
            }
            R.lightsDirty = true;
            break;
        case G_MW_FOG:
            R.fogMul = (int16_t) (data >> 16);
            R.fogOff = (int16_t) (data & 0xFFFF);
            break;
        default:
            break;
    }
    (void) offset;
}

static void set_color(float *dst, uint32_t c) {
    dst[0] = ((c >> 24) & 0xFF) / 255.0f;
    dst[1] = ((c >> 16) & 0xFF) / 255.0f;
    dst[2] = ((c >> 8) & 0xFF) / 255.0f;
    dst[3] = (c & 0xFF) / 255.0f;
}

static void draw_rect_quad(float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1,
                           const float *color, bool flip) {
    /* screen-space rectangle (logical coords) -> NDC over the whole target */
    struct RVertex v[4];
    float px0, px1, py0 = map_y(y0), py1 = map_y(y1);
    float st[4][2];
    int i;
    map_span_x(x0, x1, &px0, &px1);
    for (i = 0; i < 4; i++) {
        float px = (i == 1 || i == 2) ? px1 : px0;
        float py = (i >= 2) ? py1 : py0;
        v[i].x = px / sFbW * 2.0f - 1.0f;
        v[i].y = 1.0f - py / sFbH * 2.0f;
        v[i].z = -1.0f;
        v[i].w = 1.0f;
        v[i].r = color[0]; v[i].g = color[1]; v[i].b = color[2]; v[i].a = color[3];
        v[i].fog = 0.0f;
    }
    st[0][0] = s0; st[0][1] = t0;
    st[1][0] = s1; st[1][1] = t0;
    st[2][0] = s1; st[2][1] = t1;
    st[3][0] = s0; st[3][1] = t1;
    if (flip) {
        st[1][0] = s0; st[1][1] = t1;
        st[3][0] = s1; st[3][1] = t0;
    }
    emit_vertex(&v[0], st[0][0], st[0][1]);
    emit_vertex(&v[1], st[1][0], st[1][1]);
    emit_vertex(&v[2], st[2][0], st[2][1]);
    emit_vertex(&v[0], st[0][0], st[0][1]);
    emit_vertex(&v[2], st[2][0], st[2][1]);
    emit_vertex(&v[3], st[3][0], st[3][1]);
}

static void cmd_texrect(uint32_t w0, uint32_t w1, uint32_t half1, uint32_t half2, bool flip) {
    float xh = ((w0 >> 12) & 0xFFF) / 4.0f, yh = (w0 & 0xFFF) / 4.0f;
    float xl = ((w1 >> 12) & 0xFFF) / 4.0f, yl = (w1 & 0xFFF) / 4.0f;
    int tile = (w1 >> 24) & 7;
    float s = (int16_t) (half1 >> 16) / 32.0f, t = (int16_t) (half1 & 0xFFFF) / 32.0f;
    float dsdx = (int16_t) (half2 >> 16) / 1024.0f, dtdy = (int16_t) (half2 & 0xFFFF) / 1024.0f;
    float white[4] = { 1, 1, 1, 1 };
    int savedTile = R.texTile;
    uint32_t ct = cycle_type();

    if (ct == G_CYC_COPY) {
        dsdx /= 4.0f;
        xh += 1.0f;
        yh += 1.0f;
    }
    R.texTile = tile;
    begin_prims(true);
    if (flip) {
        draw_rect_quad(xl, yl, xh, yh, s, t, s + (yh - yl) * dsdx, t + (xh - xl) * dtdy, white, true);
    } else {
        draw_rect_quad(xl, yl, xh, yh, s, t, s + (xh - xl) * dsdx, t + (yh - yl) * dtdy, white, false);
    }
    R.texTile = savedTile;
}

static void cmd_fillrect(int x0, int y0, int x1, int y1) {
    uint32_t ct = cycle_type();
    float col[4];
    uint32_t savedW0 = R.combineW0, savedW1 = R.combineW1;
    uint32_t savedL = R.otherModeL;
    if (R.colorImage != NULL && R.colorImage == R.depthImage) {
        /* clearing the Z buffer */
        flush();
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glClearDepthf(1.0f);
        glClear(GL_DEPTH_BUFFER_BIT);
        return;
    }
    if (ct == G_CYC_FILL || ct == G_CYC_COPY) {
        uint32_t c = R.fillColor >> 16;
        col[0] = c5to8((c >> 11) & 0x1F) / 255.0f;
        col[1] = c5to8((c >> 6) & 0x1F) / 255.0f;
        col[2] = c5to8((c >> 1) & 0x1F) / 255.0f;
        col[3] = 1.0f;
        x1 += 1;
        y1 += 1;
        /* colour = SHADE, alpha = 1 */
        R.combineW0 = (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u;
        R.combineW1 = (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (4u << 15) | (7u << 12) | (6u << 9)
                      | (4u << 6) | (7u << 3) | 6u;
        R.otherModeL &= ~(FORCE_BL | (3u));
    } else {
        memcpy(col, R.prim, sizeof(col));
    }
    begin_prims(true);
    draw_rect_quad((float) x0, (float) y0, (float) x1, (float) y1, 0, 0, 0, 0, col, false);
    R.combineW0 = savedW0;
    R.combineW1 = savedW1;
    R.otherModeL = savedL;
}

static void load_block(uint32_t w0, uint32_t w1) {
    int tile = (w1 >> 24) & 7;
    uint32_t uls = (w0 >> 12) & 0xFFF, ult = w0 & 0xFFF;
    struct TmemLoad *ld = &R.tmem[R.tiles[tile].tmem & 511];
    int bpp = R.timgSiz == G_IM_SIZ_32b ? 4 : R.timgSiz == G_IM_SIZ_16b ? 2 : 1;
    ld->addr = R.timgAddr + (ult * R.timgWidth + uls) * bpp;
    ld->stride = 0;
    ld->loadSiz = R.timgSiz;
}

static void load_tile(uint32_t w0, uint32_t w1) {
    int tile = (w1 >> 24) & 7;
    uint32_t uls = ((w0 >> 12) & 0xFFF) >> 2, ult = (w0 & 0xFFF) >> 2;
    struct TmemLoad *ld = &R.tmem[R.tiles[tile].tmem & 511];
    uint32_t bitsPerTexel = 4u << R.timgSiz;
    ld->addr = R.timgAddr + ((ult * R.timgWidth + uls) * bitsPerTexel) / 8;
    ld->stride = (R.timgWidth * bitsPerTexel) / 8;
    ld->loadSiz = R.timgSiz;
}

static void run_dl(const Gfx *cmd, int depth) {
    if (depth > 32) {
        return;
    }
    for (;;) {
        uint32_t w0 = (uint32_t) cmd->words.w0;
        uintptr_t w1 = cmd->words.w1;
        uint8_t op = (uint8_t) (w0 >> 24);
        switch (op) {
            case G_VTX: {
                int n = (w0 >> 12) & 0xFF;
                int v0 = ((w0 >> 1) & 0x7F) - n;
                cmd_vertex((const Vtx *) w1, n, v0);
                break;
            }
            case G_TRI1:
                cmd_tri(((w0 >> 16) & 0xFF) / 2, ((w0 >> 8) & 0xFF) / 2, (w0 & 0xFF) / 2);
                break;
            case G_TRI2:
            case G_QUAD:
                cmd_tri(((w0 >> 16) & 0xFF) / 2, ((w0 >> 8) & 0xFF) / 2, (w0 & 0xFF) / 2);
                cmd_tri((((uint32_t) w1 >> 16) & 0xFF) / 2, (((uint32_t) w1 >> 8) & 0xFF) / 2,
                        ((uint32_t) w1 & 0xFF) / 2);
                break;
            case G_MTX:
                cmd_matrix((const Mtx *) w1, (w0 & 0xFF) ^ G_MTX_PUSH);
                break;
            case G_POPMTX: {
                int num = (int) (w1 / 64);
                while (num-- > 0 && R.mvDepth > 0) {
                    R.mvDepth--;
                }
                R.mvpDirty = true;
                R.lightsDirty = true;
                break;
            }
            case G_MOVEMEM:
                cmd_movemem(w0 & 0xFF, ((w0 >> 8) & 0xFF) * 8, (const uint8_t *) w1);
                break;
            case G_MOVEWORD:
                cmd_moveword((w0 >> 16) & 0xFF, w0 & 0xFFFF, (uint32_t) w1);
                break;
            case G_GEOMETRYMODE:
                R.geometryMode &= (w0 & 0xFFFFFF) | 0xFF000000u;
                R.geometryMode |= (uint32_t) w1;
                break;
            case G_TEXTURE:
                R.texScaleS = ((uint32_t) w1 >> 16) / 65536.0f;
                R.texScaleT = ((uint32_t) w1 & 0xFFFF) / 65536.0f;
                R.texTile = (w0 >> 8) & 7;
                R.texOn = ((w0 >> 1) & 0x7F) != 0;
                if (R.texScaleS == 0.0f) R.texScaleS = 1.0f / 65536.0f;
                if (R.texScaleT == 0.0f) R.texScaleT = 1.0f / 65536.0f;
                break;
            case G_SETOTHERMODE_L:
            case G_SETOTHERMODE_H: {
                uint32_t len = (w0 & 0xFF) + 1;
                uint32_t sft = 32 - len - ((w0 >> 8) & 0xFF);
                uint32_t mask = (len >= 32 ? 0xFFFFFFFFu : ((1u << len) - 1)) << sft;
                uint32_t *mode = op == G_SETOTHERMODE_L ? &R.otherModeL : &R.otherModeH;
                *mode = (*mode & ~mask) | ((uint32_t) w1 & mask);
                break;
            }
            case G_RDPSETOTHERMODE:
                R.otherModeH = w0 & 0xFFFFFF;
                R.otherModeL = (uint32_t) w1;
                break;
            case G_DL:
                if (((w0 >> 16) & 0xFF) == G_DL_PUSH) {
                    run_dl((const Gfx *) w1, depth + 1);
                } else {
                    cmd = (const Gfx *) w1;
                    continue;
                }
                break;
            case G_ENDDL:
                return;
            case G_CULLDL:
            case G_BRANCH_Z:
                break;
            case G_SETCOMBINE:
                R.combineW0 = w0 & 0xFFFFFF;
                R.combineW1 = (uint32_t) w1;
                break;
            case G_SETPRIMCOLOR:
                set_color(R.prim, (uint32_t) w1);
                R.primLodFrac = (w0 & 0xFF) / 255.0f;
                break;
            case G_SETENVCOLOR:
                set_color(R.env, (uint32_t) w1);
                break;
            case G_SETFOGCOLOR:
                set_color(R.fogColor, (uint32_t) w1);
                break;
            case G_SETBLENDCOLOR:
                set_color(R.blend, (uint32_t) w1);
                break;
            case G_SETFILLCOLOR:
                R.fillColor = (uint32_t) w1;
                break;
            case G_SETTIMG:
                R.timgAddr = (const uint8_t *) w1;
                R.timgFmt = (w0 >> 21) & 7;
                R.timgSiz = (w0 >> 19) & 3;
                R.timgWidth = (uint16_t) ((w0 & 0xFFF) + 1);
                break;
            case G_SETZIMG:
                R.depthImage = (const void *) w1;
                break;
            case G_SETCIMG:
                R.colorImage = (const void *) w1;
                break;
            case G_SETTILE: {
                struct Tile *t = &R.tiles[(w1 >> 24) & 7];
                t->fmt = (w0 >> 21) & 7;
                t->siz = (w0 >> 19) & 3;
                t->line = (w0 >> 9) & 0x1FF;
                t->tmem = w0 & 0x1FF;
                t->palette = (w1 >> 20) & 0xF;
                t->cmt = (w1 >> 18) & 3;
                t->maskt = (w1 >> 14) & 0xF;
                t->shiftt = (w1 >> 10) & 0xF;
                t->cms = (w1 >> 8) & 3;
                t->masks = (w1 >> 4) & 0xF;
                t->shifts = w1 & 0xF;
                break;
            }
            case G_SETTILESIZE: {
                struct Tile *t = &R.tiles[(w1 >> 24) & 7];
                t->uls = (w0 >> 12) & 0xFFF;
                t->ult = w0 & 0xFFF;
                t->lrs = (w1 >> 12) & 0xFFF;
                t->lrt = w1 & 0xFFF;
                break;
            }
            case G_LOADBLOCK:
                load_block(w0, (uint32_t) w1);
                break;
            case G_LOADTILE:
                load_tile(w0, (uint32_t) w1);
                break;
            case G_LOADTLUT:
                R.tlut = R.timgAddr;
                break;
            case G_SETSCISSOR:
                R.scX0 = ((w0 >> 12) & 0xFFF) / 4.0f;
                R.scY0 = (w0 & 0xFFF) / 4.0f;
                R.scX1 = (((uint32_t) w1 >> 12) & 0xFFF) / 4.0f;
                R.scY1 = ((uint32_t) w1 & 0xFFF) / 4.0f;
                break;
            case G_FILLRECT:
                cmd_fillrect((int) ((((uint32_t) w1) >> 14) & 0x3FF), (int) ((((uint32_t) w1) >> 2) & 0x3FF),
                             (int) ((w0 >> 14) & 0x3FF), (int) ((w0 >> 2) & 0x3FF));
                break;
            case G_TEXRECT:
            case G_TEXRECTFLIP: {
                uint32_t h1 = (uint32_t) cmd[1].words.w1;
                uint32_t h2 = (uint32_t) cmd[2].words.w1;
                cmd_texrect(w0, (uint32_t) w1, h1, h2, op == G_TEXRECTFLIP);
                cmd += 2;
                break;
            }
            case G_RDPHALF_1:
                R.rdpHalf1 = (uint32_t) w1;
                break;
            case G_RDPHALF_2:
                R.rdpHalf2 = (uint32_t) w1;
                break;
            default:
                break;
        }
        cmd++;
    }
}

/* ------------------------------------------------------------------ frame */

static void reset_rsp_state(void) {
    int i, j;
    memset(R.modelview, 0, sizeof(R.modelview));
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            R.modelview[0][i][j] = R.projection[i][j] = (i == j) ? 1.0f : 0.0f;
        }
    }
    R.mvDepth = 0;
    R.mvpDirty = true;
    R.lightsDirty = true;
    R.numLights = 1;
    R.lookAt[0][0] = 1; R.lookAt[0][1] = 0; R.lookAt[0][2] = 0;
    R.lookAt[1][0] = 0; R.lookAt[1][1] = 1; R.lookAt[1][2] = 0;
    R.vpX = 0; R.vpY = 0; R.vpW = 320; R.vpH = 240;
    R.scX0 = 0; R.scY0 = 0; R.scX1 = 320; R.scY1 = 240;
    R.texScaleS = R.texScaleT = 1.0f;
}

void gfx_init(void) {
    glGenVertexArrays(1, &sVao);
    glBindVertexArray(sVao);
    glGenBuffers(1, &sVbo);
    glBindBuffer(GL_ARRAY_BUFFER, sVbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, FLOATS_PER_VERT * sizeof(float), (void *) 0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, FLOATS_PER_VERT * sizeof(float), (void *) (4 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, FLOATS_PER_VERT * sizeof(float), (void *) (8 * sizeof(float)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, FLOATS_PER_VERT * sizeof(float), (void *) (12 * sizeof(float)));
    reset_rsp_state();
    gfx_overlay_init();
    platform_log("gfx: %s / %s", (const char *) glGetString(GL_RENDERER), (const char *) glGetString(GL_VERSION));
    droid_diag(DIAG_GFX, "%s", (const char *) glGetString(GL_RENDERER));
}

void gfx_run(void *displayList) {
    memset(&sStats, 0, sizeof(sStats));
    fbo_ensure();
    sXScale = wide_mode() ? (4.0f / 3.0f) / ((float) sFbW / (float) sFbH) : 1.0f;

    glBindVertexArray(sVao);
    glBindFramebuffer(GL_FRAMEBUFFER, sFbo);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, sFbW, sFbH);
    glDepthMask(GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glFrontFace(GL_CCW);

    reset_rsp_state();
    run_dl((const Gfx *) displayList, 0);
    flush();
    sStats.texturesCached = sTexCount;

    gfx_present_game();
}

/* Resolve the game image and scale it to the window (also used to re-show
 * the last frame while the game is frozen behind the settings menu). */
void gfx_present_game(void) {
    GLuint src = sFbo;
    if (sFbo == 0) {
        return;
    }
    if (sFboSamples > 0) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, sFbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, sResolveFbo);
        glBlitFramebuffer(0, 0, sFbW, sFbH, 0, 0, sFbW, sFbH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        src = sResolveFbo;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, gScreenWidth, gScreenHeight);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBlitFramebuffer(0, 0, sFbW, sFbH, 0, 0, gScreenWidth, gScreenHeight, GL_COLOR_BUFFER_BIT,
                      (sFbW == gScreenWidth && sFbH == gScreenHeight) ? GL_NEAREST : GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

const struct GfxStats *gfx_stats(void) {
    return &sStats;
}

