// S9: OpenGL ES 3 through ANGLE's Metal backend (prebuilt, see fetch_angle.sh).
// Host: EGL window surface on a CALayer in our window, rotating triangle for 10 s, fps logged.
// Extension: offscreen pbuffer, one triangle, glReadPixels checks the colour; guest GL will live in extensions.
#define EGL_EGLEXT_PROTOTYPES
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES3/gl3.h>
#include "run.h"
#include "s5priv.h"

#define S9_SECONDS 10

// All gl* calls go through eglGetProcAddress. In the extension, xtool embeds ANGLE twice (app and appex Frameworks):
// our direct gl* imports bound to the app's libGLESv2 while libEGL loaded the appex's, so the context made current
// by EGL was not visible to our calls (run 21: GL_RENDERER NULL). Guest thunks will resolve GL the same way.
#define S9_GL(X) X(glCreateShader) X(glShaderSource) X(glCompileShader) X(glGetShaderiv) X(glGetShaderInfoLog) X(glCreateProgram) X(glAttachShader) X(glBindAttribLocation) X(glLinkProgram) X(glGetProgramiv) X(glUseProgram) X(glGetUniformLocation) X(glGenBuffers) X(glBindBuffer) X(glBufferData) X(glVertexAttribPointer) X(glEnableVertexAttribArray) X(glGetError) X(glGetString) X(glClearColor) X(glClear) X(glUniform1f) X(glDrawArrays) X(glReadPixels) X(glFinish)
#define S9_PTR(n) static __typeof__(&n) p_##n;
S9_GL(S9_PTR)
static void s9_load_gl(void) {
#define S9_LOAD(n) p_##n = (__typeof__(&n))eglGetProcAddress(#n);
	S9_GL(S9_LOAD)
}
#define glCreateShader p_glCreateShader
#define glShaderSource p_glShaderSource
#define glCompileShader p_glCompileShader
#define glGetShaderiv p_glGetShaderiv
#define glGetShaderInfoLog p_glGetShaderInfoLog
#define glCreateProgram p_glCreateProgram
#define glAttachShader p_glAttachShader
#define glBindAttribLocation p_glBindAttribLocation
#define glLinkProgram p_glLinkProgram
#define glGetProgramiv p_glGetProgramiv
#define glUseProgram p_glUseProgram
#define glGetUniformLocation p_glGetUniformLocation
#define glGenBuffers p_glGenBuffers
#define glBindBuffer p_glBindBuffer
#define glBufferData p_glBufferData
#define glVertexAttribPointer p_glVertexAttribPointer
#define glEnableVertexAttribArray p_glEnableVertexAttribArray
#define glGetError p_glGetError
#define glGetString p_glGetString
#define glClearColor p_glClearColor
#define glClear p_glClear
#define glUniform1f p_glUniform1f
#define glDrawArrays p_glDrawArrays
#define glReadPixels p_glReadPixels
#define glFinish p_glFinish

static void note(NSString *s) { spike_note(s.UTF8String); }

static const char *vs_src =
	"#version 300 es\n"
	"in vec2 p; in vec3 c; out vec3 v; uniform float t;\n"
	"void main() { float s = sin(t), k = cos(t); v = c; gl_Position = vec4(p.x * k - p.y * s, p.x * s + p.y * k, 0.0, 1.0); }\n";
static const char *fs_src =
	"#version 300 es\n"
	"precision mediump float; in vec3 v; out vec4 o;\n"
	"void main() { o = vec4(v, 1.0); }\n";

struct s9_gl { EGLDisplay dpy; EGLSurface surf; EGLContext ctx; GLuint prog; GLint t; };

static GLuint compile(GLenum type, const char *src, NSString *tag) {
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) { char log[512] = ""; glGetShaderInfoLog(s, sizeof log, NULL, log); note([NSString stringWithFormat:@"%@: shader: %s", tag, log]); }
	return s;
}

// win == NULL: 64x64 pbuffer.
static int s9_setup(struct s9_gl *g, void *win, NSString *tag) {
	const EGLint dattrs[] = {EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE, EGL_NONE};
	g->dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, (void *)EGL_DEFAULT_DISPLAY, dattrs);
	EGLint maj = 0, min = 0;
	if (!eglInitialize(g->dpy, &maj, &min)) { note([NSString stringWithFormat:@"%@: eglInitialize failed 0x%x", tag, eglGetError()]); return -1; }
	s9_load_gl();
	const EGLint cattrs[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
	                         EGL_SURFACE_TYPE, win ? EGL_WINDOW_BIT : EGL_PBUFFER_BIT,
	                         EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
	EGLConfig cfg; EGLint n = 0;
	if (!eglChooseConfig(g->dpy, cattrs, &cfg, 1, &n) || n < 1) { note([NSString stringWithFormat:@"%@: no EGLConfig 0x%x", tag, eglGetError()]); return -1; }
	const EGLint pattrs[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};
	g->surf = win ? eglCreateWindowSurface(g->dpy, cfg, (EGLNativeWindowType)win, NULL) : eglCreatePbufferSurface(g->dpy, cfg, pattrs);
	const EGLint xattrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
	g->ctx = eglCreateContext(g->dpy, cfg, EGL_NO_CONTEXT, xattrs);
	if (!g->surf || !g->ctx || !eglMakeCurrent(g->dpy, g->surf, g->surf, g->ctx)) {
		note([NSString stringWithFormat:@"%@: surface/context failed 0x%x", tag, eglGetError()]); return -1;
	}
	note([NSString stringWithFormat:@"%@: EGL %d.%d, current ctx %@, eglGetError 0x%x, GL_RENDERER=%s, GL_VERSION=%s", tag, maj, min,
	                                eglGetCurrentContext() == g->ctx ? @"ours" : @"OTHER", eglGetError(),
	                                glGetString(GL_RENDERER), glGetString(GL_VERSION)]);
	CFTimeInterval c0 = CACurrentMediaTime();
	g->prog = glCreateProgram();
	glAttachShader(g->prog, compile(GL_VERTEX_SHADER, vs_src, tag));
	glAttachShader(g->prog, compile(GL_FRAGMENT_SHADER, fs_src, tag));
	glBindAttribLocation(g->prog, 0, "p");
	glBindAttribLocation(g->prog, 1, "c");
	glLinkProgram(g->prog);
	GLint ok = 0; glGetProgramiv(g->prog, GL_LINK_STATUS, &ok);
	glUseProgram(g->prog);
	g->t = glGetUniformLocation(g->prog, "t");
	static const GLfloat v[] = {0, 0.8f, 1, 0, 0,  -0.7f, -0.6f, 0, 1, 0,  0.7f, -0.6f, 0, 0, 1};
	GLuint vbo; glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STATIC_DRAW);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), (void *)0);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), (void *)(2 * sizeof(GLfloat)));
	glEnableVertexAttribArray(0); glEnableVertexAttribArray(1);
	note([NSString stringWithFormat:@"%@: program link %@ in %.0f ms, glGetError 0x%x", tag, ok ? @"ok" : @"FAILED",
	                                (CACurrentMediaTime() - c0) * 1000, glGetError()]);
	return ok ? 0 : -1;
}

