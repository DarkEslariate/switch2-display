#include "gfx.h"
#include "font8x8.h"
#include "protocol.h"

#include <switch.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STATUS_CANVAS_W 640
#define STATUS_CANVAS_H 360
#define HUD_CANVAS_W    640
#define HUD_CANVAS_H    24

static const char* const kVertSrc =
    "#version 300 es\n"
    "layout(location = 0) in vec2 a_pos;\n"
    "layout(location = 1) in vec2 a_uv;\n"
    "uniform vec2 u_scale;\n"
    "uniform vec2 u_offset;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    gl_Position = vec4(a_pos * u_scale + u_offset, 0.0, 1.0);\n"
    "    v_uv = a_uv;\n"
    "}\n";

static const char* const kFragRgbaSrc =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_color;\n"
    "void main() {\n"
    "    o_color = texture(u_tex, v_uv);\n"
    "}\n";

static const char* const kFragNv12Src =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform sampler2D u_tex_y;\n"
    "uniform sampler2D u_tex_uv;\n"
    "uniform int u_limited_range;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_color;\n"
    "void main() {\n"
    "    float y = texture(u_tex_y, v_uv).r;\n"
    "    vec2 uv = texture(u_tex_uv, v_uv).rg;\n"
    "    if (u_limited_range != 0) {\n"
    "        y = (y - (16.0 / 255.0)) * (255.0 / 219.0);\n"
    "        uv = (uv - vec2(128.0 / 255.0)) * (255.0 / 224.0);\n"
    "    } else {\n"
    "        uv = uv - vec2(0.5, 0.5);\n"
    "    }\n"
    "    float r = y + 1.5748 * uv.y;\n"
    "    float g = y - 0.1873 * uv.x - 0.4681 * uv.y;\n"
    "    float b = y + 1.8556 * uv.x;\n"
    "    o_color = vec4(clamp(vec3(r, g, b), 0.0, 1.0), 1.0);\n"
    "}\n";

static const float kQuadVerts[] = {
    -1.0f,  1.0f, 0.0f, 0.0f,
    -1.0f, -1.0f, 0.0f, 1.0f,
     1.0f,  1.0f, 1.0f, 0.0f,
     1.0f, -1.0f, 1.0f, 1.0f,
};

typedef struct {
    EGLDisplay display;
    EGLContext context;
    EGLSurface surface;
    bool initialized;

    GLuint vao;
    GLuint vbo;

    GLuint prog_rgba;
    GLint loc_rgba_scale;
    GLint loc_rgba_offset;
    GLint loc_rgba_tex;

    GLuint prog_nv12;
    GLint loc_nv12_scale;
    GLint loc_nv12_offset;
    GLint loc_nv12_y;
    GLint loc_nv12_uv;
    GLint loc_nv12_limited;

    GLuint tex_y;
    GLuint tex_uv;
    GLuint tex_rgb;
    uint16_t frame_w;
    uint16_t frame_h;
    uint16_t frame_fmt;

    GLuint tex_status;
    uint32_t* status_pixels;
    char status_cache[2048];

    GLuint tex_hud;
    uint32_t* hud_pixels;
    char hud_cache[256];
} GfxState;

static GfxState g_gfx;

