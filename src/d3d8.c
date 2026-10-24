// Direct3D 8 emulation on OpenGL ES 2 / WebGL.
#include "host.h"
#include "netplay.h"
#include "gl.h"
#include "coop.h"
#include <SDL.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include <stdio.h>
#include <stdlib.h>

#ifndef __EMSCRIPTEN__
#define GL_DEF(n) n##_fn *p_##n;
GL_FUNCS(GL_DEF)
void (GL_APIENTRY *p_glClearDepthf)(GLfloat);
static void (GL_APIENTRY *p_glClearDepth)(double);
static void GL_APIENTRY clear_depth_compat(GLfloat d) { p_glClearDepth(d); }
int gl_load_all(void) {
    int ok = 1;
#define GL_LOAD(n) p_##n = (n##_fn *)SDL_GL_GetProcAddress(#n); if (!p_##n) { host_log("missing GL function %s\n", #n); ok = 0; }
    GL_FUNCS(GL_LOAD)
    p_glClearDepthf = (void (GL_APIENTRY *)(GLfloat))SDL_GL_GetProcAddress("glClearDepthf");
    if (!p_glClearDepthf) {
        p_glClearDepth = (void (GL_APIENTRY *)(double))SDL_GL_GetProcAddress("glClearDepth");
        p_glClearDepthf = clear_depth_compat;
    }
    return ok;
}
#endif

// ---------------------------------------------------------------- context / present
extern SDL_Window *g_window;
static SDL_GLContext g_ctx;
static int gl_is_es = 1;
static GLuint present_prog, present_vbo, gamma_tex, overlay_prog, white_tex;
static GLint overlay_u_tex, overlay_u_color;
static GLint present_u_tex, present_u_gamma, present_u_usegamma;
static int use_gamma;
static int vp_x, vp_y, vp_w, vp_h;      // letterbox in window coordinates

static GLuint compile_shader(GLenum type, const char *body) {
    char src[16384];
    if (gl_is_es) snprintf(src, sizeof src, "#version 100\nprecision mediump float;\n%s", body);
    else snprintf(src, sizeof src, "#version 120\n#define lowp\n#define mediump\n#define highp\n%s", body);
    GLuint s = glCreateShader(type);
    const char *p = src;
    glShaderSource(s, 1, &p, NULL);
    glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096]; glGetShaderInfoLog(s, sizeof log, NULL, log);
        host_log("shader compile failed: %s\n---\n%s\n", log, src);
    }
    return s;
}
static GLuint link_program(const char *vs, const char *fs) {
    GLuint p = glCreateProgram();
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs), f = compile_shader(GL_FRAGMENT_SHADER, fs);
    glAttachShader(p, v); glAttachShader(p, f);
    glBindAttribLocation(p, 0, "a_pos"); glBindAttribLocation(p, 1, "a_col");
    glBindAttribLocation(p, 2, "a_spec"); glBindAttribLocation(p, 3, "a_uv0");
    glBindAttribLocation(p, 4, "a_uv1");
    glLinkProgram(p);
    GLint ok; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[4096]; glGetProgramInfoLog(p, sizeof log, NULL, log); host_log("link failed: %s\n", log); }
    glDeleteShader(v); glDeleteShader(f);
    return p;
}

void gfx_window_created(SDL_Window *w) {
    g_ctx = SDL_GL_CreateContext(w);
    if (!g_ctx) {
        host_log("GLES2 context failed (%s), trying desktop GL 2.1\n", SDL_GetError());
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        g_ctx = SDL_GL_CreateContext(w);
        gl_is_es = 0;
    }
    if (!g_ctx) host_fatal("cannot create GL context: %s", SDL_GetError());
    SDL_GL_MakeCurrent(w, g_ctx);
    if (!GL_LOAD_ALL()) host_fatal("GL functions missing");
    const char *ver = (const char *)glGetString(GL_VERSION);
    host_log("GL: %s / %s\n", ver, (const char *)glGetString(GL_RENDERER));
    if (ver && !strstr(ver, "OpenGL ES") && !strstr(ver, "WebGL")) gl_is_es = 0;
#ifndef __EMSCRIPTEN__
    SDL_GL_SetSwapInterval(1);
#endif
    present_prog = link_program(
        "attribute vec4 a_pos; varying vec2 v_uv;\n"
        "void main() { gl_Position = vec4(a_pos.xy, 0.0, 1.0); v_uv = a_pos.zw; }\n",
        "varying vec2 v_uv; uniform sampler2D u_tex; uniform sampler2D u_gamma; uniform float u_usegamma;\n"
        "void main() { vec4 c = texture2D(u_tex, v_uv);\n"
        "  if (u_usegamma > 0.5) { c.r = texture2D(u_gamma, vec2(c.r * 255.0 / 256.0 + 0.5 / 256.0, 0.5)).r;\n"
        "    c.g = texture2D(u_gamma, vec2(c.g * 255.0 / 256.0 + 0.5 / 256.0, 0.5)).g;\n"
        "    c.b = texture2D(u_gamma, vec2(c.b * 255.0 / 256.0 + 0.5 / 256.0, 0.5)).b; }\n"
        "  gl_FragColor = vec4(c.rgb, 1.0); }\n");
    present_u_tex = glGetUniformLocation(present_prog, "u_tex");
    present_u_gamma = glGetUniformLocation(present_prog, "u_gamma");
    present_u_usegamma = glGetUniformLocation(present_prog, "u_usegamma");
    overlay_prog = link_program(
        "attribute vec4 a_pos; varying vec2 v_uv;\n"
        "void main() { gl_Position = vec4(a_pos.xy, 0.0, 1.0); v_uv = a_pos.zw; }\n",
        "varying vec2 v_uv; uniform sampler2D u_tex; uniform vec4 u_color;\n"
        "void main() { gl_FragColor = texture2D(u_tex, v_uv) * u_color; }\n");
    overlay_u_tex = glGetUniformLocation(overlay_prog, "u_tex");
    overlay_u_color = glGetUniformLocation(overlay_prog, "u_color");
    {
        static const uint8_t white[4] = { 255, 255, 255, 255 };
        glGenTextures(1, &white_tex);
        glBindTexture(GL_TEXTURE_2D, white_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    glGenBuffers(1, &present_vbo);
    glGenTextures(1, &gamma_tex);
    glBindTexture(GL_TEXTURE_2D, gamma_tex);
    uint8_t ident[256 * 4];
    for (int i = 0; i < 256; i++) { ident[i * 4] = ident[i * 4 + 1] = ident[i * 4 + 2] = (uint8_t)i; ident[i * 4 + 3] = 255; }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, ident);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

// ---------------------------------------------------------------- objects
enum { T_D3D = 1, T_DEV, T_TEX, T_SURF, T_VB, T_IB };
typedef struct Tex Tex;
typedef struct Surf {
    int type, ref; uint32_t g;
    int kind;                 // 0 image, 1 texture level, 2 backbuffer, 3 depth, 4 render target
    uint32_t fmt, w, h, pitch, pool, usage;
    uint32_t gbuf;            // guest memory pixels (persistent)
    Tex *tex; int level;
    GLuint rb;                // depth renderbuffer
} Surf;
struct Tex {
    int type, ref; uint32_t g;
    uint32_t fmt, w, h, levels, usage, pool;
    Surf *lv[16];
    GLuint gl; int dirty, gl_init, gl_w, gl_h;
    GLuint fbo; int rendered;
    int st_min, st_mag, st_u, st_v;
};
typedef struct Buf {
    int type, ref; uint32_t g;
    uint32_t len, usage, fmt, pool, gbuf;
} Buf;

#define MAXOBJ 65536
static void *objs[MAXOBJ];
static int obj_free_hint = 1;
static uint32_t vt_d3d, vt_dev, vt_tex, vt_surf, vt_vb, vt_ib;

static uint32_t make_obj(void *o, uint32_t vt) {
    int i = obj_free_hint;
    for (int n = 0; n < MAXOBJ; n++, i = (i + 1) % MAXOBJ) if (i && !objs[i]) break;
    if (objs[i] || !i) host_fatal("out of COM objects");
    obj_free_hint = i + 1;
    objs[i] = o;
    uint32_t g = com_new(vt, 16);
    W32(g + 4, (uint32_t)i);
    W32(g + 8, 0xD3D00000u);
    ((int *)o)[2] = (int)g;   // g field (after type, ref)
    return g;
}
static void *get_obj(uint32_t g, int type) {
    if (!g) return NULL;
    uint32_t i = R32(g + 4);
    if (i >= MAXOBJ || !objs[i]) { host_log("d3d: bad object %08x\n", g); return NULL; }
    if (*(int *)objs[i] != type && type) { host_log("d3d: object %08x type %d != %d\n", g, *(int *)objs[i], type); return NULL; }
    return objs[i];
}
static void free_obj(uint32_t g) {
    uint32_t i = R32(g + 4);
    if (i < MAXOBJ) objs[i] = NULL;
    if (i < (uint32_t)obj_free_hint) obj_free_hint = (int)i;
    W32(g, 0);
    heap_free(g);
}

// ---------------------------------------------------------------- formats
#define FMT_R8G8B8 20
#define FMT_A8R8G8B8 21
#define FMT_X8R8G8B8 22
#define FMT_R5G6B5 23
#define FMT_X1R5G5B5 24
#define FMT_A1R5G5B5 25
#define FMT_A4R4G4B4 26
#define FMT_R3G3B2 27
#define FMT_A8 28
#define FMT_X4R4G4B4 30
#define FMT_P8 41
#define FMT_L8 50
#define FMT_A8L8 51
#define FMT_D16L 70
#define FMT_D32 71
#define FMT_D24S8 75
#define FMT_D24X8 77
#define FMT_D16 80
#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define FMT_DXT1 FOURCC('D', 'X', 'T', '1')
#define FMT_DXT2 FOURCC('D', 'X', 'T', '2')
#define FMT_DXT3 FOURCC('D', 'X', 'T', '3')
#define FMT_DXT4 FOURCC('D', 'X', 'T', '4')
#define FMT_DXT5 FOURCC('D', 'X', 'T', '5')

static int is_dxt(uint32_t f) { return f == FMT_DXT1 || f == FMT_DXT2 || f == FMT_DXT3 || f == FMT_DXT4 || f == FMT_DXT5; }
static uint32_t fmt_bpp(uint32_t f) {
    switch (f) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_D32: case FMT_D24S8: case FMT_D24X8: return 4;
    case FMT_R8G8B8: return 3;
    case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5: case FMT_A4R4G4B4: case FMT_X4R4G4B4:
    case FMT_A8L8: case FMT_D16: case FMT_D16L: return 2;
    case FMT_R3G3B2: case FMT_A8: case FMT_P8: case FMT_L8: return 1;
    }
    return 4;
}
static uint32_t fmt_pitch(uint32_t f, uint32_t w) {
    if (f == FMT_DXT1) return ((w + 3) / 4) * 8;
    if (is_dxt(f)) return ((w + 3) / 4) * 16;
    return w * fmt_bpp(f);
}
static uint32_t fmt_rows(uint32_t f, uint32_t h) { return is_dxt(f) ? (h + 3) / 4 : h; }
static const char *fmt_name(uint32_t f) {
    static char b[16];
    if (f > 0xffff) { memcpy(b, &f, 4); b[4] = 0; return b; }
    snprintf(b, sizeof b, "%u", f);
    return b;
}

static void c565(uint16_t c, uint8_t *o) {
    o[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((c & 31) * 255 / 31);
}
static void dxt_color_block(const uint8_t *b, uint8_t out[16][4], int dxt1) {
    uint16_t c0 = b[0] | (b[1] << 8), c1 = b[2] | (b[3] << 8);
    uint8_t p[4][4];
    c565(c0, p[0]); c565(c1, p[1]); p[0][3] = p[1][3] = 255;
    if (c0 > c1 || !dxt1) {
        for (int k = 0; k < 3; k++) { p[2][k] = (uint8_t)((2 * p[0][k] + p[1][k]) / 3); p[3][k] = (uint8_t)((p[0][k] + 2 * p[1][k]) / 3); }
        p[2][3] = p[3][3] = 255;
    } else {
        for (int k = 0; k < 3; k++) { p[2][k] = (uint8_t)((p[0][k] + p[1][k]) / 2); p[3][k] = 0; }
        p[2][3] = 255; p[3][3] = 0;
    }
    uint32_t idx = b[4] | (b[5] << 8) | (b[6] << 16) | ((uint32_t)b[7] << 24);
    for (int i = 0; i < 16; i++) memcpy(out[i], p[(idx >> (2 * i)) & 3], 4);
}

// convert surface pixels to RGBA8
static void to_rgba(uint32_t f, const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h, uint8_t *dst) {
    if (is_dxt(f)) {
        for (uint32_t by = 0; by < (h + 3) / 4; by++)
            for (uint32_t bx = 0; bx < (w + 3) / 4; bx++) {
                const uint8_t *b = src + by * pitch + bx * (f == FMT_DXT1 ? 8 : 16);
                uint8_t px[16][4];
                if (f == FMT_DXT1) dxt_color_block(b, px, 1);
                else {
                    dxt_color_block(b + 8, px, 0);
                    if (f == FMT_DXT2 || f == FMT_DXT3) {
                        for (int i = 0; i < 16; i++) { int a = (b[i / 2] >> ((i & 1) * 4)) & 15; px[i][3] = (uint8_t)(a * 17); }
                    } else {
                        uint8_t a[8]; a[0] = b[0]; a[1] = b[1];
                        if (a[0] > a[1]) for (int i = 0; i < 6; i++) a[2 + i] = (uint8_t)(((6 - i) * a[0] + (1 + i) * a[1]) / 7);
                        else { for (int i = 0; i < 4; i++) a[2 + i] = (uint8_t)(((4 - i) * a[0] + (1 + i) * a[1]) / 5); a[6] = 0; a[7] = 255; }
                        uint64_t bits = 0;
                        for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
                        for (int i = 0; i < 16; i++) px[i][3] = a[(bits >> (3 * i)) & 7];
                    }
                }
                for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
                    uint32_t X = bx * 4 + x, Y = by * 4 + y;
                    if (X < w && Y < h) memcpy(dst + (Y * w + X) * 4, px[y * 4 + x], 4);
                }
            }
        return;
    }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = src + y * pitch;
        uint8_t *d = dst + y * w * 4;
        switch (f) {
        case FMT_A8R8G8B8:
            for (uint32_t x = 0; x < w; x++, s += 4, d += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3]; }
            break;
        case FMT_X8R8G8B8:
            for (uint32_t x = 0; x < w; x++, s += 4, d += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255; }
            break;
        case FMT_R8G8B8:
            for (uint32_t x = 0; x < w; x++, s += 3, d += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255; }
            break;
        case FMT_R5G6B5:
            for (uint32_t x = 0; x < w; x++, s += 2, d += 4) { c565((uint16_t)(s[0] | (s[1] << 8)), d); d[3] = 255; }
            break;
        case FMT_X1R5G5B5: case FMT_A1R5G5B5:
            for (uint32_t x = 0; x < w; x++, s += 2, d += 4) {
                uint16_t c = (uint16_t)(s[0] | (s[1] << 8));
                d[0] = (uint8_t)(((c >> 10) & 31) * 255 / 31); d[1] = (uint8_t)(((c >> 5) & 31) * 255 / 31); d[2] = (uint8_t)((c & 31) * 255 / 31);
                d[3] = (f == FMT_X1R5G5B5 || (c & 0x8000)) ? 255 : 0;
            }
            break;
        case FMT_A4R4G4B4: case FMT_X4R4G4B4:
            for (uint32_t x = 0; x < w; x++, s += 2, d += 4) {
                uint16_t c = (uint16_t)(s[0] | (s[1] << 8));
                d[0] = (uint8_t)(((c >> 8) & 15) * 17); d[1] = (uint8_t)(((c >> 4) & 15) * 17); d[2] = (uint8_t)((c & 15) * 17);
                d[3] = f == FMT_X4R4G4B4 ? 255 : (uint8_t)(((c >> 12) & 15) * 17);
            }
            break;
        case FMT_A8:
            for (uint32_t x = 0; x < w; x++, s++, d += 4) { d[0] = d[1] = d[2] = 255; d[3] = s[0]; }
            break;
        case FMT_L8: case FMT_P8:
            for (uint32_t x = 0; x < w; x++, s++, d += 4) { d[0] = d[1] = d[2] = s[0]; d[3] = 255; }
            break;
        case FMT_A8L8:
            for (uint32_t x = 0; x < w; x++, s += 2, d += 4) { d[0] = d[1] = d[2] = s[0]; d[3] = s[1]; }
            break;
        case FMT_R3G3B2:
            for (uint32_t x = 0; x < w; x++, s++, d += 4) { d[0] = (uint8_t)((s[0] >> 5) * 255 / 7); d[1] = (uint8_t)(((s[0] >> 2) & 7) * 255 / 7); d[2] = (uint8_t)((s[0] & 3) * 85); d[3] = 255; }
            break;
        default:
            memset(d, 255, w * 4);
        }
    }
}
// convert RGBA8 back to a surface format (used for back buffer reads)
static void from_rgba(uint32_t f, const uint8_t *src, uint32_t w, uint32_t h, uint8_t *dst, uint32_t pitch) {
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = src + y * w * 4;
        uint8_t *d = dst + y * pitch;
        for (uint32_t x = 0; x < w; x++, s += 4) {
            switch (f) {
            case FMT_A8R8G8B8: case FMT_X8R8G8B8: d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = f == FMT_X8R8G8B8 ? 255 : s[3]; d += 4; break;
            case FMT_R5G6B5: { uint16_t c = (uint16_t)(((s[0] >> 3) << 11) | ((s[1] >> 2) << 5) | (s[2] >> 3)); d[0] = (uint8_t)c; d[1] = (uint8_t)(c >> 8); d += 2; break; }
            case FMT_X1R5G5B5: case FMT_A1R5G5B5: { uint16_t c = (uint16_t)(0x8000 | ((s[0] >> 3) << 10) | ((s[1] >> 3) << 5) | (s[2] >> 3)); d[0] = (uint8_t)c; d[1] = (uint8_t)(c >> 8); d += 2; break; }
            default: d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3]; d += 4; break;
            }
        }
    }
}

