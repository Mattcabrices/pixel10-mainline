/* Off-screen OpenGL ES test: draws shapes, textures and see-through layers into
 * a 1344x2992 picture, reads it back, checks known pixels and prints a checksum
 * and the time per picture. Usage: gles-test /dev/dri/renderDN FRAMES OUT.ppm */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <gbm.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#define W 1344
#define H 2992
static const char *vs = "#version 300 es\nin vec2 p;uniform vec4 r;out vec2 t;void main(){t=p;gl_Position=vec4((r.xy+p*r.zw)*2.-1.,0,1);}";
static const char *fs = "#version 300 es\nprecision highp float;in vec2 t;uniform vec4 c;uniform sampler2D s;uniform int m;out vec4 o;"
"void main(){if(m==0)o=c;else if(m==1)o=texture(s,t*8.)*c;else{float d=length(t-.5);o=c*smoothstep(.5,.49,d);}}";
static GLuint sh(GLenum k, const char *s) {
	GLuint x = glCreateShader(k); GLint ok; char l[2000] = "";
	glShaderSource(x, 1, &s, 0); glCompileShader(x); glGetShaderiv(x, GL_COMPILE_STATUS, &ok);
	if (!ok) { glGetShaderInfoLog(x, 2000, 0, l); printf("shader: %s\n", l); exit(1); }
	return x;
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static GLint ur, uc, um;
static void quad(int m, float x, float y, float w, float h, float r, float g, float b, float a) {
	glUniform1i(um, m); glUniform4f(ur, x, y, w, h); glUniform4f(uc, r, g, b, a); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static int near_(unsigned char *p, int x, int y, int r, int g, int b) {
	unsigned char *q = p + 4 * (y * W + x);
	int ok = abs(q[0] - r) < 4 && abs(q[1] - g) < 4 && abs(q[2] - b) < 4;
	printf("pixel %d,%d: %d %d %d, want %d %d %d: %s\n", x, y, q[0], q[1], q[2], r, g, b, ok ? "ok" : "WRONG");
	return ok;
}
int main(int c, char **v) {
	int fd = open(v[1], O_RDWR), n = atoi(v[2]), good = 1;
	struct gbm_device *g = gbm_create_device(fd);
	EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, g, 0);
	if (!g || !eglInitialize(d, 0, 0)) { printf("no EGL: %x\n", eglGetError()); return 1; }
	eglBindAPI(EGL_OPENGL_ES_API);
	EGLint ca[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
	EGLContext x = eglCreateContext(d, EGL_NO_CONFIG_KHR, 0, ca);
	if (!x || !eglMakeCurrent(d, 0, 0, x)) { printf("no context: %x\n", eglGetError()); return 1; }
	printf("renderer: %s\nversion: %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
	GLuint p = glCreateProgram(), t, fb, tx, b, va; GLint ok;
	glAttachShader(p, sh(GL_VERTEX_SHADER, vs)); glAttachShader(p, sh(GL_FRAGMENT_SHADER, fs));
	glLinkProgram(p); glGetProgramiv(p, GL_LINK_STATUS, &ok); if (!ok) { printf("link failed\n"); return 1; }
	glUseProgram(p); ur = glGetUniformLocation(p, "r"); uc = glGetUniformLocation(p, "c"); um = glGetUniformLocation(p, "m");
	float q[] = {0, 0, 1, 0, 0, 1, 1, 1};
	glGenVertexArrays(1, &va); glBindVertexArray(va); glGenBuffers(1, &b); glBindBuffer(GL_ARRAY_BUFFER, b);
	glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STATIC_DRAW); GLint a = glGetAttribLocation(p, "p");
	glVertexAttribPointer(a, 2, GL_FLOAT, 0, 0, 0); glEnableVertexAttribArray(a);
	unsigned char ck[64 * 64 * 4];
	for (int i = 0; i < 64 * 64; i++) { int k = ((i % 64) / 32 ^ (i / 64) / 32) ? 255 : 64; ck[4*i] = ck[4*i+1] = ck[4*i+2] = k; ck[4*i+3] = 255; }
	glGenTextures(1, &tx); glBindTexture(GL_TEXTURE_2D, tx); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, ck);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	GLuint ct; glGenTextures(1, &ct); glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, ct); glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
	glActiveTexture(GL_TEXTURE0); glGenFramebuffers(1, &fb); glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("framebuffer incomplete\n"); return 1; }
	(void)t; glViewport(0, 0, W, H); glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	unsigned char *px = malloc(W * H * 4); double t0 = 0;
	for (int i = 0; i <= n; i++) {
		glClearColor(0.2f, 0.4f, 0.6f, 1); glClear(GL_COLOR_BUFFER_BIT);
		quad(0, 0, 0, .5f, .25f, 1, 0, 0, 1);
		quad(1, .5f, 0, .5f, .25f, 0, 1, 0, 1);
		quad(0, .25f, .125f, .5f, .5f, 0, 0, .5f, .5f);
		quad(2, .1f, .7f, .6f, .25f, 1, 1, 1, 1);
		glFinish(); if (!i) t0 = now(); /* the first picture also builds shaders */
	}
	if (n) printf("%d pictures, %.2f ms each\n", n, (now() - t0) / n);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	good &= near_(px, 50, 50, 255, 0, 0);               /* plain red */
	good &= near_(px, 676, 20, 0, 64, 0);               /* checker, dark */
	good &= near_(px, 676 + 50, 20, 0, 255, 0);         /* checker, light */
	good &= near_(px, 400, 600, 128, 0, 128);           /* half blue over red */
	good &= near_(px, 400, 1500, 26, 51, 204);          /* half blue over background */
	good &= near_(px, 537, 2468, 255, 255, 255);        /* circle */
	good &= near_(px, 1300, 2900, 51, 102, 153);        /* background */
	unsigned s = 2166136261u; for (int i = 0; i < W * H * 4; i++) s = (s ^ px[i]) * 16777619u;
	printf("checksum %08x, GL error %x\n", s, glGetError()); good &= glGetError() == 0;
	if (c > 3) { FILE *f = fopen(v[3], "wb"); fprintf(f, "P6\n%d %d\n255\n", W, H); for (int i = 0; i < W * H; i++) fwrite(px + 4 * i, 1, 3, f); fclose(f); }
	puts(good ? "PASS" : "FAIL"); return !good;
}
