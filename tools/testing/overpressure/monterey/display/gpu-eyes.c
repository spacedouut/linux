// SPDX-License-Identifier: GPL-2.0-only
/* Draw with Mesa on the same DRM device that drives the two panels. */
#include <fcntl.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <gbm.h>
#include <drm.h>
#include <drm_fourcc.h>
#include <msm_drm.h>

#define WIDTH 1440
#define HEIGHT 1600
#include "panel-kms.h"

static EGLDisplay display;
static struct gbm_device *gbm;
static struct commit off;
static GLint offset, tint;
static int active;

struct target {
	struct gbm_bo *bo;
	GLuint fbo;
	uint32_t fb;
};

static void stop(void)
{
	if (active) {
		active = 0;
		apply(&off, 0);
	}
}

static int64_t usec(void)
{
	struct timespec ts;

	require(!clock_gettime(CLOCK_MONOTONIC, &ts), "clock");
	return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static GLuint shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok;

	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];

		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		fprintf(stderr, "%s\n", log);
		exit(1);
	}
	return s;
}

static void start_gl(int simulated)
{
	static const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	static const GLfloat corners[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	const char *renderer;
	EGLContext ctx;
	GLuint program;
	GLint ok;

	if (simulated) {
		/* Even software EGL may open a render node during discovery. */
		require(access("/sys/module/msm", F_OK) != 0, "run simulation before load-panels");
		setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
		display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
	} else {
		struct drm_msm_param id = { .pipe = MSM_PIPE_3D0, .param = MSM_PARAM_CHIP_ID };

		require(!access("/lib/firmware/qcom/monterey/a540_zap.mdt", R_OK),
			"missing headset GPU firmware");
		card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		require(card >= 0, "open DRM");
		request(MSM_GET_PARAM, id);
		printf("MSM chip 0x%08x\n", (uint32_t)id.value);
		require(id.value == 0x05040001, "Adreno 540.1");
		gbm = gbm_create_device(card);
		require(gbm != NULL, "GBM device");
		display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	}
	require(eglInitialize(display, NULL, NULL), "EGL initialization");
	ctx = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
	require(ctx != EGL_NO_CONTEXT, "ES2 context");
	require(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx), "bind ES2");
	renderer = (const char *)glGetString(GL_RENDERER);
	require(renderer != NULL, "renderer name");
	printf("%s renderer: %s, %s\n", simulated ? "Simulation" : "Headset",
	       renderer, glGetString(GL_VERSION));
	require(simulated || (strstr(renderer, "540") && !strstr(renderer, "llvmpipe")),
		"hardware renderer");

	program = glCreateProgram();
	glAttachShader(program, shader(GL_VERTEX_SHADER,
		"attribute vec2 pos; uniform float x; varying vec2 uv;"
		"void main(){ uv=pos; gl_Position=vec4(pos*vec2(0.25,0.225)"
		"+vec2(x,0.0),0.0,1.0); }"));
	glAttachShader(program, shader(GL_FRAGMENT_SHADER,
		"precision mediump float; varying vec2 uv; uniform vec3 color;"
		"void main(){ float r=dot(uv,uv); if(r>1.0) discard;"
		"vec3 n=vec3(uv,sqrt(1.0-r));"
		"float light=max(0.0,dot(n,vec3(-0.36,0.48,0.8)));"
		"gl_FragColor=vec4(color*(0.2+light*0.8),1.0); }"));
	glBindAttribLocation(program, 0, "pos");
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &ok);
	require(ok, "link shaders");
	glUseProgram(program);
	offset = glGetUniformLocation(program, "x");
	tint = glGetUniformLocation(program, "color");
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corners);
	glEnableVertexAttribArray(0);
}

