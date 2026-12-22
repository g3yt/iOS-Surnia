/*
 * The GPU speed test shared by iOS (GL Demo, gldemo.c) and stock Android
 * (gpu/test/bench_android.c): the same GL ES 2.0 scenes off screen at the
 * screen's size, so the two drivers can be compared on this phone. Needs a
 * current ES 2.0 context; the includer defines BENCH_SAY(fmt, ...) and
 * bench_now() (seconds). Changes GL state: the caller sets its own again.
 *
 * Every frame goes to the other of two targets and is flushed, so no frame
 * can be dropped as overwritten. A scene runs for about BENCH_SECS and ends
 * with a glReadPixels, which waits for the GPU. "cpu" is the time spent
 * making the calls; "sum" is over pixels of a fixed frame (the picture must
 * be the same on both, give or take rounding: sums are of 5-bit colours).
 */
#define BENCH_W 640
#define BENCH_H 1136
#define BENCH_SECS 1.5

static GLuint bn_fb[2], bn_tex[2], bn_pic, bn_small, bn_vbo;
static GLuint bn_flat, bn_texp, bn_alu, bn_spr;
static GLint bn_flat_xf, bn_flat_col, bn_tex_xf, bn_tex_a, bn_alu_xf, bn_alu_t;
static uint32_t bn_px[256 * 256];
static int bn_bad;
static uint32_t bn_sum[16];     /* the last run's pictures */

static GLuint bn_shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[400] = "";
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        BENCH_SAY("bench: shader failed: %s", log);
        bn_bad = 1;
    }
    return s;
}

static GLuint bn_program2(const char *vs, const char *fs)
{
    GLuint p = glCreateProgram();
    GLint ok = 0;
    glAttachShader(p, bn_shader(GL_VERTEX_SHADER, vs));
    glAttachShader(p, bn_shader(GL_FRAGMENT_SHADER, fs));
    glBindAttribLocation(p, 0, "pos");
    glBindAttribLocation(p, 1, "tc");
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        BENCH_SAY("bench: link failed");
        bn_bad = 1;
    }
    return p;
}

static GLuint bn_program(const char *fs)
{
    return bn_program2("attribute vec2 pos;\nuniform vec4 xf;\nvarying vec2 uv;\n"
                       "void main() { uv = pos; gl_Position = vec4(pos * xf.zw + xf.xy, 0.0, 1.0); }\n", fs);
}

static GLuint bn_texture(int w, int h, const void *px, GLint filter)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    return t;
}

#define BN_GRID 100             /* 100 x 100 squares of two triangles: 20000 */
static GLfloat bn_grid[BN_GRID * BN_GRID * 12];

