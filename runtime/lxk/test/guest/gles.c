// GL/EGL thunks (gfx/thunk) -> host ANGLE: EGL surfaceless display, 64x64 pbuffer, GLES3 context; clear + a shader
// with float uniforms draws a triangle, glReadPixels checks it. Stack-argument marshalling: glTexImage2D (pointer on
// the stack), glTexSubImage3D (format/type/pixels: Apple packs them at 0/4/8, Linux at 0/8/16) and
// glBlitFramebuffer (mask/filter: 0/4 vs 0/8), each checked through the pixels it produces. Prints "gles ok".
// Linked against /usr/lib/fairyland/lib{EGL,GLESv2} (build.sh); own declarations, no GL headers in the sysroot.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *EGLDisplay, *EGLConfig, *EGLSurface, *EGLContext;
typedef int32_t EGLint;
typedef intptr_t EGLAttrib;
EGLDisplay eglGetPlatformDisplay(unsigned platform, void *native, const EGLAttrib *attribs);
unsigned eglInitialize(EGLDisplay, EGLint *, EGLint *);
const char *eglQueryString(EGLDisplay, EGLint);
unsigned eglBindAPI(unsigned);
unsigned eglChooseConfig(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
EGLSurface eglCreatePbufferSurface(EGLDisplay, EGLConfig, const EGLint *);
EGLContext eglCreateContext(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
unsigned eglMakeCurrent(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
EGLint eglGetError(void);
void *eglGetProcAddress(const char *);
unsigned eglTerminate(EGLDisplay);

const unsigned char *glGetString(unsigned);
unsigned glGetError(void);
void glViewport(int, int, int, int);
void glClearColor(float, float, float, float);
void glClear(unsigned);
unsigned glCreateShader(unsigned);
void glShaderSource(unsigned, int, const char *const *, const int *);
void glCompileShader(unsigned);
void glGetShaderiv(unsigned, unsigned, int *);
void glGetShaderInfoLog(unsigned, int, int *, char *);
unsigned glCreateProgram(void);
void glAttachShader(unsigned, unsigned);
void glLinkProgram(unsigned);
void glGetProgramiv(unsigned, unsigned, int *);
void glUseProgram(unsigned);
int glGetUniformLocation(unsigned, const char *);
int glGetAttribLocation(unsigned, const char *);
void glUniform1f(int, float);
void glUniform4f(int, float, float, float, float);
void glGenBuffers(int, unsigned *);
void glBindBuffer(unsigned, unsigned);
void glBufferData(unsigned, intptr_t, const void *, unsigned);
void glVertexAttribPointer(unsigned, int, unsigned, unsigned char, int, const void *);
void glEnableVertexAttribArray(unsigned);
void glDrawArrays(unsigned, int, int);
void glReadPixels(int, int, int, int, unsigned, unsigned, void *);
void glGenTextures(int, unsigned *);
void glBindTexture(unsigned, unsigned);
void glTexParameteri(unsigned, unsigned, int);
void glTexImage2D(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
void glTexImage3D(unsigned, int, int, int, int, int, int, unsigned, unsigned, const void *);
void glTexSubImage3D(unsigned, int, int, int, int, int, int, int, unsigned, unsigned, const void *);
void glGenFramebuffers(int, unsigned *);
void glBindFramebuffer(unsigned, unsigned);
void glFramebufferTexture2D(unsigned, unsigned, unsigned, unsigned, int);
void glFramebufferTextureLayer(unsigned, unsigned, unsigned, int, int);
unsigned glCheckFramebufferStatus(unsigned);
void glBlitFramebuffer(int, int, int, int, int, int, int, int, unsigned, unsigned);

enum {
	EGL_NONE = 0x3038, EGL_EXTENSIONS = 0x3055, EGL_PLATFORM_SURFACELESS_MESA = 0x31DD, EGL_SURFACE_TYPE = 0x3033,
	EGL_PBUFFER_BIT = 1, EGL_RENDERABLE_TYPE = 0x3040, EGL_OPENGL_ES3_BIT = 0x40, EGL_RED_SIZE = 0x3024,
	EGL_GREEN_SIZE = 0x3023, EGL_BLUE_SIZE = 0x3022, EGL_ALPHA_SIZE = 0x3021, EGL_WIDTH = 0x3057, EGL_HEIGHT = 0x3056,
	EGL_CONTEXT_CLIENT_VERSION = 0x3098, EGL_OPENGL_ES_API = 0x30A0,
	GL_RENDERER = 0x1F01, GL_VERSION = 0x1F02, GL_COLOR_BUFFER_BIT = 0x4000, GL_TRIANGLES = 4, GL_FLOAT = 0x1406,
	GL_UNSIGNED_BYTE = 0x1401, GL_RGBA = 0x1908, GL_RGBA8 = 0x8058, GL_ARRAY_BUFFER = 0x8892, GL_STATIC_DRAW = 0x88E4,
	GL_VERTEX_SHADER = 0x8B31, GL_FRAGMENT_SHADER = 0x8B30, GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82,
	GL_TEXTURE_2D = 0x0DE1, GL_TEXTURE_2D_ARRAY = 0x8C1A, GL_TEXTURE_MIN_FILTER = 0x2801, GL_TEXTURE_MAG_FILTER = 0x2800,
	GL_NEAREST = 0x2600, GL_FRAMEBUFFER = 0x8D40, GL_READ_FRAMEBUFFER = 0x8CA8, GL_DRAW_FRAMEBUFFER = 0x8CA9,
	GL_COLOR_ATTACHMENT0 = 0x8CE0, GL_FRAMEBUFFER_COMPLETE = 0x8CD5,
};

static void fail(const char *what) {
	printf("gles FAIL: %s (egl %#x, gl %#x)\n", what, eglGetError(), glGetError());
	exit(1);
}
#define CHECK(c, what) do { if (!(c)) fail(what); } while (0)
#define GLOK(what) do { unsigned e_ = glGetError(); if (e_) { printf("gles FAIL: %s: GL error %#x\n", what, e_); exit(1); } } while (0)

static int near(const uint8_t *p, int r, int g, int b, int a) {
	return abs(p[0] - r) <= 2 && abs(p[1] - g) <= 2 && abs(p[2] - b) <= 2 && abs(p[3] - a) <= 2;
}

static unsigned shader(unsigned type, const char *src) {
	unsigned s = glCreateShader(type);
	int ok = 0;
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) { char log[512] = ""; glGetShaderInfoLog(s, sizeof log, NULL, log); printf("shader: %s\n", log); fail("compile"); }
	return s;
}

int main(void) {
	EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
	EGLint maj = 0, min = 0, n = 0;
	CHECK(d, "eglGetPlatformDisplay(surfaceless)");
	CHECK(eglInitialize(d, &maj, &min), "eglInitialize");
	const char *cx = eglQueryString(NULL, EGL_EXTENSIONS);
	CHECK(cx && strstr(cx, "EGL_MESA_platform_surfaceless"), "client extensions");
	CHECK(eglGetProcAddress("glUniform4f") == (void *)glUniform4f, "eglGetProcAddress(glUniform4f)");
	CHECK(!eglGetProcAddress("glNoSuchFunction"), "eglGetProcAddress(unknown)");
	CHECK(eglBindAPI(EGL_OPENGL_ES_API), "eglBindAPI");
	static const EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
	                            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
	EGLConfig cfg;
	CHECK(eglChooseConfig(d, ca, &cfg, 1, &n) && n == 1, "eglChooseConfig");
	static const EGLint sa[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE}, xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
	EGLSurface s = eglCreatePbufferSurface(d, cfg, sa);
	CHECK(s, "eglCreatePbufferSurface");
	EGLContext c = eglCreateContext(d, cfg, NULL, xa);
	CHECK(c, "eglCreateContext");
	CHECK(eglMakeCurrent(d, s, s, c), "eglMakeCurrent");

	// clear + triangle (lower left half) with float uniforms
	glViewport(0, 0, 64, 64);
	glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	unsigned p = glCreateProgram();
	glAttachShader(p, shader(GL_VERTEX_SHADER,
	                         "attribute vec2 pos; uniform float k; void main() { gl_Position = vec4(pos * k, 0.0, 1.0); }"));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, "precision mediump float; uniform vec4 col; void main() { gl_FragColor = col; }"));
	glLinkProgram(p);
	int ok = 0;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	CHECK(ok, "link");
	glUseProgram(p);
	glUniform1f(glGetUniformLocation(p, "k"), 2.0f);  // vertices below are halved
	glUniform4f(glGetUniformLocation(p, "col"), 1.0f, 0.0f, 0.5f, 1.0f);
	static const float tri[] = {-0.5f, -0.5f, 0.5f, -0.5f, -0.5f, 0.5f};
	unsigned vb, loc = (unsigned)glGetAttribLocation(p, "pos");
	glGenBuffers(1, &vb);
	glBindBuffer(GL_ARRAY_BUFFER, vb);
	glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
	glVertexAttribPointer(loc, 2, GL_FLOAT, 0, 0, NULL);
	glEnableVertexAttribArray(loc);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	static uint8_t px[64 * 64 * 4];
	glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, px);
	GLOK("draw");
	const uint8_t *in = px + (4 * 64 + 4) * 4, *out = px + (60 * 64 + 60) * 4;
	if (!near(in, 255, 0, 128, 255) || !near(out, 64, 128, 191, 255)) {
		printf("pixels: in %d %d %d %d, out %d %d %d %d\n", in[0], in[1], in[2], in[3], out[0], out[1], out[2], out[3]);
		fail("triangle pixels");
	}

	// glTexImage2D (9 args: pixels on the stack), read back through an FBO
	static const uint8_t t2[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
	unsigned tex[2], fb[2];
	uint8_t rb[16];
	glGenTextures(2, tex);
	glGenFramebuffers(2, fb);
	glBindTexture(GL_TEXTURE_2D, tex[0]);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, t2);
	glBindFramebuffer(GL_FRAMEBUFFER, fb[0]);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[0], 0);
	CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "fbo 2d");
	glReadPixels(0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, rb);
	GLOK("glTexImage2D");
	CHECK(!memcmp(rb, t2, 16), "glTexImage2D pixels");

	// glTexImage3D (10 args) + glTexSubImage3D (11 args: format, type, pixels on the stack) into layer 1
	static const uint8_t t3[16] = {200, 10, 20, 255, 30, 210, 40, 255, 50, 60, 220, 255, 70, 80, 90, 230};
	glBindTexture(GL_TEXTURE_2D_ARRAY, tex[1]);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 2, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 1, 2, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, t3);
	GLOK("glTexSubImage3D");
	glBindFramebuffer(GL_FRAMEBUFFER, fb[1]);
	glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex[1], 0, 1);
	CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "fbo layer");
	glReadPixels(0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, rb);
	CHECK(!memcmp(rb, t3, 16), "glTexSubImage3D pixels");

	// glBlitFramebuffer (10 args: mask, filter on the stack): layer 1 scaled into (10,10)-(20,20) of the pbuffer
	glBindFramebuffer(GL_READ_FRAMEBUFFER, fb[1]);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
	glBlitFramebuffer(0, 0, 2, 2, 10, 10, 20, 20, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	GLOK("glBlitFramebuffer");
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rb);
	CHECK(!memcmp(rb, t3 + 12, 4), "glBlitFramebuffer pixels");  // texel (1,1)
	GLOK("end");
	printf("gles ok EGL %d.%d, %s, %s\n", maj, min, glGetString(GL_RENDERER), glGetString(GL_VERSION));
	eglMakeCurrent(d, NULL, NULL, NULL);
	eglTerminate(d);
	return 0;
}