// ---------------------------------------------------------------- device state
typedef struct {
    float m[16];
} Mat;
static struct {
    int type, ref; uint32_t g;
    uint32_t bb_w, bb_h, bb_fmt, autodepth, depth_fmt;
    Surf *bb, *depth, *cur_rt, *cur_ds;
    GLuint fbo, fbo_tex, fbo_rb;
    uint32_t rs[256];
    uint32_t tss[8][32];
    uint32_t tex[8];          // guest texture objects
    Mat world, view, proj;
    uint32_t vp[4]; float vp_minz, vp_maxz;
    uint32_t fvf;
    uint32_t stream_vb, stream_stride, ib, base_vertex;
    uint32_t material[17];
    GLuint stream_buf, index_buf, blit_tex;
    int in_scene;
    uint32_t frames;
} D;
static uint32_t g_d3d;      // IDirect3D8 object

static Mat ident_mat(void) { Mat m; memset(&m, 0, sizeof m); m.m[0] = m.m[5] = m.m[10] = m.m[15] = 1; return m; }
static Mat mat_mul(const Mat *a, const Mat *b) {   // row-vector convention: result = a*b
    Mat r;
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
        float s = 0;
        for (int k = 0; k < 4; k++) s += a->m[i * 4 + k] * b->m[k * 4 + j];
        r.m[i * 4 + j] = s;
    }
    return r;
}

static void reset_states(void) {
    memset(D.rs, 0, sizeof D.rs);
    D.rs[7] = D.autodepth ? 1 : 0;   // ZENABLE
    D.rs[8] = 3;    // FILLMODE solid
    D.rs[9] = 2;    // SHADEMODE gouraud
    D.rs[14] = 1;   // ZWRITEENABLE
    D.rs[19] = 2;   // SRCBLEND one
    D.rs[20] = 1;   // DESTBLEND zero
    D.rs[22] = 3;   // CULLMODE ccw
    D.rs[23] = 4;   // ZFUNC lessequal
    D.rs[25] = 8;   // ALPHAFUNC always
    D.rs[60] = 0xffffffffu;  // TEXTUREFACTOR
    D.rs[137] = 1;  // LIGHTING
    D.rs[141] = 1;  // COLORVERTEX
    D.rs[171] = 1;  // BLENDOP add
    for (int s = 0; s < 8; s++) {
        memset(D.tss[s], 0, sizeof D.tss[s]);
        D.tss[s][1] = s == 0 ? 4 : 1; D.tss[s][2] = 2; D.tss[s][3] = 1;
        D.tss[s][4] = s == 0 ? 2 : 1; D.tss[s][5] = 2; D.tss[s][6] = 1;
        D.tss[s][11] = (uint32_t)s; D.tss[s][13] = 1; D.tss[s][14] = 1;
        D.tss[s][16] = 1; D.tss[s][17] = 1; D.tss[s][18] = 0;
    }
    D.world = D.view = D.proj = ident_mat();
}

// ---------------------------------------------------------------- shader cache
typedef struct {
    uint8_t cop[2], ca1[2], ca2[2], aop[2], aa1[2], aa2[2], hastex[2], uvi[2];
    uint8_t afunc, spec, rhw, fog;
} Key;
typedef struct { Key k; GLuint prog; GLint u_wvp, u_rt, u_off, u_t0, u_t1, u_tf, u_aref, u_fogc; } Prog;
static Prog progs[256];
static int nprogs;

static void arg_expr(char *o, int a, int stage) {
    int base = a & 15;
    const char *e;
    switch (base) {
    case 0: e = "v_col"; break;
    case 1: e = stage == 0 ? "v_col" : "cur"; break;
    case 2: e = "tex"; break;
    case 3: e = "u_tf"; break;
    case 4: e = "v_spec"; break;
    default: e = "vec4(0.0)"; break;
    }
    char t[64];
    if (a & 0x20) snprintf(t, sizeof t, "vec4(%s.a)", e); else snprintf(t, sizeof t, "%s", e);
    if (a & 0x10) snprintf(o, 80, "(vec4(1.0) - %s)", t); else snprintf(o, 80, "%s", t);
}
static void op_expr(char *o, int op, const char *a1, const char *a2) {
    switch (op) {
    case 2: sprintf(o, "%s", a1); break;
    case 3: sprintf(o, "%s", a2); break;
    case 4: sprintf(o, "%s * %s", a1, a2); break;
    case 5: sprintf(o, "%s * %s * 2.0", a1, a2); break;
    case 6: sprintf(o, "%s * %s * 4.0", a1, a2); break;
    case 7: sprintf(o, "%s + %s", a1, a2); break;
    case 8: sprintf(o, "%s + %s - vec4(0.5)", a1, a2); break;
    case 9: sprintf(o, "(%s + %s - vec4(0.5)) * 2.0", a1, a2); break;
    case 10: sprintf(o, "%s - %s", a1, a2); break;
    case 11: sprintf(o, "%s + %s - %s * %s", a1, a2, a1, a2); break;
    case 12: sprintf(o, "mix(%s, %s, v_col.a)", a2, a1); break;
    case 13: sprintf(o, "mix(%s, %s, tex.a)", a2, a1); break;
    case 14: sprintf(o, "mix(%s, %s, u_tf.a)", a2, a1); break;
    case 15: sprintf(o, "%s + %s * (1.0 - tex.a)", a1, a2); break;
    case 16: sprintf(o, "mix(%s, %s, cur.a)", a2, a1); break;
    case 18: sprintf(o, "%s + %s.a * %s", a1, a1, a2); break;
    case 19: sprintf(o, "%s * %s + vec4(%s.a)", a1, a2, a1); break;
    case 20: sprintf(o, "(1.0 - %s.a) * %s + %s", a1, a2, a1); break;
    case 21: sprintf(o, "(vec4(1.0) - %s) * %s + vec4(%s.a)", a1, a2, a1); break;
    case 24: sprintf(o, "vec4(dot((%s.rgb - 0.5) * 2.0, (%s.rgb - 0.5) * 2.0))", a1, a2); break;
    default: sprintf(o, "%s", a1); break;
    }
}