/* Render directly into a linear buffer shared with the display controller. */
static void make_target(struct target *t)
{
	struct drm_mode_fb_cmd2 fb = {
		.width = WIDTH, .height = HEIGHT, .pixel_format = DRM_FORMAT_XRGB8888,
	};
	PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC bind_image;
	EGLImageKHR image;
	GLuint rb;
	int fd;

	t->bo = gbm_bo_create(gbm, WIDTH, HEIGHT, GBM_FORMAT_XRGB8888,
			     GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR);
	require(t->bo != NULL, "linear scanout buffer");
	fb.handles[0] = gbm_bo_get_handle(t->bo).u32;
	fb.pitches[0] = gbm_bo_get_stride(t->bo);
	request(MODE_ADDFB2, fb);
	t->fb = fb.fb_id;
	fd = gbm_bo_get_fd(t->bo);
	require(fd >= 0, "export buffer");
	const EGLAttrib attrs[] = {
		EGL_WIDTH, WIDTH, EGL_HEIGHT, HEIGHT,
		EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_XRGB8888,
		EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, fb.pitches[0], EGL_NONE,
	};

	image = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
	close(fd);
	require(image != EGL_NO_IMAGE_KHR, "import buffer");
	bind_image = (PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC)
		eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
	require(bind_image != NULL, "EGL image binding");
	glGenRenderbuffers(1, &rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);
	bind_image(GL_RENDERBUFFER, image);
	eglDestroyImage(display, image);
	glGenFramebuffers(1, &t->fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
	require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
		"scanout framebuffer");
}

static void draw(GLuint fbo, int size, int right, float x)
{
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glViewport(0, 0, size ? size : WIDTH, size ? size : HEIGHT);
	glClearColor(0.015f, 0.025f, 0.055f, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glUniform1f(offset, x);
	if (right)
		glUniform3f(tint, 1, 0.44f, 0.12f);
	else
		glUniform3f(tint, 0.08f, 0.82f, 0.8f);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static GLuint offscreen(int size)
{
	GLuint fbo, rb;

	glGenRenderbuffers(1, &rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8_OES, size, size);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
	require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
		"test framebuffer");
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteRenderbuffers(1, &rb);
	return fbo;
}

static void check_pixels(void)
{
	GLuint fbo = offscreen(64);

	for (int i = 0; i < 2; i++) {
		unsigned char pixels[2][4] = {};

		draw(fbo, 64, i, i ? 0.5f : -0.5f);
		glReadPixels(16, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels[0]);
		glReadPixels(48, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels[1]);
		require(glGetError() == GL_NO_ERROR, "ES2 readback");
		printf("Sample %d RGB %u %u %u\n", i, pixels[i][0], pixels[i][1], pixels[i][2]);
		require(pixels[i][!i] >= 135 && pixels[i][i] < 120 &&
			pixels[!i][0] < 12 && pixels[!i][1] < 12, "moving shader pixels");
		if (!i)
			sleep(1);
	}
	glDeleteFramebuffers(1, &fbo);
	puts("Shader readback passed");
}

/* Alternate sparse and continuous draws without turning on either panel. */
static void exercise(void)
{
	GLuint fbo = offscreen(2048);

	for (int phase = 0; phase < 3; phase++) {
		int busy = phase == 1;
		int64_t end = usec() + (busy ? 5000000 : 1500000);
		int count = 0;

		puts(busy ? "Continuous draws" : "Sparse draws");
		do {
			draw(fbo, busy ? 2048 : 64, count & 1, 0);
			glFinish();
			require(glGetError() == GL_NO_ERROR, "offscreen draw");
			count++;
			if (!busy)
				usleep(20000);
		} while (usec() < end);
		printf("%d draws completed\n", count);
	}
	glDeleteFramebuffers(1, &fbo);
}

static volatile sig_atomic_t interrupted;

static void interrupt(int sig)
{
	interrupted = 1;
}

/* Keep every pixel busy with moving, folded waves. */
static GLuint stress_program(void)
{
	GLuint program = glCreateProgram();
	GLint ok;

	glAttachShader(program, shader(GL_VERTEX_SHADER,
		"attribute vec2 pos; varying highp vec2 uv;"
		"void main(){ uv=pos; gl_Position=vec4(pos,0.,1.); }"));
	glAttachShader(program, shader(GL_FRAGMENT_SHADER,
		"precision highp float; varying highp vec2 uv;"
		"uniform float t; uniform vec3 ink;"
		"void main(){"
		" vec2 p=uv*vec2(2.7,3.0);"
		" float glow=0.;"
		" for(int i=0;i<72;i++){"
		"   float k=float(i)*0.087;"
		"   p+=0.024*vec2(sin(p.y*2.+t+k),cos(p.x*1.9-t+k));"
		"   float d=p.y+0.42*sin(2.*p.x+k+t);"
		"   glow+=1./(1.+110.*d*d);"
		" }"
		" float wave=0.5+0.5*cos(4.*p.x+3.*p.y+t);"
		" gl_FragColor=vec4(ink*(0.055+0.12*wave+0.8*glow/72.),1.);"
		"}"));
	glBindAttribLocation(program, 0, "pos");
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &ok);
	require(ok, "link stress shaders");
	return program;
}