static void bn_setup(void)
{
    bn_flat = bn_program("precision mediump float;\nuniform vec4 col;\nvoid main() { gl_FragColor = col; }\n");
    bn_texp = bn_program("precision mediump float;\nvarying vec2 uv;\nuniform sampler2D s;\nuniform float a;\n"
                         "void main() { gl_FragColor = texture2D(s, uv) * a; }\n");
    bn_alu = bn_program("precision mediump float;\nvarying vec2 uv;\nuniform float t;\nvoid main() {\n"
                        "  vec3 c = vec3(uv, t);\n"
                        "  for (int i = 0; i < 12; i++)\n"
                        "    c = fract(c.yzx * 1.7 + c * c * 0.5 + 0.13);\n"
                        "  gl_FragColor = vec4(c, 1.0);\n}\n");
    bn_spr = bn_program2("attribute vec2 pos, tc;\nvarying vec2 uv;\n"
                         "void main() { uv = tc; gl_Position = vec4(pos, 0.0, 1.0); }\n",
                         "precision mediump float;\nvarying vec2 uv;\nuniform sampler2D s;\n"
                         "void main() { gl_FragColor = texture2D(s, uv) * 0.5; }\n");
    bn_flat_xf = glGetUniformLocation(bn_flat, "xf");
    bn_flat_col = glGetUniformLocation(bn_flat, "col");
    bn_tex_xf = glGetUniformLocation(bn_texp, "xf");
    bn_tex_a = glGetUniformLocation(bn_texp, "a");
    bn_alu_xf = glGetUniformLocation(bn_alu, "xf");
    bn_alu_t = glGetUniformLocation(bn_alu, "t");
    for (int i = 0; i < 256 * 256; i++)
        bn_px[i] = 0xff000000u | (uint32_t)(i & 255) << 16 | (uint32_t)(i >> 8) << 8 | (uint32_t)((i ^ (i >> 8)) & 255);
    bn_small = bn_texture(256, 256, bn_px, GL_LINEAR);
    /* with pixels at once: iOS may then put it into tiles (gpu/gli/tiles.c) */
    static uint32_t blank[BENCH_W * BENCH_H];
    bn_pic = bn_texture(BENCH_W, BENCH_H, blank, GL_LINEAR);
    for (int y = 0; y < BENCH_H; y += 142)      /* 8 rows, 3 columns of the picture; the rest too */
        for (int x = 0; x < BENCH_W; x += 256)
            glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, BENCH_W - x < 256 ? BENCH_W - x : 256, 142, GL_RGBA,
                            GL_UNSIGNED_BYTE, bn_px);
    glGenFramebuffers(2, bn_fb);
    for (int i = 0; i < 2; i++) {
        bn_tex[i] = bn_texture(BENCH_W, BENCH_H, NULL, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, bn_fb[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, bn_tex[i], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            BENCH_SAY("bench: target incomplete");
            bn_bad = 1;
        }
    }
    GLfloat *g = bn_grid;
    for (int y = 0; y < BN_GRID; y++)
        for (int x = 0; x < BN_GRID; x++) {
            float s = 1.0f / BN_GRID, x0 = (float)x * s, y0 = (float)y * s, x1 = x0 + s * 0.8f, y1 = y0 + s * 0.8f;
            GLfloat v[12] = { x0, y0, x1, y0, x0, y1, x1, y0, x1, y1, x0, y1 };
            for (int i = 0; i < 12; i++)
                *g++ = v[i];
        }
    glGenBuffers(1, &bn_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, bn_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof bn_grid, bn_grid, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

static const GLfloat bn_unit[] = { 0, 0, 1, 0, 0, 1, 1, 1 };

static void bn_quad(void)
{
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, bn_unit);
}

/* f: the frame's number, so frames differ a little. */
static void bn_clear(int f) { (void)f; }

static void bn_fill(int f)
{
    bn_quad();
    glEnable(GL_BLEND);         /* or hidden quads would cost nothing */
    glUseProgram(bn_flat);
    glUniform4f(bn_flat_xf, -1, -1, 2, 2);
    for (int i = 0; i < 8; i++) {
        glUniform4f(bn_flat_col, 0.1f * (float)(i & 3), 0.05f * (float)(f & 7), 0.1f, 0.5f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

static void bn_picture(int f)
{
    bn_quad();
    glUseProgram(bn_texp);
    glBindTexture(GL_TEXTURE_2D, bn_pic);
    glUniform1f(bn_tex_a, 1);
    glUniform4f(bn_tex_xf, -1, -1 - 0.01f * (float)(f & 7), 2, 2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void bn_layers(int f)
{
    bn_quad();
    glEnable(GL_BLEND);
    glUseProgram(bn_texp);
    glBindTexture(GL_TEXTURE_2D, bn_pic);
    glUniform1f(bn_tex_a, 0.5f);
    for (int i = 0; i < 6; i++) {
        glUniform4f(bn_tex_xf, -1 + 0.05f * (float)i, -1 - 0.01f * (float)(f & 7), 2, 2);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

/* A game's sprites: 60 of the picture's 640x1136, small and turned, so rows of
 * the screen cross rows of the texture (what a tiled layout is for). */
static void bn_sprites(int f)
{
    static GLfloat q[60 * 6 * 2], uv[60 * 6 * 2];
    static const GLfloat k[12] = { 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 0, 1 };
    float c = 0.955336f, s = 0.295520f;
    for (int i = 0; i < 60; i++) {
        float n = c * 0.995004f - s * 0.0998334f;       /* 0.1 rad further (no libm on Android's build) */
        s = s * 0.995004f + c * 0.0998334f;
        c = n;
        float x = -0.8f + 0.32f * (float)(i % 6) + 0.002f * (float)(f & 7), y = -0.9f + 0.2f * (float)(i / 6);
        for (int j = 0; j < 6; j++) {
            float u = (k[2 * j] - 0.5f) * 0.5f, v = (k[2 * j + 1] - 0.5f) * 0.5f;
            q[12 * i + 2 * j] = x + c * u - s * v;
            q[12 * i + 2 * j + 1] = y + (s * u + c * v) * 0.5625f;
            uv[12 * i + 2 * j] = k[2 * j] * 0.25f + 0.125f * (float)(i % 6);
            uv[12 * i + 2 * j + 1] = k[2 * j + 1] * 0.14f + 0.08f * (float)(i / 6);
        }
    }
    glEnable(GL_BLEND);
    glUseProgram(bn_spr);
    glBindTexture(GL_TEXTURE_2D, bn_pic);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uv);
    glEnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLES, 0, 60 * 6);
    glDisableVertexAttribArray(1);
}

static void bn_draws(int f)
{
    bn_quad();
    glEnable(GL_BLEND);
    glUseProgram(bn_texp);
    glBindTexture(GL_TEXTURE_2D, bn_small);
    for (int i = 0; i < 400; i++) {
        glUniform1f(bn_tex_a, 0.5f + 0.001f * (float)i);
        glUniform4f(bn_tex_xf, -1 + 0.1f * (float)(i % 20), -1 + 0.1f * (float)(i / 20) + 0.001f * (float)(f & 7), 0.08f,
                    0.08f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

static void bn_tris(int f)
{
    glBindBuffer(GL_ARRAY_BUFFER, bn_vbo);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    glUseProgram(bn_flat);
    glUniform4f(bn_flat_xf, -1, -1 + 0.001f * (float)(f & 7), 2, 2);
    glUniform4f(bn_flat_col, 1, 0.5f, 0, 1);
    glDrawArrays(GL_TRIANGLES, 0, BN_GRID * BN_GRID * 6);
}

static void bn_math(int f)
{
    bn_quad();
    glUseProgram(bn_alu);
    glUniform4f(bn_alu_xf, -1, -1, 2, 2);
    glUniform1f(bn_alu_t, 0.1f * (float)(f & 7));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void bn_upload(int f)
{
    bn_quad();
    glUseProgram(bn_texp);
    glBindTexture(GL_TEXTURE_2D, bn_small);
    bn_px[0] = 0xff000000u | (uint32_t)(f & 255);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, bn_px);
    glUniform1f(bn_tex_a, 1);
    glUniform4f(bn_tex_xf, -1, -1, 0.8f, 0.45f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static const struct { const char *name; void (*draw)(int); int exact; } bn_scene[] = {
    { "8 full-screen blends", bn_fill, 1 },
    { "1 full-screen picture", bn_picture, 1 },
    { "6 blended pictures", bn_layers, 1 },
    { "400 small draws", bn_draws, 1 },
    { "60 turned sprites", bn_sprites, 0 },
    { "20000 triangles", bn_tris, 1 },
    { "heavy shader maths", bn_math, 0 },       /* chaotic: rounding differs */
    { "256x256 upload a frame", bn_upload, 1 },
    /* last: thousands of tiny frames, which filled the GPU's memory twice (2026-12-22) */
    { "clear only", bn_clear, 1 },
};
#define BN_SCENES (int)(sizeof bn_scene / sizeof bn_scene[0])

static void bn_frame(int s, int f)
{
    glBindFramebuffer(GL_FRAMEBUFFER, bn_fb[f & 1]);
    glViewport(0, 0, BENCH_W, BENCH_H);
    glDisable(GL_BLEND);
    glClearColor(0.2f, 0.4f, 0.05f * (float)(f & 7), 1);
    glClear(GL_COLOR_BUFFER_BIT);
    bn_scene[s].draw(f);
}

/* fps[]: one figure a scene. Returns 0 when everything worked. */
static int bench_run(float fps[])
{
    static uint32_t row[BENCH_W];
    uint32_t px;
    bn_bad = 0;
    BENCH_SAY("bench: %s, %s, %dx%d", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION),
              BENCH_W, BENCH_H);
    while (glGetError())
        ;
    bn_setup();
    for (int s = 0; s < BN_SCENES && !bn_bad; s++) {
        /* a fixed frame, for the picture check, and to compile and load everything */
        bn_frame(s, 2);
        uint32_t sum = 0;
        for (int y = 40; y < BENCH_H; y += 88) {
            glReadPixels(0, y, BENCH_W, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
            for (int x = 7; x < BENCH_W; x += 16)
                sum += (row[x] & 255u) / 8u + (row[x] >> 8 & 255u) / 8u + (row[x] >> 16 & 255u) / 8u;
        }
        bn_sum[s] = sum;
        for (int f = 0; f < 6; f++) {
            bn_frame(s, f);
            glFlush();
        }
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
        double t0 = bench_now(), cpu = 0, t;
        int n = 0;
        do {
            double c0 = bench_now();
            bn_frame(s, n++);
            glFlush();
            t = bench_now();
            cpu += t - c0;
        } while (t - t0 < BENCH_SECS);
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
        double all = bench_now() - t0;
        fps[s] = (float)(n / all);
        BENCH_SAY("bench: %-24s %7.1f fps  %6.2f ms a frame  calls %6.2f ms  sum %u%s", bn_scene[s].name, n / all,
                  all * 1e3 / n, cpu * 1e3 / n, sum, bn_scene[s].exact ? "" : " (not comparable)");
    }
    GLenum e = glGetError();
    if (e)
        BENCH_SAY("bench: GL error %#x", e);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_BLEND);
    glDeleteFramebuffers(2, bn_fb);
    glDeleteTextures(2, bn_tex);
    glDeleteTextures(1, &bn_pic);
    glDeleteTextures(1, &bn_small);
    glDeleteBuffers(1, &bn_vbo);
    glDeleteProgram(bn_flat);
    glDeleteProgram(bn_texp);
    glDeleteProgram(bn_alu);
    glDeleteProgram(bn_spr);
    BENCH_SAY("bench: %s", bn_bad || e ? "FAILED" : "done");
    return bn_bad || e;
}
