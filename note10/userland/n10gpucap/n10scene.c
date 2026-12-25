/* n10scene <gbm|sl> <scene> [reference file] (GPU design 31.5): one GLES 2 frame into a texture, no window surface.
 * Prints "width height tolerance swap"; with a third argument writes the pixels as glReadPixels returns them. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "n10scene: line %d: %s (egl %x gl %x)\n", __LINE__, #x, eglGetError(), glGetError()); exit(1); } } while (0)

static const float T0[] = { -0.5f, -0.5f, 0.5f, -0.5f, 0.0f, 0.5f };
static const float T1[] = { -0.25f, -0.5f, 0.75f, -0.5f, 0.25f, 0.5f };
static const float Q[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
static const float QH[] = { -0.5f, -0.5f, 0.5f, -0.5f, -0.5f, 0.5f, 0.5f, 0.5f };
static const unsigned short QH_INDEX[] = { 0, 1, 2, 2, 1, 3 };
static const float COLOURS[] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };

#define VS "attribute vec2 a_pos;\n"
#define FS "precision mediump float;\n"
static const char *vs_pos = VS "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); }";
static const char *vs_mat = VS "uniform mat4 u_m;\nvoid main() { gl_Position = u_m * vec4(a_pos, 0.0, 1.0); }";
static const char *vs_z = VS "uniform float u_z;\nvoid main() { gl_Position = vec4(a_pos, u_z, 1.0); }";
static const char *vs_vary = VS "attribute vec3 a_col;\nvarying vec3 v_col;\nvoid main() { v_col = a_col; gl_Position = vec4(a_pos, 0.0, 1.0); }";
static const char *vs_tex = VS "varying vec2 v_uv;\nvoid main() { v_uv = a_pos * 0.5 + 0.5; gl_Position = vec4(a_pos, 0.0, 1.0); }";
static const char *fs_red = FS "void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }";
static const char *fs_green = FS "void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }";
static const char *fs_half = FS "void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 0.5); }";
static const char *fs_uni = FS "uniform vec4 u_c;\nvoid main() { gl_FragColor = u_c; }";
static const char *fs_vary = FS "varying vec3 v_col;\nvoid main() { gl_FragColor = vec4(v_col, 1.0); }";
static const char *fs_tex = "precision highp float;\nvarying vec2 v_uv;\nuniform sampler2D u_t;\nvoid main() { gl_FragColor = texture2D(u_t, v_uv); }";

static GLuint program(const char *vs, const char *fs)
{
    GLuint p = glCreateProgram();
    const char *src[2] = { vs, fs };
    const GLenum type[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };
    GLint ok = 0;
    for (int i = 0; i < 2; i++) {
        GLuint s = glCreateShader(type[i]);
        glShaderSource(s, 1, &src[i], NULL);
        glCompileShader(s);
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        CHECK(ok);
        glAttachShader(p, s);
    }
    glBindAttribLocation(p, 0, "a_pos");
    glBindAttribLocation(p, 1, "a_col");
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    CHECK(ok);
    return p;
}

static void attribute(GLuint at, int n, const float *data, size_t bytes)
{
    GLuint b;
    glGenBuffers(1, &b);
    glBindBuffer(GL_ARRAY_BUFFER, b);
    glBufferData(GL_ARRAY_BUFFER, bytes, data, GL_STATIC_DRAW);
    glVertexAttribPointer(at, n, GL_FLOAT, GL_FALSE, 0, NULL);
    glEnableVertexAttribArray(at);
}
#define SHAPE(a) attribute(0, 2, a, sizeof(a))

static GLuint texture(GLenum format, int size, const unsigned char *data)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, format, size, size, 0, format, GL_UNSIGNED_BYTE, data);
    return t;
}

/* texel (x, y) = (step x, step y, 255 - step x, 255) */
static void ramp_texture(int size, int step)
{
    unsigned char *d = malloc((size_t)size * size * 4);
    CHECK(d);
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            unsigned char *p = d + (y * size + x) * 4;
            p[0] = x * step; p[1] = y * step; p[2] = 255 - x * step; p[3] = 255;
        }
    texture(GL_RGBA, size, d);
    free(d);
}