/* The supervisor updates this file atomically after checking all sensors. */
static int temperature(void)
{
	struct timespec now;
	FILE *file = fopen("/gpu-stress/temperature", "r");
	int bottom, top;
	double stamp, age;

	require(file && fscanf(file, "%lf %d %d", &stamp, &bottom, &top) == 3,
		"run stress-gpu from the USB shell");
	fclose(file);
	require(!clock_gettime(CLOCK_BOOTTIME, &now), "uptime");
	age = now.tv_sec + now.tv_nsec / 1e9 - stamp;
	require(age >= 0 && age < 3 && bottom > 0 && bottom < 82000 &&
		top > 0 && top < 82000, "fresh GPU temperature");
	return ((bottom > top ? bottom : top) + 500) / 1000;
}

/* Move the readout across the panel to avoid leaving bright pixels fixed. */
static void readout(int x, int y, int degrees)
{
	static const unsigned char digits[] = {
		0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f,
	};
	static const int bars[][4] = {
		{ 1, 10, 4, 1 }, { 5, 6, 1, 4 }, { 5, 1, 1, 4 },
		{ 1, 0, 4, 1 }, { 0, 1, 1, 4 }, { 0, 6, 1, 4 }, { 1, 5, 4, 1 },
	};
	int glyphs[] = { digits[degrees / 10], digits[degrees % 10], 0x63, 0x39 };

	glEnable(GL_SCISSOR_TEST);
	glClearColor(0.72f, 0.85f, 0.94f, 1);
	for (int i = 0; i < 4; i++) {
		int scale = i == 2 ? 6 : 10;

		for (int j = 0; j < 7; j++) {
			if (!(glyphs[i] & (1 << j)))
				continue;
			glScissor(x + bars[j][0] * scale, y + (11 - bars[j][1] - bars[j][3]) * scale,
				  bars[j][2] * scale, bars[j][3] * scale);
			glClear(GL_COLOR_BUFFER_BIT);
		}
		x += 6 * scale + 16;
	}
	glDisable(GL_SCISSOR_TEST);
}

static void stress_frame(GLuint program, GLuint fbo, int size, int right, int64_t elapsed,
			 int degrees)
{
	int shift = (elapsed / 10000) % 800;

	glUseProgram(program);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glViewport(0, 0, size ? size : WIDTH, size ? size : HEIGHT);
	glUniform1f(glGetUniformLocation(program, "t"), elapsed / 1300000.0f);
	glUniform3f(glGetUniformLocation(program, "ink"), right ? 1 : 0.08f,
		    right ? 0.46f : 0.9f, right ? 0.18f : 0.85f);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	if (!size)
		readout(WIDTH / 2 - 140 + abs(shift - 400) - 200, HEIGHT / 2 - 55, degrees);
}

static void check_stress_shader(void)
{
	GLuint program = stress_program();
	GLuint fbo = offscreen(64);
	unsigned char rgba[4];

	for (int i = 0; i < 2; i++) {
		stress_frame(program, fbo, 64, i, 1000000, 0);
		glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		require(glGetError() == GL_NO_ERROR && rgba[!i] > rgba[i], "stress colors");
	}
	glDeleteFramebuffers(1, &fbo);
	glDeleteProgram(program);
	puts("Stress shader passed");
}