static void s9_draw(struct s9_gl *g, float t) {
	glClearColor(0.1f, 0.1f, 0.1f, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glUniform1f(g->t, t);
	glDrawArrays(GL_TRIANGLES, 0, 3);
}

// Host side.
static struct s9_gl hg;
static CAMetalLayer *h9_layer;
static int h9_frames;
static CFTimeInterval h9_t0;

@interface S9Ticker : NSObject
@end
@implementation S9Ticker
- (void)tick:(CADisplayLink *)link {
	CFTimeInterval dt = CACurrentMediaTime() - h9_t0;
	s9_draw(&hg, (float)dt);
	if (eglSwapBuffers(hg.dpy, hg.surf)) h9_frames++;
	if (dt >= S9_SECONDS) {
		[link invalidate];
		note([NSString stringWithFormat:@"S9 host: %d frames swapped in %.1f s (%.1f fps), glGetError 0x%x, eglGetError 0x%x",
		                                h9_frames, dt, h9_frames / dt, glGetError(), eglGetError()]);
		dispatch_async(dispatch_get_global_queue(0, 0), ^{  // background thread: run 19 used main
			spike_s9_ext(-1);
			note(@"---- S9 done ----");
		});
	}
}
@end

void spike_s9(const char *docs_dir) {
	note(@"S9: ANGLE (Metal backend) GLES3 triangle: host window + extension pbuffer");
	UIWindow *win = nil;
	for (UIScene *sc in UIApplication.sharedApplication.connectedScenes)
		if ([sc isKindOfClass:UIWindowScene.class]) win = ((UIWindowScene *)sc).windows.firstObject;
	// A plain CALayer gave 60 fps swaps but nothing on screen (run 18 screenshot); hand ANGLE a CAMetalLayer.
	h9_layer = [CAMetalLayer layer];
	h9_layer.frame = CGRectMake(460, 160, 384, 384);
	h9_layer.contentsScale = UIScreen.mainScreen.scale;
	[win.layer addSublayer:h9_layer];
	if (s9_setup(&hg, (__bridge void *)h9_layer, @"S9 host") == 0) {
		h9_t0 = CACurrentMediaTime();
		static S9Ticker *ticker;
		ticker = [S9Ticker new];
		CADisplayLink *link = [CADisplayLink displayLinkWithTarget:ticker selector:@selector(tick:)];
		link.preferredFrameRateRange = CAFrameRateRangeMake(60, 120, 60);
		[link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
	}
	s9_mode = 1;
	s5_count = 1;
	spike_s5(docs_dir);  // one extension request with the s9 flag
}

// Extension side (also run in the host after its window test, to separate "extension" from "pbuffer").
void spike_s9_ext(int idx) {
	NSString *tag = idx < 0 ? @"S9 host pbuffer (bg thread)" : [NSString stringWithFormat:@"[ext %d] S9 (%@ thread)", idx,
	                                                                                     NSThread.isMainThread ? @"main" : @"bg"];
	struct s9_gl g;
	int bad = s9_setup(&g, NULL, tag);
	if (bad) return;
	s9_draw(&g, 0);
	GLubyte px[4] = {0}, bg[4] = {0};
	glReadPixels(32, 28, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);   // inside the triangle
	glReadPixels(1, 62, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bg);    // corner: clear colour
	int inside = px[0] + px[1] + px[2] > 100 && !(px[0] == bg[0] && px[1] == bg[1] && px[2] == bg[2]);
	CFTimeInterval t0 = CACurrentMediaTime();
	for (int i = 0; i < 600; i++) s9_draw(&g, i / 60.0f);
	glFinish();
	double ms = (CACurrentMediaTime() - t0) * 1000;
	note([NSString stringWithFormat:@"%@: pixel in triangle %d,%d,%d, corner %d,%d,%d -> %@; 600 draws + glFinish in %.0f ms; glGetError 0x%x",
	                                tag, px[0], px[1], px[2], bg[0], bg[1], bg[2], inside ? @"PASS" : @"FAIL", ms, glGetError()]);
}