static GLuint compileShader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint linkProgram(const char* vs_src, const char* fs_src) {
    GLuint vs = compileShader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

static GLuint createTexture(GLint filter) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

static void drawChar(uint32_t* buf, int stride_w, int max_h,
                     int x0, int y0, char c, uint32_t color, int scale) {
    if (c < 0x20 || c > 0x7E)
        c = ' ';
    const uint8_t* glyph = s_font8x8[(int)c - 0x20];
    for (int row = 0; row < 8; row++) {
        uint8_t bits = glyph[row];
        for (int col = 0; col < 8; col++) {
            if (!(bits & (0x80u >> col)))
                continue;
            for (int sy = 0; sy < scale; sy++) {
                int py = y0 + row * scale + sy;
                if (py < 0 || py >= max_h) continue;
                for (int sx = 0; sx < scale; sx++) {
                    int px = x0 + col * scale + sx;
                    if (px < 0 || px >= stride_w) continue;
                    buf[py * stride_w + px] = color;
                }
            }
        }
    }
}

static void drawString(uint32_t* buf, int stride_w, int max_h,
                       int x, int y, const char* text, uint32_t color, int scale) {
    if (!text) return;
    int cx = x;
    while (*text) {
        drawChar(buf, stride_w, max_h, cx, y, *text, color, scale);
        cx += 8 * scale;
        text++;
    }
}

bool gfxInit(void) {
    memset(&g_gfx, 0, sizeof(g_gfx));

    NWindow* nw = nwindowGetDefault();
    nwindowSetModeDimensions(nw, 0, 0, 0, 0);

    g_gfx.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_gfx.display == EGL_NO_DISPLAY)
        return false;
    if (!eglInitialize(g_gfx.display, NULL, NULL))
        return false;
    eglBindAPI(EGL_OPENGL_ES_API);

    const EGLint cfg_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLConfig cfg;
    EGLint cfg_count = 0;
    if (!eglChooseConfig(g_gfx.display, cfg_attrs, &cfg, 1, &cfg_count) || cfg_count == 0) {
        eglTerminate(g_gfx.display);
        return false;
    }

    g_gfx.surface = eglCreateWindowSurface(g_gfx.display, cfg, nw, NULL);
    if (g_gfx.surface == EGL_NO_SURFACE) {
        eglTerminate(g_gfx.display);
        return false;
    }

    const EGLint ctx_attrs[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
    g_gfx.context = eglCreateContext(g_gfx.display, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (g_gfx.context == EGL_NO_CONTEXT) {
        eglDestroySurface(g_gfx.display, g_gfx.surface);
        eglTerminate(g_gfx.display);
        return false;
    }
    eglMakeCurrent(g_gfx.display, g_gfx.surface, g_gfx.surface, g_gfx.context);
    eglSwapInterval(g_gfx.display, 0);
    nwindowSetFrameRates(nw, 120, 60, false);

    g_gfx.prog_rgba = linkProgram(kVertSrc, kFragRgbaSrc);
    g_gfx.prog_nv12 = linkProgram(kVertSrc, kFragNv12Src);
    if (!g_gfx.prog_rgba || !g_gfx.prog_nv12) {
        gfxExit();
        return false;
    }

    g_gfx.loc_rgba_scale   = glGetUniformLocation(g_gfx.prog_rgba, "u_scale");
    g_gfx.loc_rgba_offset  = glGetUniformLocation(g_gfx.prog_rgba, "u_offset");
    g_gfx.loc_rgba_tex     = glGetUniformLocation(g_gfx.prog_rgba, "u_tex");

    g_gfx.loc_nv12_scale   = glGetUniformLocation(g_gfx.prog_nv12, "u_scale");
    g_gfx.loc_nv12_offset  = glGetUniformLocation(g_gfx.prog_nv12, "u_offset");
    g_gfx.loc_nv12_y       = glGetUniformLocation(g_gfx.prog_nv12, "u_tex_y");
    g_gfx.loc_nv12_uv      = glGetUniformLocation(g_gfx.prog_nv12, "u_tex_uv");
    g_gfx.loc_nv12_limited = glGetUniformLocation(g_gfx.prog_nv12, "u_limited_range");

    glGenVertexArrays(1, &g_gfx.vao);
    glBindVertexArray(g_gfx.vao);
    glGenBuffers(1, &g_gfx.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_gfx.vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kQuadVerts), kQuadVerts, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);

    g_gfx.tex_y      = createTexture(GL_LINEAR);
    g_gfx.tex_uv     = createTexture(GL_LINEAR);
    g_gfx.tex_rgb    = createTexture(GL_LINEAR);
    g_gfx.tex_status = createTexture(GL_NEAREST);
    g_gfx.tex_hud    = createTexture(GL_NEAREST);

    g_gfx.status_pixels = (uint32_t*)calloc(STATUS_CANVAS_W * STATUS_CANVAS_H, sizeof(uint32_t));
    g_gfx.hud_pixels    = (uint32_t*)calloc(HUD_CANVAS_W * HUD_CANVAS_H, sizeof(uint32_t));
    if (!g_gfx.status_pixels || !g_gfx.hud_pixels) {
        gfxExit();
        return false;
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glBindTexture(GL_TEXTURE_2D, g_gfx.tex_status);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, STATUS_CANVAS_W, STATUS_CANVAS_H, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, g_gfx.status_pixels);

    glBindTexture(GL_TEXTURE_2D, g_gfx.tex_hud);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, HUD_CANVAS_W, HUD_CANVAS_H, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, g_gfx.hud_pixels);

    g_gfx.initialized = true;
    return true;
}