static Prog *get_prog(const Key *k) {
    for (int i = 0; i < nprogs; i++) if (!memcmp(&progs[i].k, k, sizeof *k)) return &progs[i];
    if (nprogs >= 256) nprogs = 0;
    Prog *p = &progs[nprogs++];
    p->k = *k;
    char vs[4096], fs[8192];
    snprintf(vs, sizeof vs,
        "attribute vec4 a_pos; attribute vec4 a_col; attribute vec4 a_spec; attribute vec2 a_uv0; attribute vec2 a_uv1;\n"
        "uniform mat4 u_wvp; uniform vec4 u_rt; uniform vec4 u_off;\n"
        "varying vec4 v_col; varying vec4 v_spec; varying vec2 v_uv0; varying vec2 v_uv1; varying float v_fog;\n"
        "void main() {\n"
        "%s"
        "  v_col = a_col.bgra; v_spec = a_spec.bgra; v_fog = a_spec.a;\n"
        "  v_uv0 = %s; v_uv1 = %s;\n"
        "}\n",
        k->rhw ?
        "  float w = (a_pos.w > 0.0) ? 1.0 / a_pos.w : 1.0;\n"
        "  vec2 ndc = vec2((a_pos.x + 0.5) * u_rt.z - 1.0, (a_pos.y + 0.5) * u_rt.w - 1.0);\n"
        "  gl_Position = vec4(ndc * w, (a_pos.z * 2.0 - 1.0) * w, w);\n" :
        "  vec4 p = u_wvp * vec4(a_pos.xyz, 1.0);\n"
        "  p.y = -p.y; p.z = p.z * 2.0 - p.w; p.xy += u_off.xy * p.w;\n"
        "  gl_Position = p;\n",
        k->uvi[0] ? "a_uv1" : "a_uv0", k->uvi[1] ? "a_uv1" : "a_uv0");
    char body[6144] = "";
    char a1[80], a2[80], c[256], a[256];
    for (int s = 0; s < 2; s++) {
        if (k->cop[s] == 1) break;   // disabled
        char line[1024];
        snprintf(line, sizeof line, "  tex = %s;\n", k->hastex[s] ? (s == 0 ? "texture2D(u_t0, v_uv0)" : "texture2D(u_t1, v_uv1)") : "vec4(1.0)");
        strcat(body, line);
        arg_expr(a1, k->ca1[s], s); arg_expr(a2, k->ca2[s], s);
        op_expr(c, k->cop[s], a1, a2);
        if (k->aop[s] == 1) snprintf(a, sizeof a, "%s", s == 0 ? "v_col" : "cur");
        else { arg_expr(a1, k->aa1[s], s); arg_expr(a2, k->aa2[s], s); op_expr(a, k->aop[s], a1, a2); }
        snprintf(line, sizeof line, "  cur = clamp(vec4((%s).rgb, (%s).a), 0.0, 1.0);\n", c, a);
        strcat(body, line);
    }
    const char *at = "";
    switch (k->afunc) {
    case 1: at = "  discard;\n"; break;
    case 2: at = "  if (!(av < u_aref)) discard;\n"; break;
    case 3: at = "  if (!(av == u_aref)) discard;\n"; break;
    case 4: at = "  if (!(av <= u_aref)) discard;\n"; break;
    case 5: at = "  if (!(av > u_aref)) discard;\n"; break;
    case 6: at = "  if (!(av != u_aref)) discard;\n"; break;
    case 7: at = "  if (!(av >= u_aref)) discard;\n"; break;
    }
    snprintf(fs, sizeof fs,
        "varying vec4 v_col; varying vec4 v_spec; varying vec2 v_uv0; varying vec2 v_uv1; varying float v_fog;\n"
        "uniform sampler2D u_t0; uniform sampler2D u_t1; uniform vec4 u_tf; uniform float u_aref; uniform vec4 u_fogc;\n"
        "void main() {\n"
        "  vec4 cur = v_col; vec4 tex = vec4(1.0);\n"
        "%s"
        "%s"
        "  float av = floor(cur.a * 255.0 + 0.5);\n"
        "%s"
        "%s"
        "  gl_FragColor = cur;\n"
        "}\n",
        body,
        k->spec ? "  cur.rgb = clamp(cur.rgb + v_spec.rgb, 0.0, 1.0);\n" : "",
        at,
        k->fog ? "  cur.rgb = mix(u_fogc.rgb, cur.rgb, v_fog);\n" : "");
    p->prog = link_program(vs, fs);
    p->u_wvp = glGetUniformLocation(p->prog, "u_wvp");
    p->u_rt = glGetUniformLocation(p->prog, "u_rt");
    p->u_off = glGetUniformLocation(p->prog, "u_off");
    p->u_t0 = glGetUniformLocation(p->prog, "u_t0");
    p->u_t1 = glGetUniformLocation(p->prog, "u_t1");
    p->u_tf = glGetUniformLocation(p->prog, "u_tf");
    p->u_aref = glGetUniformLocation(p->prog, "u_aref");
    p->u_fogc = glGetUniformLocation(p->prog, "u_fogc");
    return p;
}

// ---------------------------------------------------------------- textures
static int is_pow2(uint32_t v) { return v && !(v & (v - 1)); }

static void tex_upload(Tex *t) {
    Surf *s = t->lv[0];
    if (!s || !s->gbuf) return;
    if (!t->gl) glGenTextures(1, &t->gl);
    glBindTexture(GL_TEXTURE_2D, t->gl);
    uint8_t *rgba = malloc((size_t)t->w * t->h * 4);
    to_rgba(t->fmt, G + s->gbuf, s->pitch, t->w, t->h, rgba);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (t->gl_init && t->gl_w == (int)t->w && t->gl_h == (int)t->h)
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    else {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, t->w, t->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        t->gl_init = 1; t->gl_w = t->w; t->gl_h = t->h;
        t->st_min = t->st_mag = t->st_u = t->st_v = -1;
    }
    free(rgba);
    t->dirty = 0;
}

static void tex_bind(int unit, Tex *t, int stage) {
    glActiveTexture(GL_TEXTURE0 + unit);
    if (!t) { glBindTexture(GL_TEXTURE_2D, 0); return; }
    if (t->dirty || (!t->gl && !t->fbo)) tex_upload(t);
    glBindTexture(GL_TEXTURE_2D, t->gl);
    int npot = !is_pow2(t->w) || !is_pow2(t->h);
    int mag = D.tss[stage][16] >= 2 ? GL_LINEAR : GL_NEAREST;
    int min = D.tss[stage][17] >= 2 ? GL_LINEAR : GL_NEAREST;
    int u = npot ? GL_CLAMP_TO_EDGE : D.tss[stage][13] == 3 || D.tss[stage][13] == 4 ? GL_CLAMP_TO_EDGE : D.tss[stage][13] == 2 ? GL_MIRRORED_REPEAT : GL_REPEAT;
    int v = npot ? GL_CLAMP_TO_EDGE : D.tss[stage][14] == 3 || D.tss[stage][14] == 4 ? GL_CLAMP_TO_EDGE : D.tss[stage][14] == 2 ? GL_MIRRORED_REPEAT : GL_REPEAT;
    if (t->st_min != min) { glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min); t->st_min = min; }
    if (t->st_mag != mag) { glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag); t->st_mag = mag; }
    if (t->st_u != u) { glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, u); t->st_u = u; }
    if (t->st_v != v) { glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, v); t->st_v = v; }
}

static Surf *new_surf(int kind, uint32_t fmt, uint32_t w, uint32_t h, int alloc) {
    Surf *s = calloc(1, sizeof *s);
    s->type = T_SURF; s->ref = 1; s->kind = kind; s->fmt = fmt; s->w = w; s->h = h;
    s->pitch = fmt_pitch(fmt, w);
    if (alloc) {
        uint32_t n = s->pitch * fmt_rows(fmt, h);
        s->gbuf = heap_alloc(n ? n : 16);
        if (!s->gbuf) host_fatal("out of guest memory for surface %ux%u", w, h);
        (COW(s->gbuf, (uint32_t)(n)), memset(G + s->gbuf, 0, n));
    }
    make_obj(s, vt_surf);
    return s;
}

// ---------------------------------------------------------------- render target binding
static void bind_rt(void) {
    Surf *rt = D.cur_rt;
    if (!rt || rt->kind == 2) {
        glBindFramebuffer(GL_FRAMEBUFFER, D.fbo);
        return;
    }
    if (rt->kind == 1 && rt->tex) {
        Tex *t = rt->tex;
        if (!t->fbo) {
            if (!t->gl || !t->gl_init) {
                if (!t->gl) glGenTextures(1, &t->gl);
                glBindTexture(GL_TEXTURE_2D, t->gl);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, t->w, t->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
                t->gl_init = 1; t->gl_w = t->w; t->gl_h = t->h; t->st_min = -1; t->st_mag = -1; t->st_u = -1; t->st_v = -1;
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            }
            glGenFramebuffers(1, &t->fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl, 0);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
        GLuint rb = (D.cur_ds && D.cur_ds->w >= t->w && D.cur_ds->h >= t->h) ? D.cur_ds->rb : 0;
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
        t->rendered = 1; t->dirty = 0;
        return;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, D.fbo);
}
static void rt_size(uint32_t *w, uint32_t *h) {
    if (D.cur_rt && D.cur_rt->kind == 1) { *w = D.cur_rt->w; *h = D.cur_rt->h; }
    else { *w = D.bb_w; *h = D.bb_h; }
}

// Multi-view (per-player cameras in co-op): each player's view is rendered separately and captured into its
// own texture at Present; the window then shows them as a grid (the host page crops its own cell, guests crop
// theirs from the video stream). view_grid is the number of columns (1 = normal single view).
static void save_bmp(const char *path, const uint8_t *rgba, int w, int h);
static int list_has(const char *spec, unsigned v);
static int view_grid = 1;
static GLuint view_tex[4];
static int view_have[4];

static void clear_window(int dw, int dh) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, dw, dh);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
    glColorMask(1, 1, 1, 1);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}