static void context(int surfaceless)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC get = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy;
    CHECK(get);
    if (surfaceless) {
        dpy = get(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    } else {
        int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        CHECK(fd >= 0);
        struct gbm_device *gbm = gbm_create_device(fd);
        CHECK(gbm);
        dpy = get(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    }
    CHECK(dpy != EGL_NO_DISPLAY);
    CHECK(eglInitialize(dpy, NULL, NULL));
    CHECK(eglBindAPI(EGL_OPENGL_ES_API));
    const EGLint attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attr);
    CHECK(ctx != EGL_NO_CONTEXT);
    CHECK(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    fprintf(stderr, "n10scene: %s / %s\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
}

static void draw(GLuint p, GLenum mode, int n)
{
    glUseProgram(p);
    glDrawArrays(mode, 0, n);
}

/* 63 triangles, one in every 8 x 8 pixel cell but the last: pixels (x0+1, y0+1), (x0+7, y0+1), (x0+1, y0+6) (GPU design 34.5) */
static void cells_shape(int coloured)
{
    static float pos[63 * 6], col[63 * 9];
    for (int c = 0; c < 63; c++) {
        float x0 = 8 * (c % 8), y0 = 8 * (c / 8);
        const float px[6] = { x0 + 1, y0 + 1, x0 + 7, y0 + 1, x0 + 1, y0 + 6 };
        for (int k = 0; k < 6; k++)
            pos[c * 6 + k] = px[k] / 32.0f - 1.0f;
        for (int k = 0; k < 3; k++) {
            col[c * 9 + k * 3] = ((c % 8) * 32 + 16) / 255.0f;
            col[c * 9 + k * 3 + 1] = ((c / 8) * 32 + 16) / 255.0f;
            col[c * 9 + k * 3 + 2] = 1.0f;
        }
    }
    attribute(0, 2, pos, sizeof(pos));
    if (coloured)
        attribute(1, 3, col, sizeof(col));
}

int main(int argc, char **argv)
{
    static const char *const names[] = { "clear", "tri", "trin", "two", "idx", "uni", "scis", "vary", "tex", "blend", "depth", "bgra", "spill", "big", "bigtex", "cells", "cellsv" };
    CHECK(argc >= 3);
    int surfaceless = !strcmp(argv[1], "sl");
    CHECK(surfaceless || !strcmp(argv[1], "gbm"));
    const char *s = argv[2];
    int known = 0;
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        known |= !strcmp(s, names[i]);
    CHECK(known);
#define IS(n) (!strcmp(s, n))
    int size = IS("big") || IS("bigtex") ? 512 : 64;
    int swap = IS("bgra");
    int tolerance = IS("vary") || IS("spill") || IS("cellsv") ? 3 : IS("blend") ? 2 : 0;
    context(surfaceless);

    GLuint fbo, depth;
    GLuint target = texture(swap ? GL_BGRA_EXT : GL_RGBA, size, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    if (IS("depth")) {
        glGenRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, size, size);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    }
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glViewport(0, 0, size, size);

    if (IS("clear")) {
        glClearColor(0x11 / 255.0f, 0x22 / 255.0f, 0x33 / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    } else {
        glDisable(GL_DITHER);
        glClearColor(0, 0, 1, 1);
        glClearDepthf(1.0f);
        glClear(GL_COLOR_BUFFER_BIT | (IS("depth") ? GL_DEPTH_BUFFER_BIT : 0));
    }

    if (IS("tri") || IS("trin") || IS("bgra")) {
        SHAPE(T0);
        draw(program(vs_pos, fs_red), GL_TRIANGLES, 3);
    } else if (IS("two")) {
        GLuint a = program(vs_pos, fs_red), b = program(vs_pos, fs_green);
        SHAPE(T0);
        draw(a, GL_TRIANGLES, 3);
        SHAPE(T1);
        draw(b, GL_TRIANGLES, 3);
    } else if (IS("idx")) {
        GLuint e;
        SHAPE(QH);
        glGenBuffers(1, &e);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(QH_INDEX), QH_INDEX, GL_STATIC_DRAW);
        glUseProgram(program(vs_pos, fs_green));
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
    } else if (IS("uni")) {
        static const float m[16] = { -1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        GLuint p = program(vs_mat, fs_uni);
        SHAPE(T0);
        glUseProgram(p);
        glUniformMatrix4fv(glGetUniformLocation(p, "u_m"), 1, GL_FALSE, m);
        glUniform4f(glGetUniformLocation(p, "u_c"), 0, 1, 0, 1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    } else if (IS("scis")) {
        SHAPE(Q);
        glEnable(GL_SCISSOR_TEST);
        glScissor(8, 8, 16, 32);
        draw(program(vs_pos, fs_green), GL_TRIANGLE_STRIP, 4);
        glDisable(GL_SCISSOR_TEST);
    } else if (IS("vary") || IS("spill")) {
        SHAPE(T0);
        attribute(1, 3, COLOURS, sizeof(COLOURS));
        draw(program(vs_vary, fs_vary), GL_TRIANGLES, 3);
    } else if (IS("tex") || IS("bigtex")) {
        GLuint p = program(vs_tex, fs_tex);
        ramp_texture(IS("tex") ? 16 : 64, IS("tex") ? 16 : 4);
        SHAPE(Q);
        glUseProgram(p);
        glUniform1i(glGetUniformLocation(p, "u_t"), 0);
        if (IS("bigtex")) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    } else if (IS("blend")) {
        SHAPE(T0);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        draw(program(vs_pos, fs_half), GL_TRIANGLES, 3);
    } else if (IS("depth")) {
        GLuint a = program(vs_z, fs_green), b = program(vs_z, fs_red);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        SHAPE(T0);
        glUseProgram(a);
        glUniform1f(glGetUniformLocation(a, "u_z"), -0.5f);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        SHAPE(T1);
        glUseProgram(b);
        glUniform1f(glGetUniformLocation(b, "u_z"), 0.5f);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    } else if (IS("big")) {
        SHAPE(Q);
        draw(program(vs_pos, fs_green), GL_TRIANGLE_STRIP, 4);
    } else if (IS("cells") || IS("cellsv")) {
        cells_shape(IS("cellsv"));
        draw(IS("cellsv") ? program(vs_vary, fs_vary) : program(vs_pos, fs_red), GL_TRIANGLES, 189);
    }

    glFinish();
    CHECK(glGetError() == GL_NO_ERROR);
    if (argc > 3) {
        size_t bytes = (size_t)size * size * 4;
        unsigned char *px = malloc(bytes);
        CHECK(px);
        glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, px);
        CHECK(glGetError() == GL_NO_ERROR);
        FILE *f = fopen(argv[3], "wb");
        CHECK(f);
        CHECK(fwrite(px, 1, bytes, f) == bytes);
        CHECK(!fclose(f));
    }
    printf("%d %d %d %d\n", size, size, tolerance, swap);
    return 0;
}
