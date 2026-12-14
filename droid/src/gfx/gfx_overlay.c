/*
 * DroidNew - 2D overlay renderer (touch controls, Android settings menu, HUD)
 * and frame presentation / pacing.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "droid/platform.h"
#include "droid/runtime.h"
#include "gfx_gl.h"

#define STB_EASY_FONT_IMPLEMENTATION
#include "../../third_party/stb_easy_font.h"

#define MAX_OVERLAY_VERTS 60000

struct OVert {
    float x, y;
    uint32_t rgba;
};

static struct OVert sVerts[MAX_OVERLAY_VERTS];
static int sCount;
static GLuint sProg, sVao, sVbo;
static GLint sUScreen;

static const char *kVs =
    "#version 300 es\n"
    "layout(location=0) in vec2 aPos;\n"
    "layout(location=1) in vec4 aColor;\n"
    "uniform vec2 uScreen;\n"
    "out vec4 vColor;\n"
    "void main() {\n"
    "  vColor = aColor;\n"
    "  gl_Position = vec4(aPos.x / uScreen.x * 2.0 - 1.0, 1.0 - aPos.y / uScreen.y * 2.0, 0.0, 1.0);\n"
    "}\n";

static const char *kFs =
    "#version 300 es\n"
    "precision mediump float;\n"
    "in vec4 vColor;\n"
    "out vec4 fragColor;\n"
    "void main() { fragColor = vColor; }\n";

void gfx_overlay_init(void) {
    sProg = gl_compile_program(kVs, kFs);
    sUScreen = glGetUniformLocation(sProg, "uScreen");
    glGenVertexArrays(1, &sVao);
    glBindVertexArray(sVao);
    glGenBuffers(1, &sVbo);
    glBindBuffer(GL_ARRAY_BUFFER, sVbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct OVert), (void *) 0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(struct OVert), (void *) (2 * sizeof(float)));
}

static uint32_t pack(uint32_t rgba) {
    /* input 0xRRGGBBAA -> bytes in memory R,G,B,A */
    uint32_t r = (rgba >> 24) & 0xFF, g = (rgba >> 16) & 0xFF, b = (rgba >> 8) & 0xFF, a = rgba & 0xFF;
    return r | (g << 8) | (b << 16) | (a << 24);
}

static void push(float x, float y, uint32_t c) {
    if (sCount < MAX_OVERLAY_VERTS) {
        sVerts[sCount].x = x;
        sVerts[sCount].y = y;
        sVerts[sCount].rgba = c;
        sCount++;
    }
}

void gfx_overlay_rect(float x, float y, float w, float h, uint32_t rgba) {
    uint32_t c = pack(rgba);
    push(x, y, c); push(x + w, y, c); push(x + w, y + h, c);
    push(x, y, c); push(x + w, y + h, c); push(x, y + h, c);
}

void gfx_overlay_circle(float cx, float cy, float r, float thickness, uint32_t rgba) {
    uint32_t c = pack(rgba);
    const int seg = 40;
    int i;
    for (i = 0; i < seg; i++) {
        float a0 = (float) i / seg * 6.2831853f, a1 = (float) (i + 1) / seg * 6.2831853f;
        float c0 = cosf(a0), s0 = sinf(a0), c1 = cosf(a1), s1 = sinf(a1);
        if (thickness <= 0.0f || thickness >= r) {
            push(cx, cy, c);
            push(cx + c0 * r, cy + s0 * r, c);
            push(cx + c1 * r, cy + s1 * r, c);
        } else {
            float ri = r - thickness;
            push(cx + c0 * ri, cy + s0 * ri, c);
            push(cx + c0 * r, cy + s0 * r, c);
            push(cx + c1 * r, cy + s1 * r, c);
            push(cx + c0 * ri, cy + s0 * ri, c);
            push(cx + c1 * r, cy + s1 * r, c);
            push(cx + c1 * ri, cy + s1 * ri, c);
        }
    }
}

float gfx_overlay_text_width(float scale, const char *text) {
    return stb_easy_font_width((char *) text) * scale;
}