// draw a back-buffer-sized texture letterboxed into the window rectangle (x, y, w, h) (window coordinates);
// returns the picture's rectangle in *r (used for mouse mapping)
static void draw_view(GLuint tex, int x, int y, int w, int h, int ww, int wh, int dw, int dh, int r[4]) {
    float sx = (float)w / D.bb_w, sy = (float)h / D.bb_h, sc = sx < sy ? sx : sy;
    int pw = (int)(D.bb_w * sc), ph = (int)(D.bb_h * sc), px = x + (w - pw) / 2, py = y + (h - ph) / 2;
    if (r) { r[0] = px; r[1] = py; r[2] = pw; r[3] = ph; }
    float rx = (float)dw / ww, ry = (float)dh / wh;
    glViewport((int)(px * rx), (int)((wh - py - ph) * ry), (int)(pw * rx), (int)(ph * ry));
    glUseProgram(present_prog);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, gamma_tex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    int filt = (pw % D.bb_w == 0 && ph % D.bb_h == 0) ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
    glUniform1i(present_u_tex, 0);
    glUniform1i(present_u_gamma, 1);
    glUniform1f(present_u_usegamma, use_gamma ? 1.0f : 0.0f);
    // FBO rows are stored top-down (D3D order) -> flip v
    float q[] = { -1, -1, 0, 1,  1, -1, 1, 1,  -1, 1, 0, 0,  1, 1, 1, 0 };
    glBindBuffer(GL_ARRAY_BUFFER, present_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
    for (int i = 1; i < 5; i++) glDisableVertexAttribArray(i);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void present_to_window(void) {
    int ww, wh, dw, dh, r[4];
    SDL_GetWindowSize(g_window, &ww, &wh);
    SDL_GL_GetDrawableSize(g_window, &dw, &dh);
    clear_window(dw, dh);
    draw_view(D.fbo_tex, 0, 0, ww, wh, ww, wh, dw, dh, r);
    vp_x = r[0]; vp_y = r[1]; vp_w = r[2]; vp_h = r[3];
#ifndef __EMSCRIPTEN__
    SDL_GL_SwapWindow(g_window);
#endif
}

// Switch between a single view and a 2x2 grid of per-player views.
void d3d_set_view_grid(int cols) {
    if (cols != 1 && cols != 2) cols = 1;
    if (cols == view_grid) return;
    view_grid = cols;
    memset(view_have, 0, sizeof view_have);
    host_log("d3d: %s\n", cols > 1 ? "per-player views on (2x2 grid)" : "single view");
#ifdef __EMSCRIPTEN__
    // the canvas holds the whole grid at native resolution; the page shows only the host's cell
    SDL_SetWindowSize(g_window, D.bb_w * cols, D.bb_h * cols);
    EM_ASM({ Module.viewGrid = $0; if (Module.onViewGrid) Module.onViewGrid($0); }, cols);
#endif
}
int d3d_view_grid(void) { return view_grid; }
// Copy what was just rendered into view k (the engine presents a frame at the start of the next one, so
// each player's render is snapshotted as soon as it finishes).
void d3d_snapshot_view(int k) {
    if (k < 0 || k >= 4) return;
    if (!view_tex[k]) {
        glGenTextures(1, &view_tex[k]);
        glBindTexture(GL_TEXTURE_2D, view_tex[k]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, D.fbo);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, view_tex[k]);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, D.bb_w, D.bb_h, 0);
    view_have[k] = 1;
}
void d3d_clear_view(int k) { if (k >= 0 && k < 4) view_have[k] = 0; }

// show all captured views as a grid
void d3d_compose_views(void) {
    int ww, wh, dw, dh, r[4];
    SDL_GetWindowSize(g_window, &ww, &wh);
    SDL_GL_GetDrawableSize(g_window, &dw, &dh);
    clear_window(dw, dh);
    int cw = ww / view_grid, ch = wh / view_grid;
    for (int k = 0; k < view_grid * view_grid; k++) {
        if (!view_have[k]) continue;
        draw_view(view_tex[k], (k % view_grid) * cw, (k / view_grid) * ch, cw, ch, ww, wh, dw, dh, r);
        if (k == 0) { vp_x = r[0]; vp_y = r[1]; vp_w = r[2]; vp_h = r[3]; }   // the host's mouse maps to its own cell
    }
    {   // PORT_SHOT also saves the composed grid as grid_NNNNN.bmp
        static const char *spec; static int init;
        if (!init) { init = 1; spec = getenv("PORT_SHOT"); if (!spec) spec = getenv("ASPORT_SHOT"); }
        if (spec && list_has(spec, D.frames)) {
            uint8_t *rgba = malloc((size_t)dw * dh * 4), *flip = malloc((size_t)dw * dh * 4);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            for (int y = 0; y < dh; y++) memcpy(flip + (size_t)y * dw * 4, rgba + (size_t)(dh - 1 - y) * dw * 4, (size_t)dw * 4);
            char path[64]; snprintf(path, sizeof path, "grid_%05u.bmp", D.frames);
            save_bmp(path, flip, dw, dh);
            free(rgba); free(flip);
        }
    }
#ifndef __EMSCRIPTEN__
    SDL_GL_SwapWindow(g_window);
#endif
}

void gfx_map_mouse(int wx, int wy, int *gx, int *gy) {
    if (!vp_w || !vp_h || !D.bb_w) { *gx = wx; *gy = wy; return; }
    int x = (wx - vp_x) * (int)D.bb_w / vp_w, y = (wy - vp_y) * (int)D.bb_h / vp_h;
    if (x < 0) x = 0; if (y < 0) y = 0;
    if (x >= (int)D.bb_w) x = D.bb_w - 1; if (y >= (int)D.bb_h) y = D.bb_h - 1;
    *gx = x; *gy = y;
}

// ---------------------------------------------------------------- drawing
static void apply_state(int rhw, int has_diffuse, int has_spec) {
    uint32_t rtw, rth; rt_size(&rtw, &rth);
    bind_rt();
    // viewport / scissor (render targets are stored in D3D row order)
    if (rhw) {
        glViewport(0, 0, rtw, rth);
        glEnable(GL_SCISSOR_TEST);
        glScissor(D.vp[0], D.vp[1], D.vp[2], D.vp[3]);
    } else {
        glViewport(D.vp[0], D.vp[1], D.vp[2], D.vp[3]);
        glDisable(GL_SCISSOR_TEST);
    }
    // blending
    if (D.rs[27]) {
        static const GLenum bf[] = { GL_ONE, GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                     GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA_SATURATE };
        uint32_t s = D.rs[19], d = D.rs[20];
        GLenum gs, gd;
        if (s == 12) { gs = GL_SRC_ALPHA; gd = GL_ONE_MINUS_SRC_ALPHA; }
        else if (s == 13) { gs = GL_ONE_MINUS_SRC_ALPHA; gd = GL_SRC_ALPHA; }
        else { gs = s < 12 ? bf[s] : GL_ONE; gd = d < 12 ? bf[d] : GL_ZERO; }
        glEnable(GL_BLEND);
        glBlendFunc(gs, gd);
        uint32_t op = D.rs[171];
        glBlendEquation(op == 2 ? GL_FUNC_SUBTRACT : op == 3 ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD);
    } else glDisable(GL_BLEND);
    // depth
    int has_depth = (!D.cur_rt || D.cur_rt->kind == 2) ? D.fbo_rb != 0 : (D.cur_ds != NULL);
    if (D.rs[7] && has_depth) {
        glEnable(GL_DEPTH_TEST);
        uint32_t f = D.rs[23]; if (f < 1 || f > 8) f = 4;
        glDepthFunc(GL_NEVER + (f - 1));
    } else glDisable(GL_DEPTH_TEST);
    glDepthMask(D.rs[14] ? GL_TRUE : GL_FALSE);
    glDisable(GL_CULL_FACE);
    uint32_t cw = D.rs[168];
    if (cw) glColorMask(cw & 1, (cw >> 1) & 1, (cw >> 2) & 1, (cw >> 3) & 1); else glColorMask(1, 1, 1, 1);
    // shader
    Key k; memset(&k, 0, sizeof k);
    for (int s = 0; s < 2; s++) {
        k.cop[s] = (uint8_t)D.tss[s][1]; k.ca1[s] = (uint8_t)D.tss[s][2]; k.ca2[s] = (uint8_t)D.tss[s][3];
        k.aop[s] = (uint8_t)D.tss[s][4]; k.aa1[s] = (uint8_t)D.tss[s][5]; k.aa2[s] = (uint8_t)D.tss[s][6];
        k.hastex[s] = D.tex[s] != 0; k.uvi[s] = (uint8_t)(D.tss[s][11] & 1);
    }
    if (k.cop[0] == 1) k.cop[1] = 1;
    k.afunc = D.rs[15] ? (uint8_t)D.rs[25] : 8;
    k.spec = D.rs[29] && has_spec;
    k.rhw = (uint8_t)rhw;
    k.fog = 0;
    Prog *p = get_prog(&k);
    glUseProgram(p->prog);
    if (rhw) glUniform4f(p->u_rt, (float)rtw, (float)rth, 2.0f / rtw, 2.0f / rth);
    else {
        Mat wv = mat_mul(&D.world, &D.view);
        Mat wvp = mat_mul(&wv, &D.proj);
        glUniformMatrix4fv(p->u_wvp, 1, GL_FALSE, wvp.m);
        glUniform4f(p->u_off, 1.0f / D.vp[2], -1.0f / D.vp[3], 0, 0);
    }
    uint32_t tf = D.rs[60];
    glUniform4f(p->u_tf, ((tf >> 16) & 255) / 255.0f, ((tf >> 8) & 255) / 255.0f, (tf & 255) / 255.0f, (tf >> 24) / 255.0f);
    glUniform1f(p->u_aref, (float)(D.rs[24] & 255));
    glUniform1i(p->u_t0, 0); glUniform1i(p->u_t1, 1);
    for (int s = 0; s < 2; s++) {
        Tex *t = D.tex[s] ? get_obj(D.tex[s], T_TEX) : NULL;
        if (k.cop[s] != 1 || s == 0) tex_bind(s, t, s);
    }
    glActiveTexture(GL_TEXTURE0);
    (void)has_diffuse;
}

static uint32_t prim_verts(uint32_t type, uint32_t n) {
    switch (type) {
    case 1: return n; case 2: return n * 2; case 3: return n + 1;
    case 4: return n * 3; case 5: case 6: return n + 2;
    }
    return 0;
}
static GLenum prim_gl(uint32_t type) {
    switch (type) {
    case 1: return GL_POINTS; case 2: return GL_LINES; case 3: return GL_LINE_STRIP;
    case 4: return GL_TRIANGLES; case 5: return GL_TRIANGLE_STRIP; case 6: return GL_TRIANGLE_FAN;
    }
    return GL_TRIANGLES;
}

static int warned_lighting, warned_fvf;
// set up attribute pointers for the current FVF on the bound GL_ARRAY_BUFFER
static void setup_attribs(uint32_t fvf, uint32_t stride, int *rhw, int *has_diff, int *has_spec) {
    uint32_t off = 0;
    uint32_t pos = fvf & 0x00e;
    *rhw = pos == 0x004;
    if (pos == 0x002) { glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (void *)(uintptr_t)off); off += 12; }
    else if (pos == 0x004) { glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, (void *)(uintptr_t)off); off += 16; }
    else { glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (void *)(uintptr_t)off); off += 12 + 4 * ((pos - 4) / 2);
           if (!warned_fvf) { warned_fvf = 1; host_log("d3d: blend-weight FVF %x\n", fvf); } }
    glEnableVertexAttribArray(0);
    if (fvf & 0x010) off += 12;         // normal
    if (fvf & 0x020) off += 4;          // psize
    *has_diff = (fvf & 0x040) != 0;
    if (*has_diff) { glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, (void *)(uintptr_t)off); glEnableVertexAttribArray(1); off += 4; }
    else { glDisableVertexAttribArray(1); glVertexAttrib4f(1, 1, 1, 1, 1); }
    *has_spec = (fvf & 0x080) != 0;
    if (*has_spec) { glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, (void *)(uintptr_t)off); glEnableVertexAttribArray(2); off += 4; }
    else { glDisableVertexAttribArray(2); glVertexAttrib4f(2, 0, 0, 0, 1); }
    int ntex = (fvf >> 8) & 15;
    for (int i = 0; i < 2; i++) {
        if (i < ntex) {
            glVertexAttribPointer(3 + i, 2, GL_FLOAT, GL_FALSE, stride, (void *)(uintptr_t)off);
            glEnableVertexAttribArray(3 + i);
        } else { glDisableVertexAttribArray(3 + i); glVertexAttrib4f(3 + i, 0, 0, 0, 1); }
        if (i < ntex) {
            int fmt = (fvf >> (16 + i * 2)) & 3;
            off += fmt == 0 ? 8 : fmt == 1 ? 12 : fmt == 2 ? 16 : 4;
        }
    }
    if (!*rhw && D.rs[137] && !warned_lighting) { warned_lighting = 1; host_log("d3d: note: lighting enabled with untransformed vertices (fvf %x)\n", fvf); }
}

// Online play: a guest also runs the host's view through the engine (whose drawing feeds back into the game,
// e.g. its software depth buffer) but doesn't show it: drawing to the screen is switched off for that pass.
int d3d_draw_off;
static void draw(uint32_t type, uint32_t nverts, const void *vdata, uint32_t stride, const uint16_t *idx, uint32_t nidx) {
    if (!nverts || d3d_draw_off) return;
    glBindBuffer(GL_ARRAY_BUFFER, D.stream_buf);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)nverts * stride, vdata, GL_STREAM_DRAW);
    int rhw, hd, hs;
    setup_attribs(D.fvf, stride, &rhw, &hd, &hs);
    apply_state(rhw, hd, hs);
    if (idx) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, D.index_buf);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, nidx * 2, idx, GL_STREAM_DRAW);
        glDrawElements(prim_gl(type), nidx, GL_UNSIGNED_SHORT, 0);
    } else {
        glDrawArrays(prim_gl(type), 0, nverts);
    }
}

// draw an RGBA image into the current render target (used for back buffer writes)
static void blit_rgba(const uint8_t *rgba, uint32_t w, uint32_t h, int dx, int dy) {
    if (!D.blit_tex) glGenTextures(1, &D.blit_tex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, D.blit_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    uint32_t rtw, rth; rt_size(&rtw, &rth);
    bind_rt();
    glViewport(0, 0, rtw, rth);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glColorMask(1, 1, 1, 1);
    glUseProgram(present_prog);
    glUniform1i(present_u_tex, 0);
    glUniform1f(present_u_usegamma, 0);
    float x0 = (float)dx / rtw * 2 - 1, x1 = (float)(dx + w) / rtw * 2 - 1;
    float y0 = (float)dy / rth * 2 - 1, y1 = (float)(dy + h) / rth * 2 - 1;
    float q[] = { x0, y0, 0, 0,  x1, y0, 1, 0,  x0, y1, 0, 1,  x1, y1, 1, 1 };
    glBindBuffer(GL_ARRAY_BUFFER, present_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
    for (int i = 1; i < 5; i++) glDisableVertexAttribArray(i);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// ---------------------------------------------------------------- generic method helpers
static int unimpl_logged[8][128];
#define UNIMPL(cls, idx, n) static void cls##_m##idx(void) { if (!unimpl_logged[cls##_ID][idx]) { unimpl_logged[cls##_ID][idx] = 1; host_log("d3d: unimplemented %s method %d\n", #cls, idx); } SRET(0, n); }
#define D3D_ID 0
#define DEV_ID 1
#define TEX_ID 2
#define SURF_ID 3
#define VB_ID 4
#define IB_ID 5

static void com_QueryInterface(void) { if (ARG(2)) W32(ARG(2), 0); SRET(0x80004002u, 3); }
static void ref_AddRef(void) {
    int *o = objs[R32(ARG(0) + 4)];
    if (!o) SRET(1, 1);
    SRET(++o[1], 1);
}

// ---------------------------------------------------------------- IDirect3D8
static void d3d_Release(void) { SRET(0, 1); }
static void d3d_GetAdapterCount(void) { SRET(1, 1); }
static void d3d_GetAdapterIdentifier(void) {
    uint32_t p = ARG(3);
    (COW(p, (uint32_t)(1068)), memset(G + p, 0, 1068));
    strcpy(GSTR(p), "d3d8.dll"); strcpy(GSTR(p + 512), "SDL/GL D3D8 emulation");
    W32(p + 1024 + 8, 0x10de); W32(p + 1024 + 12, 0x0110);
    SRET(0, 4);
}
static const uint32_t modes[][2] = { {640, 480}, {800, 600}, {1024, 768} };
static void d3d_GetAdapterModeCount(void) { SRET(6, 2); }
static void d3d_EnumAdapterModes(void) {
    uint32_t i = ARG(2), p = ARG(3);
    if (i >= 6) SRET(0x8876086cu, 4);
    W32(p, modes[i % 3][0]); W32(p + 4, modes[i % 3][1]); W32(p + 8, 60); W32(p + 12, i < 3 ? FMT_X8R8G8B8 : FMT_R5G6B5);
    SRET(0, 4);
}
static void d3d_GetAdapterDisplayMode(void) {
    uint32_t p = ARG(2);
    W32(p, 1024); W32(p + 4, 768); W32(p + 8, 60); W32(p + 12, FMT_X8R8G8B8);
    SRET(0, 3);
}
static void d3d_CheckDeviceType(void) { SRET(0, 6); }
static void d3d_CheckDeviceFormat(void) {
    uint32_t usage = ARG(4), rtype = ARG(5), fmt = ARG(6);
    int ok;
    switch (fmt) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5:
    case FMT_A4R4G4B4: case FMT_A8: case FMT_L8: case FMT_A8L8: ok = 1; break;
    case FMT_D16: case FMT_D24S8: case FMT_D24X8: case FMT_D32: ok = (usage & 2) != 0; break;
    default: ok = is_dxt(fmt); break;
    }
    if ((usage & 2) && !(fmt == FMT_D16 || fmt == FMT_D24S8 || fmt == FMT_D24X8 || fmt == FMT_D32)) ok = 0;
    host_log("CheckDeviceFormat usage=%x rtype=%u fmt=%s -> %s\n", usage, rtype, fmt_name(fmt), ok ? "ok" : "no");
    SRET(ok ? 0 : 0x8876086au, 7);
}
static void d3d_CheckDeviceMultiSampleType(void) { SRET(ARG(5) == 0 ? 0 : 0x8876086au, 6); }
static void d3d_CheckDepthStencilMatch(void) { SRET(0, 6); }
static void fill_caps(uint32_t p) {
    (COW(p, (uint32_t)(212)), memset(G + p, 0, 212));
    W32(p + 0, 1);                 // HAL
    W32(p + 8, 0x20000);           // Caps: READ_SCANLINE
    W32(p + 12, 0x20000);          // Caps2: FULLSCREENGAMMA
    W32(p + 20, 0x8000000f);       // presentation intervals
    W32(p + 28, 0x1fffff & ~0x100000);   // DevCaps (HW T&L etc.)
    W32(p + 32, 0x2ff2);           // PrimitiveMiscCaps
    W32(p + 36, 0x00f7d1);         // RasterCaps
    W32(p + 40, 0xff); W32(p + 44, 0x1fff); W32(p + 48, 0x1fff); W32(p + 52, 0xff);
    W32(p + 56, 0x1ffff);          // ShadeCaps
    W32(p + 60, 0x1 | 0x2 | 0x4 | 0x4000);  // TextureCaps: perspective, pow2, alpha, mipmap
    W32(p + 64, 0x03030303); W32(p + 68, 0x03030303); W32(p + 72, 0x03030303);
    W32(p + 76, 0x3f); W32(p + 80, 0x3f); W32(p + 84, 0x1f);
    W32(p + 88, 2048); W32(p + 92, 2048); W32(p + 96, 256); W32(p + 100, 8192); W32(p + 104, 2048); W32(p + 108, 1);
    WF32(p + 112, 1e10); WF32(p + 116, -1e8); WF32(p + 120, -1e8); WF32(p + 124, 1e8); WF32(p + 128, 1e8);
    W32(p + 136, 0xff); W32(p + 140, 0x80008);   // FVFCaps: 8 tex coords
    W32(p + 144, 0x3ffffff);       // TextureOpCaps
    W32(p + 148, 4); W32(p + 152, 2);
    W32(p + 156, 0x3b); W32(p + 160, 8); W32(p + 164, 6); W32(p + 168, 4);
    WF32(p + 176, 64); W32(p + 180, 0xfffff); W32(p + 184, 0xffff); W32(p + 188, 16); W32(p + 192, 255);
    W32(p + 196, 0xfffe0000);      // VS 0.0 (none)
    W32(p + 204, 0xffff0000);      // PS 0.0 (none)
}
static void d3d_GetDeviceCaps(void) { fill_caps(ARG(3)); SRET(0, 4); }
static void d3d_GetAdapterMonitor(void) { SRET(1, 2); }

static void dev_create_backbuffer(void) {
    if (D.fbo) {
        glDeleteFramebuffers(1, &D.fbo); glDeleteTextures(1, &D.fbo_tex);
        if (D.fbo_rb) glDeleteRenderbuffers(1, &D.fbo_rb);
        D.fbo = D.fbo_tex = D.fbo_rb = 0;
    }
    glGenTextures(1, &D.fbo_tex);
    glBindTexture(GL_TEXTURE_2D, D.fbo_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, D.bb_w, D.bb_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &D.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, D.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, D.fbo_tex, 0);
    if (D.autodepth) {
        glGenRenderbuffers(1, &D.fbo_rb);
        glBindRenderbuffer(GL_RENDERBUFFER, D.fbo_rb);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, D.bb_w, D.bb_h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, D.fbo_rb);
    }
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) host_log("d3d: backbuffer FBO incomplete %x\n", st);
    glViewport(0, 0, D.bb_w, D.bb_h);
    glClearColor(0, 0, 0, 1); glClearDepthf(1.0f);
    glClear(GL_COLOR_BUFFER_BIT | (D.autodepth ? GL_DEPTH_BUFFER_BIT : 0));
}