void gfxExit(void) {
    if (g_gfx.display != EGL_NO_DISPLAY) {
        if (g_gfx.tex_y) glDeleteTextures(1, &g_gfx.tex_y);
        if (g_gfx.tex_uv) glDeleteTextures(1, &g_gfx.tex_uv);
        if (g_gfx.tex_rgb) glDeleteTextures(1, &g_gfx.tex_rgb);
        if (g_gfx.tex_status) glDeleteTextures(1, &g_gfx.tex_status);
        if (g_gfx.tex_hud) glDeleteTextures(1, &g_gfx.tex_hud);
        if (g_gfx.vbo) glDeleteBuffers(1, &g_gfx.vbo);
        if (g_gfx.vao) glDeleteVertexArrays(1, &g_gfx.vao);
        if (g_gfx.prog_rgba) glDeleteProgram(g_gfx.prog_rgba);
        if (g_gfx.prog_nv12) glDeleteProgram(g_gfx.prog_nv12);

        eglMakeCurrent(g_gfx.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_gfx.context != EGL_NO_CONTEXT)
            eglDestroyContext(g_gfx.display, g_gfx.context);
        if (g_gfx.surface != EGL_NO_SURFACE)
            eglDestroySurface(g_gfx.display, g_gfx.surface);
        eglTerminate(g_gfx.display);
    }
    free(g_gfx.status_pixels);
    free(g_gfx.hud_pixels);
    memset(&g_gfx, 0, sizeof(g_gfx));
}

static void updateViewport(EGLint* out_w, EGLint* out_h) {
    EGLint w = 1920, h = 1080;
    eglQuerySurface(g_gfx.display, g_gfx.surface, EGL_WIDTH, &w);
    eglQuerySurface(g_gfx.display, g_gfx.surface, EGL_HEIGHT, &h);
    if (w <= 0) w = 1920;
    if (h <= 0) h = 1080;
    glViewport(0, 0, w, h);
    *out_w = w;
    *out_h = h;
}

static void ensureFrameTextures(uint16_t format, uint16_t w, uint16_t h) {
    bool is_nv12 = (format == S2D_FMT_NV12_RAW || format == S2D_FMT_H264);
    bool cur_nv12 = (g_gfx.frame_fmt == S2D_FMT_NV12_RAW || g_gfx.frame_fmt == S2D_FMT_H264);
    if (is_nv12 == cur_nv12 && g_gfx.frame_w == w && g_gfx.frame_h == h && g_gfx.frame_fmt != 0)
        return;

    g_gfx.frame_fmt = format;
    g_gfx.frame_w   = w;
    g_gfx.frame_h   = h;

    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    if (is_nv12) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glBindTexture(GL_TEXTURE_2D, g_gfx.tex_y);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);

        glBindTexture(GL_TEXTURE_2D, g_gfx.tex_uv);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, w / 2, h / 2, 0, GL_RG, GL_UNSIGNED_BYTE, NULL);
    } else if (format == S2D_FMT_RGB565_RAW) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glBindTexture(GL_TEXTURE_2D, g_gfx.tex_rgb);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB565, w, h, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
    }
}