static void show(int seconds)
{
	struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_ATOMIC, .value = 1 };
	struct target targets[2][2] = {};
	struct commit on[2] = {};
	struct eye eyes[2] = {};
	uint64_t first[2] = {};
	int64_t start, elapsed = 0, next = 1000000;
	GLuint program = seconds ? stress_program() : 0;
	GLint original;
	int count = 0, degrees = 0;

	glGetIntegerv(GL_CURRENT_PROGRAM, &original);
	signal(SIGTERM, interrupt);
	signal(SIGINT, interrupt);
	signal(SIGHUP, interrupt);
	if (seconds)
		degrees = temperature();

	request(SET_CLIENT_CAP, cap);
	discover(eyes);
	for (int i = 0; i < 2; i++) {
		configure(&off, &eyes[i], 0);
		for (int j = 0; j < 2; j++) {
			make_target(&targets[j][i]);
			eyes[i].fb = targets[j][i].fb;
			configure(&on[j], &eyes[i], 1);
		}
	}
	apply(&on[0], 1);
	apply(&on[1], 1);
	require(atexit(stop) == 0, "shutdown handler");
	start = usec();
	do {
		int slot = count & 1;
		float phase = ((usec() - start) % 4000000) / 2000000.0f;
		float x = phase < 1 ? phase - 0.5f : 1.5f - phase;

		require(!interrupted, "render interrupted");
		for (int i = 0; i < 2; i++) {
			GLuint fbo = targets[slot][i].fbo;

			if (seconds)
				stress_frame(program, fbo, 0, i, elapsed, degrees);
			else
				draw(fbo, 0, i, x);
		}
		glFinish();
		require(glGetError() == GL_NO_ERROR, "render both eyes");
		apply(&on[slot], 0);
		active = 1;
		if (!count) {
			for (int i = 0; i < 2; i++) {
				eyes[i].fb = targets[slot][i].fb;
				first[i] = frames(&eyes[i], 1);
			}
			start = usec();
		}
		count++;
		elapsed = usec() - start;
		if (seconds && elapsed >= next) {
			uint64_t refresh[2];

			degrees = temperature();
			for (int i = 0; i < 2; i++) {
				eyes[i].fb = targets[slot][i].fb;
				refresh[i] = frames(&eyes[i], 1) - first[i];
			}
			printf("FRAME %lld %d %llu %llu %d\n", (long long)elapsed, count - 1,
			       (unsigned long long)refresh[0], (unsigned long long)refresh[1], degrees);
			next += 1000000;
		}
	} while (elapsed < (seconds ? seconds : 8) * 1000000LL);
	for (int i = 0; i < 2; i++) {
		eyes[i].fb = targets[(count - 1) & 1][i].fb;
		uint64_t last = frames(&eyes[i], 1);

		require(last > first[i], "display refresh");
		printf("Output %u: %llu refreshes\n", i, (unsigned long long)(last - first[i]));
	}
	stop();
	if (seconds)
		printf("DRAW_TIME %lld %lld\n", (long long)start, (long long)(start + elapsed));
	glUseProgram(original);
	if (program)
		glDeleteProgram(program);
	for (int i = 0; i < 2; i++)
		frames(&eyes[i], 0);
	printf("%d paired flips in %.3f seconds, %.1f per second\n",
	       count - 1, elapsed / 1e6, (count - 1) * 1e6 / elapsed);
}

int main(int argc, char **argv)
{
	int simulated = argc == 2 && !strcmp(argv[1], "--simulate");
	int load = argc == 2 && !strcmp(argv[1], "--load");
	int visible = argc == 2 && !strcmp(argv[1], "--show");
	int seconds = 0;

	setbuf(stdout, NULL);
	if (argc == 3 && !strcmp(argv[1], "--stress")) {
		if (!strcmp(argv[2], "12"))
			seconds = 12;
		if (!strcmp(argv[2], "240"))
			seconds = 240;
	}
	require(argc == 1 || simulated || visible || load || seconds,
		"usage: gpu-eyes [--simulate|--show|--load] or use stress-gpu");
	start_gl(simulated);
	check_pixels();
	if (load) {
		exercise();
		check_pixels();
	}
	if (simulated)
		check_stress_shader();
	if (visible || seconds)
		show(seconds);
	if (seconds)
		check_pixels();
	return 0;
}