static void apply_pp(uint32_t pp) {
    D.bb_w = R32(pp); D.bb_h = R32(pp + 4); D.bb_fmt = R32(pp + 8);
    if (!D.bb_w) D.bb_w = g_win_w;
    if (!D.bb_h) D.bb_h = g_win_h;
    if (!D.bb_fmt) D.bb_fmt = FMT_X8R8G8B8;
    D.autodepth = R32(pp + 32); D.depth_fmt = R32(pp + 36);
    host_log("d3d: present params %ux%u fmt=%s count=%u swap=%u windowed=%u autodepth=%u(%s) flags=%x interval=%x\n",
             D.bb_w, D.bb_h, fmt_name(D.bb_fmt), R32(pp + 12), R32(pp + 20), R32(pp + 28), D.autodepth, fmt_name(D.depth_fmt), R32(pp + 40), R32(pp + 48));
    g_win_w = D.bb_w; g_win_h = D.bb_h;
    dev_create_backbuffer();
    if (!D.bb) { D.bb = new_surf(2, D.bb_fmt, D.bb_w, D.bb_h, 0); D.bb->ref = 1000000; }
    D.bb->w = D.bb_w; D.bb->h = D.bb_h; D.bb->fmt = D.bb_fmt; D.bb->pitch = fmt_pitch(D.bb_fmt, D.bb_w);
    if (D.bb->gbuf) { heap_free(D.bb->gbuf); D.bb->gbuf = 0; }
    if (D.autodepth) {
        if (!D.depth) { D.depth = new_surf(3, D.depth_fmt, D.bb_w, D.bb_h, 0); D.depth->ref = 1000000; }
        D.depth->rb = D.fbo_rb; D.depth->w = D.bb_w; D.depth->h = D.bb_h;
    }
    D.cur_rt = D.bb; D.cur_ds = D.depth;
    D.vp[0] = 0; D.vp[1] = 0; D.vp[2] = D.bb_w; D.vp[3] = D.bb_h; D.vp_minz = 0; D.vp_maxz = 1;
    reset_states();
}

static void d3d_CreateDevice(void) {
    uint32_t pp = ARG(5), out = ARG(6);
    host_log("d3d: CreateDevice adapter=%u type=%u behavior=%x\n", ARG(1), ARG(2), ARG(4));
    if (!D.g) {
        D.type = T_DEV; D.ref = 1;
        make_obj(&D, vt_dev);
        glGenBuffers(1, &D.stream_buf); glGenBuffers(1, &D.index_buf);
    }
    apply_pp(pp);
    D.ref = 1;
    W32(out, D.g);
    SRET(0, 7);
}

UNIMPL(D3D, 3, 2)

// ---------------------------------------------------------------- IDirect3DDevice8
static void dev_Release(void) { SRET(D.ref > 0 ? --D.ref : 0, 1); }
static void dev_TestCooperativeLevel(void) { SRET(0, 1); }
static void dev_GetAvailableTextureMem(void) { SRET(128u << 20, 1); }
static void dev_ResourceManagerDiscardBytes(void) { SRET(0, 2); }
static void dev_GetDirect3D(void) { W32(ARG(1), g_d3d); SRET(0, 2); }
static void dev_GetDeviceCaps(void) { fill_caps(ARG(1)); SRET(0, 2); }
static void dev_GetDisplayMode(void) {
    uint32_t p = ARG(1);
    W32(p, D.bb_w); W32(p + 4, D.bb_h); W32(p + 8, 60); W32(p + 12, D.bb_fmt);
    SRET(0, 2);
}
static void dev_Reset(void) { host_log("d3d: Reset\n"); apply_pp(ARG(1)); SRET(0, 2); }

uint32_t host_frame_count(void) { return D.frames; }