static void updateHudTexture(const char* hud_text) {
    if (!hud_text) hud_text = "";
    if (strncmp(g_gfx.hud_cache, hud_text, sizeof(g_gfx.hud_cache)) == 0)
        return;
    snprintf(g_gfx.hud_cache, sizeof(g_gfx.hud_cache), "%s", hud_text);

    for (int i = 0; i < HUD_CANVAS_W * HUD_CANVAS_H; i++)
        g_gfx.hud_pixels[i] = 0xB8141010u;

    drawString(g_gfx.hud_pixels, HUD_CANVAS_W, HUD_CANVAS_H,
               8, 4, hud_text, 0xFF80F0E0u, 2);

    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glBindTexture(GL_TEXTURE_2D, g_gfx.tex_hud);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, HUD_CANVAS_W, HUD_CANVAS_H,
                    GL_RGBA, GL_UNSIGNED_BYTE, g_gfx.hud_pixels);
}

void gfxPresent(void) {
    if (!g_gfx.initialized)
        return;
    eglSwapBuffers(g_gfx.display, g_gfx.surface);
}

void gfxDrawVideoFrameDeferred(uint16_t format, uint16_t width, uint16_t height,
                               const uint8_t* plane0, uint32_t pitch0,
                               const uint8_t* plane1, uint32_t pitch1,
                               bool limited_range,
                               bool show_hud, const char* hud_text) {
    if (!g_gfx.initialized || !plane0 || width == 0 || height == 0)
        return;

    EGLint surf_w = 0, surf_h = 0;
    updateViewport(&surf_w, &surf_h);
    ensureFrameTextures(format, width, height);

    float frame_aspect = (float)width / (float)height;
    float surf_aspect  = (float)surf_w / (float)surf_h;
    float sx = 1.0f, sy = 1.0f;
    if (frame_aspect > surf_aspect)
        sy = surf_aspect / frame_aspect;
    else
        sx = frame_aspect / surf_aspect;

    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindVertexArray(g_gfx.vao);

    if (format == S2D_FMT_NV12_RAW || format == S2D_FMT_H264) {
        const uint8_t* uv_ptr = plane1 ? plane1 : (plane0 + (size_t)width * (size_t)height);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_gfx.tex_y);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, (pitch0 > width) ? (GLint)pitch0 : 0);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height,
                        GL_RED, GL_UNSIGNED_BYTE, plane0);

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, g_gfx.tex_uv);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, (pitch1 > width) ? (GLint)(pitch1 / 2u) : 0);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width / 2, height / 2,
                        GL_RG, GL_UNSIGNED_BYTE, uv_ptr);

        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

        glUseProgram(g_gfx.prog_nv12);
        glUniform2f(g_gfx.loc_nv12_scale, sx, sy);
        glUniform2f(g_gfx.loc_nv12_offset, 0.0f, 0.0f);
        glUniform1i(g_gfx.loc_nv12_y, 0);
        glUniform1i(g_gfx.loc_nv12_uv, 1);
        glUniform1i(g_gfx.loc_nv12_limited, limited_range ? 1 : 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    } else if (format == S2D_FMT_RGB565_RAW) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, (pitch0 > (uint32_t)width * 2u) ? (GLint)(pitch0 / 2u) : 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_gfx.tex_rgb);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height,
                        GL_RGB, GL_UNSIGNED_SHORT_5_6_5, plane0);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

        glUseProgram(g_gfx.prog_rgba);
        glUniform2f(g_gfx.loc_rgba_scale, sx, sy);
        glUniform2f(g_gfx.loc_rgba_offset, 0.0f, 0.0f);
        glUniform1i(g_gfx.loc_rgba_tex, 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    if (show_hud && hud_text && hud_text[0]) {
        updateHudTexture(hud_text);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_gfx.tex_hud);
        glUseProgram(g_gfx.prog_rgba);
        float hud_sx = (float)HUD_CANVAS_W / (float)surf_w;
        float hud_sy = (float)HUD_CANVAS_H / (float)surf_h;
        glUniform2f(g_gfx.loc_rgba_scale, hud_sx, hud_sy);
        glUniform2f(g_gfx.loc_rgba_offset, -1.0f + hud_sx + 0.02f, 1.0f - hud_sy - 0.03f);
        glUniform1i(g_gfx.loc_rgba_tex, 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisable(GL_BLEND);
    }
}