void gfx_overlay_text(float x, float y, float scale, uint32_t rgba, const char *text) {
    static char buf[64000];
    int quads, i;
    unsigned char col[4] = { 255, 255, 255, 255 };
    uint32_t c = pack(rgba);
    quads = stb_easy_font_print(0, 0, (char *) text, col, buf, sizeof(buf));
    for (i = 0; i < quads; i++) {
        float *q = (float *) (buf + i * 4 * 16);
        float x0 = x + q[0] * scale, y0 = y + q[1] * scale;
        float x1 = x + q[8] * scale, y1 = y + q[9] * scale;
        push(x0, y0, c); push(x1, y0, c); push(x1, y1, c);
        push(x0, y0, c); push(x1, y1, c); push(x0, y1, c);
    }
}

void gfx_overlay_flush(void) {
    if (sCount == 0) {
        return;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, gScreenWidth, gScreenHeight);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(sProg);
    glUniform2f(sUScreen, (float) gScreenWidth, (float) gScreenHeight);
    glBindVertexArray(sVao);
    glBindBuffer(GL_ARRAY_BUFFER, sVbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (sCount * sizeof(struct OVert)), sVerts, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, sCount);
    sCount = 0;
}

/* ----------------------------------------------------------- presentation */

static uint64_t sFrameCounter;
static uint64_t sNextDeadline;
static float sFps;
static uint64_t sFpsWindowStart;
static int sFpsFrames;

uint64_t droid_frame_counter(void) {
    return sFrameCounter;
}

float droid_measured_fps(void) {
    return sFps;
}

static void draw_perf_hud(void) {
    char text[128];
    const struct GfxStats *st = gfx_stats();
    float scale = gScreenHeight / 360.0f;
    int l, t, r, b;
    platform_get_safe_insets(&l, &t, &r, &b);
    snprintf(text, sizeof(text), "%.1f FPS  %d draws  %d tris  %d tex", sFps, st->drawCalls, st->triangles,
             st->texturesCached);
    gfx_overlay_rect(l + 8.0f, t + 8.0f, gfx_overlay_text_width(scale, text) + 12.0f * scale / 2, 14.0f * scale,
                     0x00000090);
    gfx_overlay_text(l + 8.0f + 3.0f * scale, t + 8.0f + 3.0f * scale, scale, 0xFFFF40FF, text);
}

static void pace(void) {
    const uint64_t frameUs = 1000000ULL / 30ULL;
    uint64_t now = platform_time_us();

    sFpsFrames++;
    if (now - sFpsWindowStart >= 500000) {
        sFps = sFpsFrames * 1000000.0f / (float) (now - sFpsWindowStart);
        sFpsWindowStart = now;
        sFpsFrames = 0;
    }
    /* The game logic runs at the N64's 30 Hz; keep a steady cadence using an
     * absolute deadline so small oversleeps don't accumulate. */
    if (sNextDeadline == 0 || now > sNextDeadline + 100000) {
        sNextDeadline = now + frameUs;
    } else {
        if (now < sNextDeadline) {
            platform_sleep_us(sNextDeadline - now);
        }
        sNextDeadline += frameUs;
    }
}

static void present(void) {
    input_draw_overlay();
    if (ui_menu_is_open()) {
        ui_menu_draw();
    }
    if (gDroidSettings.showFps) {
        draw_perf_hud();
    }
    gfx_overlay_flush();
    platform_swap_buffers();
    sFrameCounter++;
}

/* Called from osViSwapBuffer: UI on top, present, then pace to 30 Hz. */
void gfx_frame_done(void) {
    static bool sRateSet;
    if (!sRateSet) {
        platform_set_frame_rate(30.0f);
        sRateSet = true;
    }
    if (!platform_poll()) {
        settings_save();
        exit(0);
    }
    present();
    pace();

    /* The settings menu freezes the game (like a real pause): keep showing
     * the last game frame with the menu on top until it is closed. */
    if (ui_menu_is_open()) {
        rumble_stop_all();
        while (ui_menu_is_open()) {
            if (!platform_poll()) {
                settings_save();
                exit(0);
            }
            input_update();
            gfx_present_game();
            present();
            pace();
        }
    }
}

void gfx_overlay_begin(void) {
}