// Online play draws a guest's camera by shifting the view here instead of through the engine (whose camera
// move relinks sprites in its spatial grid and would change the game); the view is put back afterwards.
static Mat shifted_from;
void d3d_shift_view(float dx, float dy) { shifted_from = D.view; D.view.m[12] -= dx; D.view.m[13] -= dy; }
void d3d_unshift_view(void) { D.view = shifted_from; }
static void save_bmp(const char *path, const uint8_t *rgba, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    int stride = (w * 3 + 3) & ~3;
    uint32_t size = 54 + stride * h;
    uint8_t hdr[54] = { 'B', 'M' };
    memcpy(hdr + 2, &size, 4); hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    uint8_t *row = calloc(1, stride);
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) { const uint8_t *p = rgba + (y * w + x) * 4; row[x * 3] = p[2]; row[x * 3 + 1] = p[1]; row[x * 3 + 2] = p[0]; }
        fwrite(row, 1, stride, f);
    }
    free(row); fclose(f);
}
static int list_has(const char *spec, unsigned v) {
    char buf[32]; snprintf(buf, sizeof buf, "%u", v);
    size_t l = strlen(buf);
    for (const char *p = spec; (p = strstr(p, buf)); p += l)
        if ((p == spec || p[-1] == ',') && (p[l] == 0 || p[l] == ',')) return 1;
    return 0;
}
static void maybe_screenshot(void) {
    static const char *spec; static int init;
    if (!init) { init = 1; spec = getenv("ASPORT_SHOT"); }
    if (!spec || !list_has(spec, D.frames)) return;
    uint8_t *rgba = malloc((size_t)D.bb_w * D.bb_h * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, D.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, D.bb_w, D.bb_h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    char path[64]; snprintf(path, sizeof path, "shot_%05u.bmp", D.frames);
    save_bmp(path, rgba, D.bb_w, D.bb_h);
    free(rgba);
    host_log("screenshot %s\n", path);
}
// ---------------------------------------------------------------- host overlay (drawn over the finished frame)
unsigned d3d_texture_from_rgba(unsigned old, const uint8_t *rgba, int w, int h) {
    GLuint t = old;
    if (!t) glGenTextures(1, &t);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}
// Draw into the back buffer at D3D screen coordinates; tex 0 = solid colour.
void d3d_draw_overlay(unsigned tex, float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
    glBindFramebuffer(GL_FRAMEBUFFER, D.fbo);
    glViewport(0, 0, D.bb_w, D.bb_h);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
    glColorMask(1, 1, 1, 1);
    glEnable(GL_BLEND); glBlendEquation(GL_FUNC_ADD); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(overlay_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex ? tex : white_tex);
    glUniform1i(overlay_u_tex, 0);
    glUniform4f(overlay_u_color, r, g, b, a);
    float W = (float)D.bb_w, H = (float)D.bb_h;
    float qa = x0 / W * 2 - 1, qb = x1 / W * 2 - 1, qc = y0 / H * 2 - 1, qd = y1 / H * 2 - 1;
    float q[] = { qa, qc, 0, 0,  qb, qc, 1, 0,  qa, qd, 0, 1,  qb, qd, 1, 1 };
    glBindBuffer(GL_ARRAY_BUFFER, present_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
    for (int i = 1; i < 5; i++) glDisableVertexAttribArray(i);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
uint32_t d3d_backbuffer_size(void) { return (D.bb_w << 16) | D.bb_h; }

static void dev_Present(void) {
    if (view_grid == 1) coop_draw_overlay();   // per-player views draw their labels when they are rendered
    if (view_grid == 1) maybe_screenshot();
    if (view_grid > 1) {          // per-player views: show the grid of views rendered last frame
        d3d_compose_views();
        D.frames++;
        SRET(0, 5);
    }
    if (!net_skip_render) present_to_window();   // an online guest catching up doesn't draw
    D.frames++;
    SRET(0, 5);
}
static void dev_GetBackBuffer(void) {
    W32(ARG(3), D.bb->g);
    SRET(0, 4);
}
static void dev_GetRasterStatus(void) { W32(ARG(1), 0); W32(ARG(1) + 4, 0); SRET(0, 2); }
static void dev_SetGammaRamp(void) {
    uint32_t r = ARG(2);
    uint8_t lut[256 * 4]; int ident = 1;
    for (int i = 0; i < 256; i++) {
        lut[i * 4] = (uint8_t)(R16(r + i * 2) >> 8);
        lut[i * 4 + 1] = (uint8_t)(R16(r + 512 + i * 2) >> 8);
        lut[i * 4 + 2] = (uint8_t)(R16(r + 1024 + i * 2) >> 8);
        lut[i * 4 + 3] = 255;
        if (lut[i * 4] != i || lut[i * 4 + 1] != i || lut[i * 4 + 2] != i) ident = 0;
    }
    use_gamma = !ident;
    glBindTexture(GL_TEXTURE_2D, gamma_tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, lut);
    SRET(0, 3);
}
static void dev_GetGammaRamp(void) {
    uint32_t r = ARG(1);
    for (int i = 0; i < 256; i++) { W16(r + i * 2, i * 257); W16(r + 512 + i * 2, i * 257); W16(r + 1024 + i * 2, i * 257); }
    SRET(0, 2);
}

static void dev_CreateTexture(void) {
    uint32_t w = ARG(1), h = ARG(2), levels = ARG(3), usage = ARG(4), fmt = ARG(5), pool = ARG(6), out = ARG(7);
    if (!w || !h) SRET(0x8876086cu, 8);
    Tex *t = calloc(1, sizeof *t);
    t->type = T_TEX; t->ref = 1; t->fmt = fmt; t->w = w; t->h = h; t->usage = usage; t->pool = pool;
    uint32_t maxl = 1; { uint32_t a = w, b = h; while (a > 1 || b > 1) { a = a > 1 ? a / 2 : 1; b = b > 1 ? b / 2 : 1; maxl++; } }
    if (!levels || levels > maxl) levels = maxl;
    if (levels > 16) levels = 16;
    t->levels = levels;
    uint32_t g = make_obj(t, vt_tex);
    for (uint32_t i = 0; i < levels; i++) {
        uint32_t lw = w >> i, lh = h >> i;
        if (!lw) lw = 1;
        if (!lh) lh = 1;
        Surf *s = new_surf(1, fmt, lw, lh, !(usage & 1) || i > 0 ? 1 : 1);
        s->tex = t; s->level = (int)i; s->usage = usage; s->pool = pool;
        t->lv[i] = s;
    }
    t->dirty = 1;
    W32(out, g);
    SRET(0, 8);
}
static void dev_CreateVertexBuffer(void) {
    uint32_t len = ARG(1), usage = ARG(2), fvf = ARG(3), pool = ARG(4), out = ARG(5);
    Buf *b = calloc(1, sizeof *b);
    b->type = T_VB; b->ref = 1; b->len = len; b->usage = usage; b->fmt = fvf; b->pool = pool;
    b->gbuf = heap_alloc(len ? len : 16);
    (COW(b->gbuf, (uint32_t)(len)), memset(G + b->gbuf, 0, len));
    W32(out, make_obj(b, vt_vb));
    SRET(0, 6);
}
static void dev_CreateIndexBuffer(void) {
    uint32_t len = ARG(1), usage = ARG(2), fmt = ARG(3), pool = ARG(4), out = ARG(5);
    Buf *b = calloc(1, sizeof *b);
    b->type = T_IB; b->ref = 1; b->len = len; b->usage = usage; b->fmt = fmt; b->pool = pool;
    b->gbuf = heap_alloc(len ? len : 16);
    (COW(b->gbuf, (uint32_t)(len)), memset(G + b->gbuf, 0, len));
    W32(out, make_obj(b, vt_ib));
    SRET(0, 6);
}
static void dev_CreateRenderTarget(void) {
    Surf *s = new_surf(4, ARG(3), ARG(1), ARG(2), 1);
    host_log("d3d: CreateRenderTarget %ux%u (not fully supported)\n", ARG(1), ARG(2));
    W32(ARG(6), s->g);
    SRET(0, 7);
}
static void dev_CreateDepthStencilSurface(void) {
    Surf *s = new_surf(3, ARG(3), ARG(1), ARG(2), 0);
    glGenRenderbuffers(1, &s->rb);
    glBindRenderbuffer(GL_RENDERBUFFER, s->rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, s->w, s->h);
    W32(ARG(5), s->g);
    SRET(0, 6);
}
static void dev_CreateImageSurface(void) {
    Surf *s = new_surf(0, ARG(3), ARG(1), ARG(2), 1);
    W32(ARG(4), s->g);
    SRET(0, 5);
}

// read back buffer (or a rendered texture) into the surface's guest buffer
static void surf_readback(Surf *s) {
    uint32_t n = s->pitch * fmt_rows(s->fmt, s->h);
    if (!s->gbuf) { s->gbuf = heap_alloc(n); (COW(s->gbuf, (uint32_t)(n)), memset(G + s->gbuf, 0, n)); }
    if (d3d_draw_off) return;
    uint8_t *rgba = malloc((size_t)s->w * s->h * 4);
    if (s->kind == 2) glBindFramebuffer(GL_FRAMEBUFFER, D.fbo);
    else if (s->tex && s->tex->fbo) glBindFramebuffer(GL_FRAMEBUFFER, s->tex->fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, s->w, s->h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    COW(s->gbuf, n);
    from_rgba(s->fmt, rgba, s->w, s->h, G + s->gbuf, s->pitch);
    free(rgba);
}

static void surf_mark_dirty(Surf *s) {
    if (s->kind == 1 && s->tex && s->level == 0) { s->tex->dirty = 1; s->tex->rendered = 0; }
}

static void dev_CopyRects(void) {
    Surf *src = get_obj(ARG(1), T_SURF), *dst = get_obj(ARG(4), T_SURF);
    uint32_t rects = ARG(2), n = ARG(3), pts = ARG(5);
    if (!src || !dst) SRET(0x8876086cu, 6);
    if (src->kind == 2 || (src->tex && src->tex->rendered)) surf_readback(src);
    if (src->fmt != dst->fmt && !(dst->kind == 2)) host_log("d3d: CopyRects format mismatch %s -> %s\n", fmt_name(src->fmt), fmt_name(dst->fmt));
    if (!n) n = 1;
    for (uint32_t i = 0; i < n; i++) {
        int32_t l = 0, t = 0, r = (int32_t)src->w, b = (int32_t)src->h;
        if (rects) { l = (int32_t)R32(rects + i * 16); t = (int32_t)R32(rects + i * 16 + 4); r = (int32_t)R32(rects + i * 16 + 8); b = (int32_t)R32(rects + i * 16 + 12); }
        int32_t dx = l, dy = t;
        if (pts) { dx = (int32_t)R32(pts + i * 8); dy = (int32_t)R32(pts + i * 8 + 4); }
        if (r <= l || b <= t) continue;
        if (dst->kind == 2) {
            uint32_t w = r - l, h = b - t;
            uint8_t *rgba = malloc((size_t)w * h * 4);
            to_rgba(src->fmt, G + src->gbuf + t * src->pitch + l * fmt_bpp(src->fmt), src->pitch, w, h, rgba);
            Surf *save = D.cur_rt; D.cur_rt = D.bb;
            blit_rgba(rgba, w, h, dx, dy);
            D.cur_rt = save;
            free(rgba);
            continue;
        }
        if (is_dxt(src->fmt)) {
            uint32_t bs = src->fmt == FMT_DXT1 ? 8 : 16;
            for (int32_t y = t / 4; y < (b + 3) / 4; y++)
                (COW(dst->gbuf + (dy / 4 + y - t / 4) * dst->pitch + (dx / 4) * bs, (uint32_t)(((r - l + 3) / 4) * bs)), memcpy(G + dst->gbuf + (dy / 4 + y - t / 4) * dst->pitch + (dx / 4) * bs, G + src->gbuf + y * src->pitch + (l / 4) * bs, ((r - l + 3) / 4) * bs));
        } else {
            uint32_t bpp = fmt_bpp(src->fmt);
            for (int32_t y = t; y < b; y++) {
                if (dy + (y - t) >= (int32_t)dst->h) break;
                uint32_t w = r - l;
                if (dx + w > dst->w) w = dst->w - dx;
                (COW(dst->gbuf + (dy + y - t) * dst->pitch + dx * bpp, (uint32_t)(w * bpp)), memcpy(G + dst->gbuf + (dy + y - t) * dst->pitch + dx * bpp, G + src->gbuf + y * src->pitch + l * bpp, w * bpp));
            }
        }
    }
    surf_mark_dirty(dst);
    SRET(0, 6);
}
static void dev_UpdateTexture(void) {
    Tex *s = get_obj(ARG(1), T_TEX), *d = get_obj(ARG(2), T_TEX);
    if (s && d) {
        for (uint32_t i = 0; i < s->levels && i < d->levels; i++)
            if (s->lv[i]->gbuf && d->lv[i]->gbuf && s->lv[i]->pitch == d->lv[i]->pitch)
                (COW(d->lv[i]->gbuf, (uint32_t)(s->lv[i]->pitch * fmt_rows(s->fmt, s->lv[i]->h))), memcpy(G + d->lv[i]->gbuf, G + s->lv[i]->gbuf, s->lv[i]->pitch * fmt_rows(s->fmt, s->lv[i]->h)));
        d->dirty = 1;
    }
    SRET(0, 3);
}
static void dev_SetRenderTarget(void) {
    uint32_t rt = ARG(1), ds = ARG(2);
    if (rt) D.cur_rt = get_obj(rt, T_SURF);
    D.cur_ds = ds ? get_obj(ds, T_SURF) : NULL;
    uint32_t w, h; rt_size(&w, &h);
    D.vp[0] = 0; D.vp[1] = 0; D.vp[2] = w; D.vp[3] = h;
    SRET(0, 3);
}
static void dev_GetRenderTarget(void) { W32(ARG(1), D.cur_rt ? D.cur_rt->g : D.bb->g); SRET(0, 2); }
static void dev_GetDepthStencilSurface(void) {
    if (!D.cur_ds) { W32(ARG(1), 0); SRET(0x8876086cu, 2); }
    W32(ARG(1), D.cur_ds->g); SRET(0, 2);
}
static void dev_BeginScene(void) { D.in_scene = 1; SRET(0, 1); }
static void dev_EndScene(void) { D.in_scene = 0; SRET(0, 1); }
static void dev_Clear(void) {
    if (d3d_draw_off) SRET(0, 7);
    uint32_t count = ARG(1), rects = ARG(2), flags = ARG(3), color = ARG(4);
    float z = (float)F32(R.esp + 4 + 20);
    bind_rt();
    GLbitfield m = 0;
    if (flags & 1) { m |= GL_COLOR_BUFFER_BIT; glClearColor(((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f, (color >> 24) / 255.f); }
    if (flags & 2) { m |= GL_DEPTH_BUFFER_BIT; glClearDepthf(z); glDepthMask(GL_TRUE); }
    glColorMask(1, 1, 1, 1);
    glEnable(GL_SCISSOR_TEST);
    if (!count || !rects) {
        glScissor(D.vp[0], D.vp[1], D.vp[2], D.vp[3]);
        glClear(m);
    } else {
        for (uint32_t i = 0; i < count; i++) {
            int32_t l = (int32_t)R32(rects + i * 16), t = (int32_t)R32(rects + i * 16 + 4), r = (int32_t)R32(rects + i * 16 + 8), b = (int32_t)R32(rects + i * 16 + 12);
            if (l < (int32_t)D.vp[0]) l = D.vp[0]; if (t < (int32_t)D.vp[1]) t = D.vp[1];
            if (r > (int32_t)(D.vp[0] + D.vp[2])) r = D.vp[0] + D.vp[2]; if (b > (int32_t)(D.vp[1] + D.vp[3])) b = D.vp[1] + D.vp[3];
            if (r <= l || b <= t) continue;
            glScissor(l, t, r - l, b - t);
            glClear(m);
        }
    }
    SRET(0, 7);
}
// ---------------------------------------------------------------- state blocks
typedef struct {
    uint32_t rs[256]; uint32_t tss[8][32]; uint32_t tex[8]; Mat xf[3];
    uint32_t vp[4]; float minz, maxz; uint32_t fvf, stream_vb, stream_stride, ib, base_vertex; uint32_t material[17];
    uint8_t rs_set[256], tss_set[8][32], tex_set[8], xf_set[3], vp_set, fvf_set, stream_set, ib_set, mat_set;
} SBlock;
#define MAXSB 256
static SBlock *sblocks[MAXSB];
static SBlock *recording;

static Mat *xform(uint32_t st) {
    if (st == 256) return &D.world;
    if (st == 2) return &D.view;
    if (st == 3) return &D.proj;
    return NULL;
}
static int xf_index(uint32_t st) { return st == 256 ? 0 : st == 2 ? 1 : st == 3 ? 2 : -1; }
static void dev_SetTransform(void) {
    Mat *m = xform(ARG(1));
    if (recording) { int i = xf_index(ARG(1)); if (i >= 0) { memcpy(recording->xf[i].m, G + ARG(2), 64); recording->xf_set[i] = 1; } SRET(0, 3); }
    if (m) memcpy(m->m, G + ARG(2), 64);
    SRET(0, 3);
}
static void dev_GetTransform(void) {
    Mat *m = xform(ARG(1));
    if (m) (COW(ARG(2), (uint32_t)(64)), memcpy(G + ARG(2), m->m, 64)); else { Mat i = ident_mat(); (COW(ARG(2), (uint32_t)(64)), memcpy(G + ARG(2), i.m, 64)); }
    SRET(0, 3);
}
static void dev_MultiplyTransform(void) {
    Mat *m = xform(ARG(1));
    if (m) { Mat b; memcpy(b.m, G + ARG(2), 64); *m = mat_mul(m, &b); }
    SRET(0, 3);
}
static void dev_SetViewport(void) {
    uint32_t p = ARG(1);
    if (recording) {
        for (int i = 0; i < 4; i++) recording->vp[i] = R32(p + i * 4);
        recording->minz = (float)F32(p + 16); recording->maxz = (float)F32(p + 20); recording->vp_set = 1;
        SRET(0, 2);
    }
    D.vp[0] = R32(p); D.vp[1] = R32(p + 4); D.vp[2] = R32(p + 8); D.vp[3] = R32(p + 12);
    D.vp_minz = (float)F32(p + 16); D.vp_maxz = (float)F32(p + 20);
    SRET(0, 2);
}
static void dev_GetViewport(void) {
    uint32_t p = ARG(1);
    W32(p, D.vp[0]); W32(p + 4, D.vp[1]); W32(p + 8, D.vp[2]); W32(p + 12, D.vp[3]);
    WF32(p + 16, D.vp_minz); WF32(p + 20, D.vp_maxz);
    SRET(0, 2);
}
static void dev_SetMaterial(void) {
    if (recording) { memcpy(recording->material, G + ARG(1), 68); recording->mat_set = 1; SRET(0, 2); }
    memcpy(D.material, G + ARG(1), 68); SRET(0, 2);
}
static void dev_GetMaterial(void) { (COW(ARG(1), (uint32_t)(68)), memcpy(G + ARG(1), D.material, 68)); SRET(0, 2); }
static void dev_ok3(void) { SRET(0, 3); }
static void dev_ok2(void) { SRET(0, 2); }
static int rs_logged[256];
static void dev_SetRenderState(void) {
    uint32_t s = ARG(1), v = ARG(2);
    if (recording) { if (s < 256) { recording->rs[s] = v; recording->rs_set[s] = 1; } SRET(0, 3); }
    if (s < 256) {
        D.rs[s] = v;
        if (!rs_logged[s]) { rs_logged[s] = 1; host_log("d3d: SetRenderState %u = %u\n", s, v); }
        if (s == 28 && v && !rs_logged[255]) { rs_logged[255] = 1; host_log("d3d: fog enabled (not emulated)\n"); }
    }
    SRET(0, 3);
}
static void dev_GetRenderState(void) { W32(ARG(2), ARG(1) < 256 ? D.rs[ARG(1)] : 0); SRET(0, 3); }
static uint32_t sb_alloc(SBlock *b) {
    for (int i = 1; i < MAXSB; i++) if (!sblocks[i]) { sblocks[i] = b; return (uint32_t)i; }
    host_log("d3d: out of state blocks\n");
    free(b);
    return 0;
}
static int is_vertex_rs(uint32_t s) {
    switch (s) {
    case 9: case 22: case 28: case 29: case 34: case 35: case 36: case 37: case 38: case 48: case 136: case 137:
    case 139: case 140: case 141: case 143: case 145: case 146: case 147: case 148: case 151: case 152:
    case 154: case 155: case 156: case 157: case 158: case 159: case 160: case 161: case 162: case 163:
    case 164: case 165: case 167: return 1;
    }
    return 0;
}
static void sb_capture(SBlock *b) {
    for (int i = 0; i < 256; i++) if (b->rs_set[i]) b->rs[i] = D.rs[i];
    for (int st = 0; st < 8; st++) {
        for (int t = 0; t < 32; t++) if (b->tss_set[st][t]) b->tss[st][t] = D.tss[st][t];
        if (b->tex_set[st]) b->tex[st] = D.tex[st];
    }
    if (b->xf_set[0]) b->xf[0] = D.world;
    if (b->xf_set[1]) b->xf[1] = D.view;
    if (b->xf_set[2]) b->xf[2] = D.proj;
    if (b->vp_set) { memcpy(b->vp, D.vp, sizeof b->vp); b->minz = D.vp_minz; b->maxz = D.vp_maxz; }
    if (b->fvf_set) b->fvf = D.fvf;
    if (b->stream_set) { b->stream_vb = D.stream_vb; b->stream_stride = D.stream_stride; }
    if (b->ib_set) { b->ib = D.ib; b->base_vertex = D.base_vertex; }
    if (b->mat_set) memcpy(b->material, D.material, sizeof b->material);
}
static void dev_CreateStateBlock(void) {
    uint32_t type = ARG(1);
    SBlock *b = calloc(1, sizeof *b);
    for (int i = 0; i < 256; i++)
        b->rs_set[i] = type == 1 || (type == 2 && !is_vertex_rs(i)) || (type == 3 && is_vertex_rs(i));
    for (int st = 0; st < 8; st++) {
        for (int t = 0; t < 32; t++) b->tss_set[st][t] = type == 1 || (type == 2 && t != 11 && t != 24) || (type == 3 && (t == 11 || t == 24));
        b->tex_set[st] = type == 1;
    }
    if (type == 1 || type == 3) { b->xf_set[0] = b->xf_set[1] = b->xf_set[2] = 1; b->fvf_set = 1; b->mat_set = 1; }
    if (type == 1) { b->vp_set = b->stream_set = b->ib_set = 1; }
    sb_capture(b);
    W32(ARG(2), sb_alloc(b));
    SRET(0, 3);
}
static void dev_BeginStateBlock(void) {
    if (recording) free(recording);
    recording = calloc(1, sizeof *recording);
    SRET(0, 1);
}
static void dev_EndStateBlock(void) {
    SBlock *b = recording;
    recording = NULL;
    W32(ARG(1), b ? sb_alloc(b) : 0);
    SRET(0, 2);
}
static void dev_ApplyStateBlock(void) {
    uint32_t tok = ARG(1);
    SBlock *b = tok < MAXSB ? sblocks[tok] : NULL;
    if (!b) SRET(0x8876086cu, 2);
    for (int i = 0; i < 256; i++) if (b->rs_set[i]) D.rs[i] = b->rs[i];
    for (int st = 0; st < 8; st++) {
        for (int t = 0; t < 32; t++) if (b->tss_set[st][t]) D.tss[st][t] = b->tss[st][t];
        if (b->tex_set[st]) D.tex[st] = b->tex[st];
    }
    if (b->xf_set[0]) D.world = b->xf[0];
    if (b->xf_set[1]) D.view = b->xf[1];
    if (b->xf_set[2]) D.proj = b->xf[2];
    if (b->vp_set) { memcpy(D.vp, b->vp, sizeof D.vp); D.vp_minz = b->minz; D.vp_maxz = b->maxz; }
    if (b->fvf_set) D.fvf = b->fvf;
    if (b->stream_set) { D.stream_vb = b->stream_vb; D.stream_stride = b->stream_stride; }
    if (b->ib_set) { D.ib = b->ib; D.base_vertex = b->base_vertex; }
    if (b->mat_set) memcpy(D.material, b->material, sizeof D.material);
    SRET(0, 2);
}
static void dev_CaptureStateBlock(void) {
    uint32_t tok = ARG(1);
    SBlock *b = tok < MAXSB ? sblocks[tok] : NULL;
    if (b) sb_capture(b);
    SRET(0, 2);
}
static void dev_DeleteStateBlock(void) {
    uint32_t tok = ARG(1);
    if (tok < MAXSB && sblocks[tok]) { free(sblocks[tok]); sblocks[tok] = NULL; }
    SRET(0, 2);
}
static void dev_GetTexture(void) {
    uint32_t st = ARG(1);
    uint32_t t = st < 8 ? D.tex[st] : 0;
    if (t) { int *o = get_obj(t, T_TEX); if (o) o[1]++; }
    W32(ARG(2), t);
    SRET(0, 3);
}
static void dev_SetTexture(void) {
    uint32_t st = ARG(1);
    if (recording) { if (st < 8) { recording->tex[st] = ARG(2); recording->tex_set[st] = 1; } SRET(0, 3); }
    if (st < 8) D.tex[st] = ARG(2);
    SRET(0, 3);
}
static void dev_GetTextureStageState(void) {
    uint32_t st = ARG(1), ty = ARG(2);
    W32(ARG(3), st < 8 && ty < 32 ? D.tss[st][ty] : 0);
    SRET(0, 4);
}
static int tss_logged[8][32];
static void dev_SetTextureStageState(void) {
    uint32_t st = ARG(1), ty = ARG(2), v = ARG(3);
    if (recording) { if (st < 8 && ty < 32) { recording->tss[st][ty] = v; recording->tss_set[st][ty] = 1; } SRET(0, 4); }
    if (st < 8 && ty < 32) {
        D.tss[st][ty] = v;
        if (!tss_logged[st][ty]) { tss_logged[st][ty] = 1; host_log("d3d: SetTextureStageState %u %u = %u\n", st, ty, v); }
    }
    SRET(0, 4);
}
static void dev_ValidateDevice(void) { if (ARG(1)) W32(ARG(1), 1); SRET(0, 2); }
static void dev_GetCurrentTexturePalette(void) { W32(ARG(1), 0); SRET(0, 2); }

static uint16_t *idx_scratch; static uint32_t idx_cap;
static uint16_t *idx_buf(uint32_t n) {
    if (n > idx_cap) { idx_cap = n * 2; idx_scratch = realloc(idx_scratch, idx_cap * 2); }
    return idx_scratch;
}

static void dev_DrawPrimitive(void) {
    uint32_t type = ARG(1), start = ARG(2), cnt = ARG(3);
    Buf *vb = get_obj(D.stream_vb, T_VB);
    if (vb && D.stream_stride) {
        uint32_t nv = prim_verts(type, cnt);
        if ((start + nv) * D.stream_stride <= vb->len)
            draw(type, nv, G + vb->gbuf + start * D.stream_stride, D.stream_stride, NULL, 0);
    }
    SRET(0, 4);
}
static void dev_DrawIndexedPrimitive(void) {
    uint32_t type = ARG(1), minidx = ARG(2), nverts = ARG(3), startidx = ARG(4), cnt = ARG(5);
    Buf *vb = get_obj(D.stream_vb, T_VB), *ib = get_obj(D.ib, T_IB);
    if (vb && ib && D.stream_stride) {
        uint32_t ni = prim_verts(type, cnt);
        uint16_t *ix = idx_buf(ni);
        int i32 = ib->fmt == 102;
        for (uint32_t i = 0; i < ni; i++) {
            uint32_t v = i32 ? R32(ib->gbuf + (startidx + i) * 4) : R16(ib->gbuf + (startidx + i) * 2);
            ix[i] = (uint16_t)(v - minidx);
        }
        uint32_t first = D.base_vertex + minidx;
        if ((first + nverts) * D.stream_stride <= vb->len)
            draw(type, nverts, G + vb->gbuf + first * D.stream_stride, D.stream_stride, ix, ni);
    }
    SRET(0, 6);
}
static void dev_DrawPrimitiveUP(void) {
    uint32_t type = ARG(1), cnt = ARG(2), data = ARG(3), stride = ARG(4);
    draw(type, prim_verts(type, cnt), G + data, stride, NULL, 0);
    SRET(0, 5);
}
static void dev_DrawIndexedPrimitiveUP(void) {
    uint32_t type = ARG(1), minidx = ARG(2), nverts = ARG(3), cnt = ARG(4), idata = ARG(5), ifmt = ARG(6), vdata = ARG(7), stride = ARG(8);
    uint32_t ni = prim_verts(type, cnt);
    uint16_t *ix = idx_buf(ni);
    for (uint32_t i = 0; i < ni; i++) {
        uint32_t v = ifmt == 102 ? R32(idata + i * 4) : R16(idata + i * 2);
        ix[i] = (uint16_t)(v - minidx);
    }
    draw(type, nverts, G + vdata + minidx * stride, stride, ix, ni);
    SRET(0, 9);
}
static int nvsh;
static void dev_CreateVertexShader(void) {
    uint32_t decl = ARG(1), func = ARG(2), ph = ARG(3);
    host_log("d3d: CreateVertexShader decl=%08x func=%08x\n", decl, func);
    W32(ph, 0x10000 + (nvsh++));
    SRET(0, 5);
}
static void dev_SetVertexShader(void) {
    uint32_t h = ARG(1);
    if (recording) { recording->fvf = h; recording->fvf_set = 1; SRET(0, 2); }
    if (h < 0x10000) D.fvf = h;
    else host_log("d3d: programmable vertex shader %x set (unsupported)\n", h);
    SRET(0, 2);
}
static void dev_GetVertexShader(void) { W32(ARG(1), D.fvf); SRET(0, 2); }
static void dev_SetStreamSource(void) {
    if (recording) { if (ARG(1) == 0) { recording->stream_vb = ARG(2); recording->stream_stride = ARG(3); recording->stream_set = 1; } SRET(0, 4); }
    if (ARG(1) == 0) { D.stream_vb = ARG(2); D.stream_stride = ARG(3); }
    SRET(0, 4);
}
static void dev_GetStreamSource(void) { W32(ARG(2), D.stream_vb); W32(ARG(3), D.stream_stride); SRET(0, 4); }
static void dev_SetIndices(void) {
    if (recording) { recording->ib = ARG(1); recording->base_vertex = ARG(2); recording->ib_set = 1; SRET(0, 3); }
    D.ib = ARG(1); D.base_vertex = ARG(2); SRET(0, 3);
}
static void dev_GetIndices(void) { W32(ARG(1), D.ib); W32(ARG(2), D.base_vertex); SRET(0, 3); }
static void dev_SetCursorPosition(void) { SRET(0, 4); }
static void dev_ShowCursor(void) { SRET(0, 2); }

UNIMPL(DEV, 9, 2) UNIMPL(DEV, 10, 4) UNIMPL(DEV, 13, 3) UNIMPL(DEV, 21, 9) UNIMPL(DEV, 22, 7)
UNIMPL(DEV, 30, 2)
UNIMPL(DEV, 58, 2) UNIMPL(DEV, 59, 2) UNIMPL(DEV, 65, 4) UNIMPL(DEV, 66, 3) UNIMPL(DEV, 67, 3)
UNIMPL(DEV, 68, 2) UNIMPL(DEV, 74, 6) UNIMPL(DEV, 78, 2) UNIMPL(DEV, 79, 4) UNIMPL(DEV, 80, 4)
UNIMPL(DEV, 81, 4) UNIMPL(DEV, 82, 4) UNIMPL(DEV, 87, 3)
static void DEV_m88(void) { if (ARG(1)) host_log("d3d: pixel shader %x set (unsupported)\n", ARG(1)); SRET(0, 2); }
 UNIMPL(DEV, 89, 2)
UNIMPL(DEV, 90, 2) UNIMPL(DEV, 91, 4) UNIMPL(DEV, 92, 4) UNIMPL(DEV, 93, 4) UNIMPL(DEV, 94, 4)
UNIMPL(DEV, 95, 4) UNIMPL(DEV, 96, 2) UNIMPL(DEV, 44, 3) UNIMPL(DEV, 45, 3) UNIMPL(DEV, 46, 3)
UNIMPL(DEV, 47, 3) UNIMPL(DEV, 48, 3) UNIMPL(DEV, 49, 3)

// ---------------------------------------------------------------- resources
static void free_tex(Tex *t) {
    for (uint32_t i = 0; i < t->levels; i++) {
        Surf *s = t->lv[i];
        if (s->gbuf) heap_free(s->gbuf);
        free_obj(s->g); free(s);
    }
    if (t->gl) glDeleteTextures(1, &t->gl);
    if (t->fbo) glDeleteFramebuffers(1, &t->fbo);
    // unbind
    for (int i = 0; i < 8; i++) if (D.tex[i] == t->g) D.tex[i] = 0;
    free_obj(t->g); free(t);
}
static void tex_Release(void) {
    Tex *t = get_obj(ARG(0), T_TEX);
    if (!t) SRET(0, 1);
    int r = --t->ref;
    if (r <= 0) { free_tex(t); r = 0; }
    SRET(r, 1);
}
static void tex_GetLevelCount(void) { Tex *t = get_obj(ARG(0), T_TEX); SRET(t ? t->levels : 0, 1); }
static void put_desc(uint32_t p, Surf *s, uint32_t type) {
    W32(p, s->fmt); W32(p + 4, type); W32(p + 8, s->usage); W32(p + 12, s->pool);
    W32(p + 16, s->pitch * fmt_rows(s->fmt, s->h)); W32(p + 20, 0); W32(p + 24, s->w); W32(p + 28, s->h);
}
static void tex_GetLevelDesc(void) {
    Tex *t = get_obj(ARG(0), T_TEX);
    uint32_t l = ARG(1);
    if (!t || l >= t->levels) SRET(0x8876086cu, 3);
    put_desc(ARG(2), t->lv[l], 1);
    SRET(0, 3);
}
static void tex_GetSurfaceLevel(void) {
    Tex *t = get_obj(ARG(0), T_TEX);
    uint32_t l = ARG(1);
    if (!t || l >= t->levels) SRET(0x8876086cu, 3);
    t->lv[l]->ref++; t->ref++;
    W32(ARG(2), t->lv[l]->g);
    SRET(0, 3);
}
static void lock_surface(Surf *s, uint32_t plr, uint32_t prect) {
    if (s->kind == 2 || (s->tex && s->tex->rendered && s->level == 0)) surf_readback(s);
    if (!s->gbuf) { uint32_t n = s->pitch * fmt_rows(s->fmt, s->h); s->gbuf = heap_alloc(n); (COW(s->gbuf, (uint32_t)(n)), memset(G + s->gbuf, 0, n)); }
    uint32_t off = 0;
    if (prect) {
        uint32_t l = R32(prect), t = R32(prect + 4);
        if (is_dxt(s->fmt)) off = (t / 4) * s->pitch + (l / 4) * (s->fmt == FMT_DXT1 ? 8 : 16);
        else off = t * s->pitch + l * fmt_bpp(s->fmt);
    }
    W32(plr, s->pitch); W32(plr + 4, s->gbuf + off);
}
static void tex_LockRect(void) {
    Tex *t = get_obj(ARG(0), T_TEX);
    uint32_t l = ARG(1);
    if (!t || l >= t->levels) SRET(0x8876086cu, 5);
    lock_surface(t->lv[l], ARG(2), ARG(3));
    SRET(0, 5);
}
static void tex_UnlockRect(void) {
    Tex *t = get_obj(ARG(0), T_TEX);
    if (t && ARG(1) == 0) { t->dirty = 1; t->rendered = 0; }
    SRET(0, 2);
}
static void tex_GetType(void) { SRET(3, 1); }
static void tex_ok2(void) { SRET(0, 2); }
static void tex_GetDevice(void) { W32(ARG(1), D.g); SRET(0, 2); }
static void tex_SetPrivateData(void) { SRET(0, 5); }
static void tex_GetPrivateData(void) { SRET(0x88760870u, 4); }
static void tex_ret0_1(void) { SRET(0, 1); }

static void surf_Release(void) {
    Surf *s = get_obj(ARG(0), T_SURF);
    if (!s) SRET(0, 1);
    if (s->tex) { s->ref--; Tex *t = s->tex; int r = --t->ref; if (r <= 0) free_tex(t); SRET(r > 0 ? r : 0, 1); }
    if (s->kind == 2 || s == D.depth) SRET(1, 1);
    int r = --s->ref;
    if (r <= 0) {
        if (s->gbuf) heap_free(s->gbuf);
        if (s->rb) glDeleteRenderbuffers(1, &s->rb);
        if (D.cur_rt == s) D.cur_rt = D.bb;
        if (D.cur_ds == s) D.cur_ds = NULL;
        free_obj(s->g); free(s); r = 0;
    }
    SRET(r, 1);
}
static void surf_GetDesc(void) {
    Surf *s = get_obj(ARG(0), T_SURF);
    if (!s) SRET(0x8876086cu, 2);
    put_desc(ARG(1), s, 1);
    SRET(0, 2);
}
static void surf_LockRect(void) {
    Surf *s = get_obj(ARG(0), T_SURF);
    if (!s) SRET(0x8876086cu, 4);
    lock_surface(s, ARG(1), ARG(2));
    SRET(0, 4);
}
static void surf_UnlockRect(void) {
    Surf *s = get_obj(ARG(0), T_SURF);
    if (s) {
        if (s->kind == 2 && s->gbuf && !d3d_draw_off) {
            uint8_t *rgba = malloc((size_t)s->w * s->h * 4);
            to_rgba(s->fmt, G + s->gbuf, s->pitch, s->w, s->h, rgba);
            Surf *save = D.cur_rt; D.cur_rt = D.bb;
            blit_rgba(rgba, s->w, s->h, 0, 0);
            D.cur_rt = save;
            free(rgba);
        } else surf_mark_dirty(s);
    }
    SRET(0, 1);
}
static void surf_GetContainer(void) {
    Surf *s = get_obj(ARG(0), T_SURF);
    if (s && s->tex) { s->tex->ref++; W32(ARG(2), s->tex->g); SRET(0, 3); }
    W32(ARG(2), D.g); SRET(0, 3);
}
static void surf_ret0_4(void) { SRET(0x88760870u, 4); }

static void buf_Release(void) {
    Buf *b = get_obj(ARG(0), 0);
    if (!b) SRET(0, 1);
    int r = --b->ref;
    if (r <= 0) {
        if (D.stream_vb == b->g) D.stream_vb = 0;
        if (D.ib == b->g) D.ib = 0;
        heap_free(b->gbuf); free_obj(b->g); free(b); r = 0;
    }
    SRET(r, 1);
}
static void buf_Lock(void) {
    Buf *b = get_obj(ARG(0), 0);
    if (!b) SRET(0x8876086cu, 5);
    W32(ARG(3), b->gbuf + ARG(1));
    SRET(0, 5);
}
static void buf_Unlock(void) { SRET(0, 1); }
static void buf_GetDesc(void) {
    Buf *b = get_obj(ARG(0), 0);
    uint32_t p = ARG(1);
    if (b->type == T_VB) { W32(p, 0); W32(p + 4, 1); W32(p + 8, b->usage); W32(p + 12, b->pool); W32(p + 16, b->len); W32(p + 20, b->fmt); }
    else { W32(p, b->fmt); W32(p + 4, 7); W32(p + 8, b->usage); W32(p + 12, b->pool); W32(p + 16, b->len); }
    SRET(0, 2);
}
static void buf_GetType(void) { Buf *b = get_obj(ARG(0), 0); SRET(b && b->type == T_IB ? 7 : 6, 1); }

// ---------------------------------------------------------------- vtables
void shim_Direct3DCreate8(void) {
    if (!vt_d3d) {
        GFunc d3d[16] = { com_QueryInterface, ref_AddRef, d3d_Release, D3D_m3, d3d_GetAdapterCount, d3d_GetAdapterIdentifier,
                          d3d_GetAdapterModeCount, d3d_EnumAdapterModes, d3d_GetAdapterDisplayMode, d3d_CheckDeviceType,
                          d3d_CheckDeviceFormat, d3d_CheckDeviceMultiSampleType, d3d_CheckDepthStencilMatch,
                          d3d_GetDeviceCaps, d3d_GetAdapterMonitor, d3d_CreateDevice };
        vt_d3d = com_vtable(16, d3d, "IDirect3D8");
        GFunc dev[97] = {
            com_QueryInterface, ref_AddRef, dev_Release, dev_TestCooperativeLevel, dev_GetAvailableTextureMem,
            dev_ResourceManagerDiscardBytes, dev_GetDirect3D, dev_GetDeviceCaps, dev_GetDisplayMode, DEV_m9,
            DEV_m10, dev_SetCursorPosition, dev_ShowCursor, DEV_m13, dev_Reset, dev_Present, dev_GetBackBuffer,
            dev_GetRasterStatus, dev_SetGammaRamp, dev_GetGammaRamp, dev_CreateTexture, DEV_m21, DEV_m22,
            dev_CreateVertexBuffer, dev_CreateIndexBuffer, dev_CreateRenderTarget, dev_CreateDepthStencilSurface,
            dev_CreateImageSurface, dev_CopyRects, dev_UpdateTexture, DEV_m30, dev_SetRenderTarget,
            dev_GetRenderTarget, dev_GetDepthStencilSurface, dev_BeginScene, dev_EndScene, dev_Clear,
            dev_SetTransform, dev_GetTransform, dev_MultiplyTransform, dev_SetViewport, dev_GetViewport,
            dev_SetMaterial, dev_GetMaterial, DEV_m44, DEV_m45, DEV_m46, DEV_m47, DEV_m48, DEV_m49,
            dev_SetRenderState, dev_GetRenderState, dev_BeginStateBlock, dev_EndStateBlock, dev_ApplyStateBlock,
            dev_CaptureStateBlock, dev_DeleteStateBlock,
            dev_CreateStateBlock, DEV_m58, DEV_m59, dev_GetTexture, dev_SetTexture, dev_GetTextureStageState,
            dev_SetTextureStageState, dev_ValidateDevice, DEV_m65, DEV_m66, DEV_m67, DEV_m68,
            dev_GetCurrentTexturePalette, dev_DrawPrimitive, dev_DrawIndexedPrimitive, dev_DrawPrimitiveUP,
            dev_DrawIndexedPrimitiveUP, DEV_m74, dev_CreateVertexShader, dev_SetVertexShader, dev_GetVertexShader,
            DEV_m78, DEV_m79, DEV_m80, DEV_m81, DEV_m82, dev_SetStreamSource, dev_GetStreamSource, dev_SetIndices,
            dev_GetIndices, DEV_m87, DEV_m88, DEV_m89, DEV_m90, DEV_m91, DEV_m92, DEV_m93, DEV_m94, DEV_m95, DEV_m96 };
        vt_dev = com_vtable(97, dev, "IDirect3DDevice8");
        GFunc tex[19] = { com_QueryInterface, ref_AddRef, tex_Release, tex_GetDevice, tex_SetPrivateData, tex_GetPrivateData,
                          tex_ok2, tex_ok2, tex_ret0_1, tex_ret0_1, tex_GetType, tex_ok2, tex_ret0_1, tex_GetLevelCount,
                          tex_GetLevelDesc, tex_GetSurfaceLevel, tex_LockRect, tex_UnlockRect, tex_ok2 };
        vt_tex = com_vtable(19, tex, "IDirect3DTexture8");
        GFunc surf[11] = { com_QueryInterface, ref_AddRef, surf_Release, tex_GetDevice, tex_SetPrivateData, surf_ret0_4,
                           tex_ok2, surf_GetContainer, surf_GetDesc, surf_LockRect, surf_UnlockRect };
        vt_surf = com_vtable(11, surf, "IDirect3DSurface8");
        GFunc buf[14] = { com_QueryInterface, ref_AddRef, buf_Release, tex_GetDevice, tex_SetPrivateData, tex_GetPrivateData,
                          tex_ok2, tex_ok2, tex_ret0_1, tex_ret0_1, buf_GetType, buf_Lock, buf_Unlock, buf_GetDesc };
        vt_vb = com_vtable(14, buf, "IDirect3DVertexBuffer8");
        vt_ib = com_vtable(14, buf, "IDirect3DIndexBuffer8");
        g_d3d = com_new(vt_d3d, 16);
    }
    host_log("Direct3DCreate8(%u)\n", ARG(0));
    SRET(g_d3d, 1);
}

void gfx_shutdown(void) {}