void gfxDrawVideoFrame(uint16_t format, uint16_t width, uint16_t height,
                       const uint8_t* plane0, uint32_t pitch0,
                       const uint8_t* plane1, uint32_t pitch1,
                       bool limited_range,
                       bool show_hud, const char* hud_text) {
    gfxDrawVideoFrameDeferred(format, width, height, plane0, pitch0,
                              plane1, pitch1, limited_range, show_hud, hud_text);
    gfxPresent();
}

void gfxDrawStatusScreen(const char* const* lines, int line_count) {
    if (!g_gfx.initialized)
        return;

    char combined[sizeof(g_gfx.status_cache)];
    size_t pos = 0;
    combined[0] = '\0';
    for (int i = 0; i < line_count; i++) {
        const char* line = lines[i] ? lines[i] : "";
        int n = snprintf(combined + pos, sizeof(combined) - pos, "%s\n", line);
        if (n > 0) pos += (size_t)n;
        if (pos >= sizeof(combined)) break;
    }

    if (strcmp(g_gfx.status_cache, combined) != 0) {
        snprintf(g_gfx.status_cache, sizeof(g_gfx.status_cache), "%s", combined);

        for (int y = 0; y < STATUS_CANVAS_H; y++) {
            uint32_t bg = (y < 44) ? 0xFF3A2418u : 0xFF1C1512u;
            for (int x = 0; x < STATUS_CANVAS_W; x++)
                g_gfx.status_pixels[y * STATUS_CANVAS_W + x] = bg;
        }
        for (int x = 0; x < STATUS_CANVAS_W; x++) {
            g_gfx.status_pixels[44 * STATUS_CANVAS_W + x] = 0xFFE09838u;
            g_gfx.status_pixels[45 * STATUS_CANVAS_W + x] = 0xFFE09838u;
        }

        for (int i = 0; i < line_count; i++) {
            if (!lines[i] || !lines[i][0]) continue;
            if (i == 0) {
                drawString(g_gfx.status_pixels, STATUS_CANVAS_W, STATUS_CANVAS_H,
                           24, 14, lines[i], 0xFFFFFFFFu, 2);
            } else {
                uint32_t col = 0xFFD8D8D8u;
                if (strncmp(lines[i], "USB:", 4) == 0 || strncmp(lines[i], "TCP:", 4) == 0)
                    col = 0xFF90F0A0u;
                else if (strncmp(lines[i], "Hotkey", 6) == 0 || strncmp(lines[i], "Exit", 4) == 0)
                    col = 0xFF80D0FFu;
                drawString(g_gfx.status_pixels, STATUS_CANVAS_W, STATUS_CANVAS_H,
                           24, 64 + (i - 1) * 20, lines[i], col, 1);
            }
        }

        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glBindTexture(GL_TEXTURE_2D, g_gfx.tex_status);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, STATUS_CANVAS_W, STATUS_CANVAS_H,
                        GL_RGBA, GL_UNSIGNED_BYTE, g_gfx.status_pixels);
    }

    EGLint surf_w = 0, surf_h = 0;
    updateViewport(&surf_w, &surf_h);
    glDisable(GL_BLEND);
    glClearColor(0.07f, 0.08f, 0.11f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindVertexArray(g_gfx.vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_gfx.tex_status);
    glUseProgram(g_gfx.prog_rgba);
    glUniform2f(g_gfx.loc_rgba_scale, 1.0f, 1.0f);
    glUniform2f(g_gfx.loc_rgba_offset, 0.0f, 0.0f);
    glUniform1i(g_gfx.loc_rgba_tex, 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    eglSwapBuffers(g_gfx.display, g_gfx.surface);
}
