// gb-kms-capture: encode what a DRM/KMS output scans out, on the GPU, once per refresh.
//
// The goggles' monitor is a real KMS output (an empty HDMI connector given an EDID, see
// tools/linux/goggles-output.sh). Whenever the compositor or a game flips a new picture onto
// that output (polled every 0.5 ms: nvidia-drm refuses vblank waits to non-master clients),
// this helper takes the framebuffer on its primary plane (dmabufs from gb-kms-fd, the small
// CAP_SYS_ADMIN helper next to this program, as DRM gives framebuffer handles to nobody else),
// imports it into OpenGL through EGL (any format or tiling the driver can scan out), blits it into an RGBA8
// texture shared with CUDA, draws the hardware cursor plane over it, and hands it to NVENC
// through libavcodec with the bridge's settings.
// No picture goes through system memory. Output: AVI (default) or raw H.264 on stdout, like the
// FFmpeg command the engine runs on the other capture paths.
//
// Usage: gb-kms-capture [--connector HDMI-A-1] [--device /dev/dri/card1] [--fps 100]
//                       [--bitrate 32000000] [--vbv BITS] [--keyframe-seconds 3]
//                       [--profile high|baseline] [--preset p1] [--format avi|h264] [--frames N]
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/dma-buf.h>
#include <libgen.h>
#include <limits.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>

// nv-codec-headers defines the CUDA types, so hwcontext_cuda.h does not need the CUDA toolkit
#include <ffnvcodec/dynlink_loader.h>
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
#include <libavutil/opt.h>

#include "gb_kms_fd.h"

#define WIDTH 1920
#define HEIGHT 1080
#define CACHE 8

static void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("gb-kms-capture: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    _exit(1);  // exit() can hang in the NVIDIA EGL/CUDA teardown
}
#define LOG(...) do { fputs("gb-kms-capture: ", stderr); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)

static volatile sig_atomic_t stopping;
static void on_signal(int sig) { (void)sig; stopping = 1; }

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

// ---------------------------------------------------------------- options
static struct {
    const char *connector, *device, *profile, *preset, *format;
    int fps, keyframe_seconds;
    long bitrate, vbv, frames;
} opt = {"HDMI-A-1", "/dev/dri/card1", "high", "p1", "avi", 100, 3, 32000000, 0, 0};

static void parse_args(int argc, char **argv) {
    static const struct option longs[] = {
        {"connector", 1, 0, 'c'}, {"device", 1, 0, 'd'}, {"fps", 1, 0, 'f'}, {"bitrate", 1, 0, 'b'},
        {"vbv", 1, 0, 'v'}, {"keyframe-seconds", 1, 0, 'k'}, {"profile", 1, 0, 'p'},
        {"preset", 1, 0, 'P'}, {"format", 1, 0, 'F'}, {"frames", 1, 0, 'n'}, {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "", longs, NULL)) != -1) {
        switch (c) {
        case 'c': opt.connector = optarg; break;
        case 'd': opt.device = optarg; break;
        case 'f': opt.fps = atoi(optarg); break;
        case 'b': opt.bitrate = atol(optarg); break;
        case 'v': opt.vbv = atol(optarg); break;
        case 'k': opt.keyframe_seconds = atoi(optarg); break;
        case 'p': opt.profile = optarg; break;
        case 'P': opt.preset = optarg; break;
        case 'F': opt.format = optarg; break;
        case 'n': opt.frames = atol(optarg); break;
        default: die("unknown option (see the header of gb_kms_capture.c)");
        }
    }
    if (opt.fps < 1 || opt.bitrate < 1) die("--fps and --bitrate must be positive");
    if (!opt.vbv) opt.vbv = opt.bitrate * 2 / opt.fps;
}

// ---------------------------------------------------------------- DRM
static int drm_fd;
static uint32_t crtc_id, plane_id, cursor_plane_id;
static uint32_t cursor_props[4];  // property ids of CRTC_X, CRTC_Y, CRTC_W, CRTC_H on the cursor plane
static int crtc_index;
static double refresh_hz;

// the pointer is not in the primary plane's picture: the compositor shows it on a cursor plane
struct cursor_state {
    uint32_t fb_id;  // 0 when hidden or on another output
    int64_t x, y, w, h;
};

static struct cursor_state cursor_read(void) {
    struct cursor_state c = {0};
    if (!cursor_plane_id) return c;
    drmModePlane *p = drmModeGetPlane(drm_fd, cursor_plane_id);
    if (p && p->crtc_id == crtc_id && p->fb_id) {
        drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, cursor_plane_id, DRM_MODE_OBJECT_PLANE);
        int64_t v[4] = {0};
        for (uint32_t i = 0; props && i < props->count_props; i++)
            for (int k = 0; k < 4; k++)
                if (props->props[i] == cursor_props[k]) v[k] = (int64_t)props->prop_values[i];
        drmModeFreeObjectProperties(props);
        c = (struct cursor_state){p->fb_id, v[0], v[1], v[2], v[3]};
    }
    drmModeFreePlane(p);
    return c;
}

static const char *connector_type_name(uint32_t type) {
    switch (type) {
    case DRM_MODE_CONNECTOR_HDMIA: return "HDMI-A";
    case DRM_MODE_CONNECTOR_HDMIB: return "HDMI-B";
    case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
    case DRM_MODE_CONNECTOR_DVID: return "DVI-D";
    case DRM_MODE_CONNECTOR_eDP: return "eDP";
    default: return "Unknown";
    }
}

static uint64_t plane_type(uint32_t id) {
    uint64_t type = 0;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, id, DRM_MODE_OBJECT_PLANE);
    for (uint32_t i = 0; props && i < props->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[i]);
        if (p && !strcmp(p->name, "type")) type = props->prop_values[i];
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return type;
}

static void drm_open(void) {
    drm_fd = open(opt.device, O_RDWR | O_CLOEXEC);
    if (drm_fd < 0) die("cannot open %s: %s", opt.device, strerror(errno));
    drmSetClientCap(drm_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    // the cursor plane's position and size (CRTC_X/Y/W/H) are only shown to atomic clients
    if (drmSetClientCap(drm_fd, DRM_CLIENT_CAP_ATOMIC, 1)) LOG("no atomic DRM: pointer not shown");
    drmModeRes *res = drmModeGetResources(drm_fd);
    if (!res) die("no KMS resources on %s", opt.device);
    for (int i = 0; i < res->count_connectors && !crtc_id; i++) {
        drmModeConnector *conn = drmModeGetConnector(drm_fd, res->connectors[i]);
        char name[64];
        snprintf(name, sizeof name, "%s-%u", connector_type_name(conn->connector_type), conn->connector_type_id);
        if (!strcmp(name, opt.connector)) {
            if (conn->connection != DRM_MODE_CONNECTED || !conn->encoder_id)
                die("%s is not connected or not lit (run goggles-output.sh on, and enable it in GNOME)", name);
            drmModeEncoder *enc = drmModeGetEncoder(drm_fd, conn->encoder_id);
            crtc_id = enc->crtc_id;
            drmModeFreeEncoder(enc);
        }
        drmModeFreeConnector(conn);
    }
    if (!crtc_id) die("connector %s not found or without a CRTC", opt.connector);
    for (int i = 0; i < res->count_crtcs; i++)
        if (res->crtcs[i] == crtc_id) crtc_index = i;
    drmModeCrtc *crtc = drmModeGetCrtc(drm_fd, crtc_id);
    if (!crtc->mode_valid) die("CRTC %u has no mode", crtc_id);
    refresh_hz = crtc->mode.clock * 1000.0 / (crtc->mode.htotal * (double)crtc->mode.vtotal);
    if (crtc->mode.hdisplay != WIDTH || crtc->mode.vdisplay != HEIGHT)
        die("%s runs %ux%u; set it to %dx%d", opt.connector, crtc->mode.hdisplay, crtc->mode.vdisplay, WIDTH, HEIGHT);
    drmModeFreeCrtc(crtc);
    drmModePlaneRes *planes = drmModeGetPlaneResources(drm_fd);
    for (uint32_t i = 0; planes && i < planes->count_planes; i++) {
        drmModePlane *p = drmModeGetPlane(drm_fd, planes->planes[i]);
        uint64_t type = plane_type(p->plane_id);
        if (p->crtc_id == crtc_id && type == DRM_PLANE_TYPE_PRIMARY) plane_id = p->plane_id;
        // the cursor plane can be idle (pointer elsewhere): match it by the CRTCs it can serve
        if (type == DRM_PLANE_TYPE_CURSOR && (p->possible_crtcs & (1u << crtc_index)) && !cursor_plane_id)
            cursor_plane_id = p->plane_id;
        drmModeFreePlane(p);
    }
    if (cursor_plane_id) {
        static const char *names[4] = {"CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"};
        drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, cursor_plane_id, DRM_MODE_OBJECT_PLANE);
        for (uint32_t i = 0; props && i < props->count_props; i++) {
            drmModePropertyRes *prop = drmModeGetProperty(drm_fd, props->props[i]);
            for (int k = 0; prop && k < 4; k++)
                if (!strcmp(prop->name, names[k])) cursor_props[k] = prop->prop_id;
            drmModeFreeProperty(prop);
        }
        drmModeFreeObjectProperties(props);
        if (!cursor_props[2] || !cursor_props[3]) {
            LOG("cursor plane %u has no CRTC_W/CRTC_H: pointer not shown", cursor_plane_id);
            cursor_plane_id = 0;
        }
    }
    drmModeFreePlaneResources(planes);
    drmModeFreeResources(res);
    if (!plane_id) die("no primary plane on CRTC %u", crtc_id);
    LOG("%s: CRTC %u (pipe %d) at %.3f Hz, primary plane %u, cursor plane %u", opt.connector, crtc_id, crtc_index,
        refresh_hz, plane_id, cursor_plane_id);
}

// ---------------------------------------------------------------- EGL / GL
static EGLDisplay dpy;
static PFNEGLCREATEIMAGEKHRPROC egl_create_image;
static PFNEGLDESTROYIMAGEKHRPROC egl_destroy_image;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC gl_image_target;
static PFNGLGENFRAMEBUFFERSPROC gl_gen_fbos;
static PFNGLBINDFRAMEBUFFERPROC gl_bind_fbo;
static PFNGLFRAMEBUFFERTEXTURE2DPROC gl_fbo_texture;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC gl_fbo_status;
static PFNGLBLITFRAMEBUFFERPROC gl_blit;
static PFNGLDELETEFRAMEBUFFERSPROC gl_delete_fbos;
static GLuint dst_tex, dst_fbo;
static void *proc(const char *name);
static GLuint cursor_program, cursor_vao;
static GLint cursor_rect;
static PFNGLUSEPROGRAMPROC gl_use_program;
static PFNGLUNIFORM4FPROC gl_uniform4f;
static PFNGLBINDVERTEXARRAYPROC gl_bind_vao;

static GLuint compile(GLenum type, const char *src) {
    PFNGLCREATESHADERPROC create = proc("glCreateShader");
    PFNGLSHADERSOURCEPROC source = proc("glShaderSource");
    PFNGLCOMPILESHADERPROC comp = proc("glCompileShader");
    PFNGLGETSHADERIVPROC get = proc("glGetShaderiv");
    GLuint sh = create(type);
    source(sh, 1, &src, NULL);
    comp(sh);
    GLint ok = 0;
    get(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) die("cursor shader does not compile");
    return sh;
}

// draws a texture over a rectangle given in normalised device coordinates, premultiplied alpha
static void cursor_init(void) {
    static const char *vs =
        "#version 330 core\n"
        "uniform vec4 rect;\n"
        "out vec2 uv;\n"
        "void main() {\n"
        "    vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
        "    uv = p;\n"
        "    gl_Position = vec4(mix(rect.xy, rect.zw, p), 0.0, 1.0);\n"
        "}\n";
    static const char *fs =
        "#version 330 core\n"
        "uniform sampler2D tex;\n"
        "in vec2 uv;\n"
        "out vec4 color;\n"
        "void main() { color = texture(tex, uv); }\n";
    PFNGLCREATEPROGRAMPROC create = proc("glCreateProgram");
    PFNGLATTACHSHADERPROC attach = proc("glAttachShader");
    PFNGLLINKPROGRAMPROC link = proc("glLinkProgram");
    PFNGLGETPROGRAMIVPROC get = proc("glGetProgramiv");
    PFNGLGETUNIFORMLOCATIONPROC uniform = proc("glGetUniformLocation");
    PFNGLGENVERTEXARRAYSPROC gen_vao = proc("glGenVertexArrays");
    gl_use_program = proc("glUseProgram");
    gl_uniform4f = proc("glUniform4f");
    gl_bind_vao = proc("glBindVertexArray");
    cursor_program = create();
    attach(cursor_program, compile(GL_VERTEX_SHADER, vs));
    attach(cursor_program, compile(GL_FRAGMENT_SHADER, fs));
    link(cursor_program);
    GLint ok = 0;
    get(cursor_program, GL_LINK_STATUS, &ok);
    if (!ok) die("cursor shader does not link");
    cursor_rect = uniform(cursor_program, "rect");
    gen_vao(1, &cursor_vao);
}

static void *proc(const char *name) {
    void *p = (void *)eglGetProcAddress(name);
    if (!p) die("missing EGL/GL function %s", name);
    return p;
}

static void egl_init(void) {
    PFNEGLQUERYDEVICESEXTPROC query_devices = proc("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC device_string = proc("eglQueryDeviceStringEXT");
    PFNEGLGETPLATFORMDISPLAYEXTPROC platform_display = proc("eglGetPlatformDisplayEXT");
    EGLDeviceEXT devices[16];
    EGLint count = 0;
    query_devices(16, devices, &count);
    EGLDeviceEXT device = NULL;
    for (int i = 0; i < count && !device; i++) {
        const char *file = device_string(devices[i], EGL_DRM_DEVICE_FILE_EXT);
        if (file && !strcmp(file, opt.device)) device = devices[i];
    }
    if (!device) die("no EGL device for %s", opt.device);
    dpy = platform_display(EGL_PLATFORM_DEVICE_EXT, device, NULL);
    if (!eglInitialize(dpy, NULL, NULL)) die("eglInitialize failed");
    if (!eglBindAPI(EGL_OPENGL_API)) die("eglBindAPI failed");
    static const EGLint ctx_attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attrs);
    if (ctx == EGL_NO_CONTEXT) die("eglCreateContext failed (0x%x)", eglGetError());
    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) die("eglMakeCurrent failed");
    egl_create_image = proc("eglCreateImageKHR");
    egl_destroy_image = proc("eglDestroyImageKHR");
    gl_image_target = proc("glEGLImageTargetTexture2DOES");
    gl_gen_fbos = proc("glGenFramebuffers");
    gl_bind_fbo = proc("glBindFramebuffer");
    gl_fbo_texture = proc("glFramebufferTexture2D");
    gl_fbo_status = proc("glCheckFramebufferStatus");
    gl_blit = proc("glBlitFramebuffer");
    gl_delete_fbos = proc("glDeleteFramebuffers");
    glGenTextures(1, &dst_tex);
    glBindTexture(GL_TEXTURE_2D, dst_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, WIDTH, HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_gen_fbos(1, &dst_fbo);
    gl_bind_fbo(GL_DRAW_FRAMEBUFFER, dst_fbo);
    gl_fbo_texture(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex, 0);
    if (gl_fbo_status(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) die("RGBA8 target framebuffer incomplete");
    cursor_init();
    LOG("EGL %s on %s", eglQueryString(dpy, EGL_VENDOR), (const char *)glGetString(GL_RENDERER));
}

// gb-kms-fd, the privileged helper that turns framebuffer ids into dmabufs
static int fd_sock = -1;

static void fd_helper_start(void) {
    char self[PATH_MAX], path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", self, sizeof self - 1);
    if (len < 0) die("cannot find my own path");
    self[len] = 0;
    snprintf(path, sizeof path, "%s/gb-kms-fd", dirname(self));
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) die("socketpair: %s", strerror(errno));
    pid_t pid = fork();
    if (pid < 0) die("fork: %s", strerror(errno));
    if (pid == 0) {
        dup2(sv[1], 3);  // the copy on fd 3 is not close-on-exec
        execl(path, path, opt.device, (char *)NULL);
        fprintf(stderr, "gb-kms-capture: cannot run %s: %s\n", path, strerror(errno));
        _exit(127);
    }
    close(sv[1]);
    fd_sock = sv[0];
}

// fatal: die on a missing framebuffer; otherwise return it with reply.error set
static struct gb_fb_reply request_fb(uint32_t fb_id, int fds[4], int fatal) {
    struct gb_fb_reply reply = {0};
    if (write(fd_sock, &fb_id, sizeof fb_id) != sizeof fb_id) die("gb-kms-fd went away");
    char control[CMSG_SPACE(sizeof(int) * 4)];
    struct iovec iov = {&reply, sizeof reply};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control};
    if (recvmsg(fd_sock, &msg, MSG_CMSG_CLOEXEC) != sizeof reply)
        die("gb-kms-fd went away (it must sit next to gb-kms-capture)");
    for (int p = 0; p < 4; p++) fds[p] = -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            memcpy(fds, CMSG_DATA(c), c->cmsg_len - CMSG_LEN(0));
    if (reply.error == EPERM) die("gb-kms-fd has no CAP_SYS_ADMIN: sudo setcap cap_sys_admin+ep gb-kms-fd");
    if (reply.error && fatal) die("framebuffer %u: %s", fb_id, strerror(reply.error));
    return reply;
}

// Imported scanout buffers. KMS reuses framebuffer ids as soon as one is freed (a game's
// swapchain buffer can get the id of a former cursor), so a buffer is known by its dmabuf: the
// kernel hands out the same dma-buf, hence the same inode, for a buffer as long as one of its
// fds stays open, and the cache keeps its fd for that.
static struct cached {
    ino_t ino;
    int fd;
    EGLImageKHR image;
    GLuint tex, fbo;
    uint64_t used;
} cache[CACHE];
static uint64_t use_counter;

// NULL when the compositor freed the framebuffer in the meantime
static struct cached *import_fb(uint32_t fb_id) {
    int fds[4];
    struct gb_fb_reply fb = request_fb(fb_id, fds, 0);
    if (fb.error) {
        for (int p = 0; p < 4; p++)
            if (fds[p] >= 0) close(fds[p]);
        if (fb.error != ENOENT) die("framebuffer %u: %s", fb_id, strerror(fb.error));
        return NULL;
    }
    struct stat st;
    if (fstat(fds[0], &st)) die("fstat dmabuf: %s", strerror(errno));
    for (int i = 0; i < CACHE; i++)
        if (cache[i].image && cache[i].ino == st.st_ino) {
            for (int p = 0; p < 4; p++)
                if (fds[p] >= 0) close(fds[p]);
            cache[i].used = ++use_counter;
            return &cache[i];
        }
    EGLint attrs[64], n = 0;
#define A(k, v) do { attrs[n++] = (k); attrs[n++] = (v); } while (0)
    A(EGL_WIDTH, fb.width);
    A(EGL_HEIGHT, fb.height);
    A(EGL_LINUX_DRM_FOURCC_EXT, fb.format);
    static const EGLint plane_keys[4][5] = {
        {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
         EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
         EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
         EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
         EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT}};
    for (uint32_t p = 0; p < fb.planes; p++) {
        A(plane_keys[p][0], fds[p]);
        A(plane_keys[p][1], fb.offsets[p]);
        A(plane_keys[p][2], fb.pitches[p]);
        if (fb.flags & DRM_MODE_FB_MODIFIERS) {
            A(plane_keys[p][3], (EGLint)(fb.modifier & 0xffffffff));
            A(plane_keys[p][4], (EGLint)(fb.modifier >> 32));
        }
    }
    attrs[n] = EGL_NONE;
#undef A
    EGLImageKHR image = egl_create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (image == EGL_NO_IMAGE_KHR)
        die("EGL import of framebuffer %u (format %.4s, modifier 0x%llx) failed: 0x%x", fb_id,
            (char *)&fb.format, (unsigned long long)fb.modifier, eglGetError());
    for (int p = 1; p < 4; p++)
        if (fds[p] >= 0) close(fds[p]);  // plane 0's fd stays open: it pins the dma-buf identity
    LOG("imported framebuffer %u: %ux%u %.4s modifier 0x%llx", fb_id, fb.width, fb.height,
        (char *)&fb.format, (unsigned long long)fb.modifier);

    struct cached *slot = &cache[0];
    for (int i = 1; i < CACHE; i++)
        if (cache[i].used < slot->used) slot = &cache[i];
    if (slot->image) {
        gl_delete_fbos(1, &slot->fbo);
        glDeleteTextures(1, &slot->tex);
        egl_destroy_image(dpy, slot->image);
        close(slot->fd);
    }
    slot->ino = st.st_ino;
    slot->fd = fds[0];
    slot->image = image;
    slot->used = ++use_counter;
    glGenTextures(1, &slot->tex);
    glBindTexture(GL_TEXTURE_2D, slot->tex);
    gl_image_target(GL_TEXTURE_2D, image);
    if (glGetError() != GL_NO_ERROR) die("binding framebuffer %u to a texture failed", fb_id);
    gl_gen_fbos(1, &slot->fbo);
    gl_bind_fbo(GL_READ_FRAMEBUFFER, slot->fbo);
    gl_fbo_texture(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, slot->tex, 0);
    if (gl_fbo_status(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        die("framebuffer %u cannot be read through an FBO", fb_id);
    return slot;
}

// ---------------------------------------------------------------- CUDA / NVENC
static CudaFunctions *cu;
static AVBufferRef *hw_device, *hw_frames;
static CUcontext cu_ctx;
static CUgraphicsResource cu_res;
static AVCodecContext *enc;
static AVBSFContext *bsf;
static AVFormatContext *mux;
static AVStream *stream;

#define CK(call) do { CUresult r_ = (call); if (r_ != CUDA_SUCCESS) die("%s failed: %d", #call, (int)r_); } while (0)

static void encoder_init(void) {
    if (av_hwdevice_ctx_create(&hw_device, AV_HWDEVICE_TYPE_CUDA, NULL, NULL, 0) < 0) die("no CUDA device");
    cu_ctx = ((AVCUDADeviceContext *)((AVHWDeviceContext *)hw_device->data)->hwctx)->cuda_ctx;
    if (cuda_load_functions(&cu, NULL) < 0) die("cannot load libcuda");
    CK(cu->cuCtxPushCurrent(cu_ctx));
    CK(cu->cuGraphicsGLRegisterImage(&cu_res, dst_tex, GL_TEXTURE_2D, CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY));
    CUcontext dummy;
    CK(cu->cuCtxPopCurrent(&dummy));

    hw_frames = av_hwframe_ctx_alloc(hw_device);
    AVHWFramesContext *fc = (AVHWFramesContext *)hw_frames->data;
    fc->format = AV_PIX_FMT_CUDA;
    fc->sw_format = AV_PIX_FMT_0BGR32;  // bytes R, G, B, X: the RGBA8 texture's layout
    fc->width = WIDTH;
    fc->height = HEIGHT;
    fc->initial_pool_size = 4;
    if (av_hwframe_ctx_init(hw_frames) < 0) die("CUDA frame pool failed");

    const AVCodec *codec = avcodec_find_encoder_by_name("h264_nvenc");
    if (!codec) die("libavcodec has no h264_nvenc");
    enc = avcodec_alloc_context3(codec);
    enc->width = WIDTH;
    enc->height = HEIGHT;
    enc->time_base = (AVRational){1, opt.fps};
    enc->framerate = (AVRational){opt.fps, 1};
    enc->pix_fmt = AV_PIX_FMT_CUDA;
    enc->hw_frames_ctx = av_buffer_ref(hw_frames);
    enc->bit_rate = opt.bitrate;
    enc->rc_max_rate = opt.bitrate;
    enc->rc_buffer_size = opt.vbv;
    enc->max_b_frames = 0;
    enc->gop_size = opt.fps * opt.keyframe_seconds;
    enc->level = opt.fps == 60 ? 42 : 51;
    enc->color_range = AVCOL_RANGE_MPEG;
    enc->colorspace = AVCOL_SPC_BT709;
    AVDictionary *o = NULL;
    // the same settings as the engine's FFmpeg command (engine.encoder_command)
    av_dict_set(&o, "preset", opt.preset, 0);
    av_dict_set(&o, "tune", "ull", 0);
    av_dict_set(&o, "rc", "cbr", 0);
    av_dict_set(&o, "zerolatency", "1", 0);
    av_dict_set(&o, "delay", "0", 0);
    av_dict_set(&o, "profile", opt.profile, 0);
    av_dict_set(&o, "aud", "1", 0);
    av_dict_set(&o, "forced-idr", "1", 0);
    av_dict_set(&o, "multipass", "qres", 0);
    av_dict_set(&o, "intra-refresh", "1", 0);
    av_dict_set(&o, "single-slice-intra-refresh", "0", 0);
    if (avcodec_open2(enc, codec, &o) < 0) die("cannot open h264_nvenc");
    av_dict_free(&o);

    // drop filler NAL units (type 12), like -bsf:v filter_units=remove_types=12
    const AVBitStreamFilter *f = av_bsf_get_by_name("filter_units");
    if (!f || av_bsf_alloc(f, &bsf) < 0) die("no filter_units bitstream filter");
    avcodec_parameters_from_context(bsf->par_in, enc);
    bsf->time_base_in = enc->time_base;
    av_opt_set(bsf->priv_data, "remove_types", "12", 0);
    if (av_bsf_init(bsf) < 0) die("filter_units init failed");

    if (avformat_alloc_output_context2(&mux, NULL, opt.format, "pipe:1") < 0) die("no %s muxer", opt.format);
    stream = avformat_new_stream(mux, NULL);
    avcodec_parameters_copy(stream->codecpar, bsf->par_out);
    stream->time_base = enc->time_base;
    if (avio_open(&mux->pb, "pipe:1", AVIO_FLAG_WRITE) < 0) die("cannot open stdout");
    mux->flush_packets = 1;
    if (avformat_write_header(mux, NULL) < 0) die("cannot write the %s header", opt.format);
}

static void write_packets(void) {
    AVPacket *pkt = av_packet_alloc();
    while (avcodec_receive_packet(enc, pkt) == 0) {
        if (av_bsf_send_packet(bsf, pkt) < 0) die("bitstream filter failed");
        while (av_bsf_receive_packet(bsf, pkt) == 0) {
            av_packet_rescale_ts(pkt, enc->time_base, stream->time_base);
            pkt->stream_index = 0;
            if (av_write_frame(mux, pkt) < 0) {
                stopping = 1;  // the reader went away
                break;
            }
            avio_flush(mux->pb);
        }
    }
    av_packet_free(&pkt);
}

// copy the RGBA8 texture into a CUDA frame and encode it
static void encode_texture(int64_t n) {
    AVFrame *frame = av_frame_alloc();
    if (av_hwframe_get_buffer(hw_frames, frame, 0) < 0) die("no CUDA frame");
    CK(cu->cuCtxPushCurrent(cu_ctx));
    CK(cu->cuGraphicsMapResources(1, &cu_res, 0));
    CUarray array;
    CK(cu->cuGraphicsSubResourceGetMappedArray(&array, cu_res, 0, 0));
    CUDA_MEMCPY2D copy = {0};
    copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
    copy.srcArray = array;
    copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.dstDevice = (CUdeviceptr)frame->data[0];
    copy.dstPitch = frame->linesize[0];
    copy.WidthInBytes = WIDTH * 4;
    copy.Height = HEIGHT;
    CK(cu->cuMemcpy2D(&copy));
    CK(cu->cuGraphicsUnmapResources(1, &cu_res, 0));
    CUcontext dummy;
    CK(cu->cuCtxPopCurrent(&dummy));
    frame->pts = n;
    // forced key frames, as the engine's -force_key_frames expression: every period, and every
    // tenth of a second during the first period so goggles that miss one IDR still start
    int64_t period = (int64_t)opt.fps * opt.keyframe_seconds;
    int step = opt.fps / 10 > 0 ? opt.fps / 10 : 1;
    if (n % period == 0 || (n < period && n % step == 0)) frame->pict_type = AV_PICTURE_TYPE_I;
    if (avcodec_send_frame(enc, frame) < 0) die("NVENC refused a frame");
    av_frame_free(&frame);
    write_packets();
}

// The cursor plane holds a small linear ARGB8888 buffer, which NVIDIA's EGL only imports as an
// external texture: map it instead and upload it (256x256, a fraction of a millisecond). Any
// failure here only drops the pointer from the picture, never the stream.
static struct {
    uint32_t fb_id;
    int fd;
    void *map;
    size_t size;
    uint32_t width, height, pitch;
    GLuint tex;
    int disabled;
} cur = {.fd = -1};

static void cursor_release(void) {
    if (cur.map) munmap(cur.map, cur.size);
    if (cur.fd >= 0) close(cur.fd);
    cur.map = NULL;
    cur.fd = -1;
    cur.fb_id = 0;
}

static int cursor_upload(uint32_t fb_id) {
    if (cur.disabled) return 0;
    if (fb_id != cur.fb_id) {
        cursor_release();
        int fds[4];
        struct gb_fb_reply fb = request_fb(fb_id, fds, 0);
        for (int p = 1; p < 4; p++)
            if (fds[p] >= 0) close(fds[p]);
        if (fb.error) {  // the compositor already dropped it: try again with the next state
            if (fds[0] >= 0) close(fds[0]);
            return 0;
        }
        if (fb.format != DRM_FORMAT_ARGB8888 || fb.planes != 1 ||
            ((fb.flags & DRM_MODE_FB_MODIFIERS) && fb.modifier != DRM_FORMAT_MOD_LINEAR)) {
            LOG("cursor framebuffer %u is %.4s modifier 0x%llx: pointer not shown", fb_id, (char *)&fb.format,
                (unsigned long long)fb.modifier);
            if (fds[0] >= 0) close(fds[0]);
            cur.disabled = 1;
            return 0;
        }
        cur.size = (size_t)fb.offsets[0] + (size_t)fb.pitches[0] * fb.height;
        cur.map = mmap(NULL, cur.size, PROT_READ, MAP_SHARED, fds[0], 0);
        if (cur.map == MAP_FAILED) {
            LOG("cannot map cursor framebuffer %u (%s): pointer not shown", fb_id, strerror(errno));
            cur.map = NULL;
            close(fds[0]);
            cur.disabled = 1;
            return 0;
        }
        cur.fd = fds[0];
        cur.fb_id = fb_id;
        cur.width = fb.width;
        cur.height = fb.height;
        cur.pitch = fb.pitches[0];
        if (!cur.tex) glGenTextures(1, &cur.tex);
        glBindTexture(GL_TEXTURE_2D, cur.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, cur.width, cur.height, 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        LOG("cursor framebuffer %u: %ux%u, mapped", fb_id, cur.width, cur.height);
    }
    // the compositor may redraw the same buffer for a new shape: upload on every use
    struct dma_buf_sync sync = {DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    ioctl(cur.fd, DMA_BUF_IOCTL_SYNC, &sync);
    glBindTexture(GL_TEXTURE_2D, cur.tex);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, cur.pitch / 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cur.width, cur.height, GL_BGRA, GL_UNSIGNED_BYTE,
                    (char *)cur.map + (cur.size - (size_t)cur.pitch * cur.height));
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    ioctl(cur.fd, DMA_BUF_IOCTL_SYNC, &sync);
    return 1;
}

// draw the cursor plane's picture where KMS shows it; row 0 of the target is the top of the screen
static void draw_cursor(const struct cursor_state *c) {
    if (c->w <= 0 || c->h <= 0 || !cursor_upload(c->fb_id)) return;
    gl_bind_fbo(GL_DRAW_FRAMEBUFFER, dst_fbo);
    glViewport(0, 0, WIDTH, HEIGHT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);  // KMS cursor images are premultiplied
    gl_use_program(cursor_program);
    glBindTexture(GL_TEXTURE_2D, cur.tex);
    gl_uniform4f(cursor_rect, 2.0f * c->x / WIDTH - 1, 2.0f * c->y / HEIGHT - 1,
                 2.0f * (c->x + c->w) / WIDTH - 1, 2.0f * (c->y + c->h) / HEIGHT - 1);
    gl_bind_vao(cursor_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_BLEND);
}

// ---------------------------------------------------------------- main loop
int main(int argc, char **argv) {
    parse_args(argc, argv);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    drm_open();
    fd_helper_start();
    egl_init();
    encoder_init();
    // A new framebuffer on the plane is a new picture: encode it at once. The compositor flips at
    // most once per refresh, so in motion pictures follow the output's own 100 Hz. On a still
    // screen, repeat the current picture every frame interval once a frame and a half has passed
    // without a flip, so the goggles keep a steady stream.
    const double interval = 1.0 / opt.fps, idle_after = 1.5 / opt.fps;
    int64_t n = 0, sent_before = 0, fresh = 0;
    double report = now_s(), busy = 0, busy_max = 0, last_send = 0;
    uint32_t last_fb = 0;
    struct cached *src = NULL;
    struct cursor_state last_cursor = {0};
    while (!stopping && (!opt.frames || n < opt.frames)) {
        drmModePlane *plane = drmModeGetPlane(drm_fd, plane_id);
        uint32_t fb_id = plane ? plane->fb_id : 0;
        drmModeFreePlane(plane);
        struct cursor_state cursor = cursor_read();
        double t0 = now_s();
        // a moved or changed pointer is a new picture too
        int pointer = memcmp(&cursor, &last_cursor, sizeof cursor) != 0;
        int changed = fb_id && (fb_id != last_fb || pointer);
        // last_send advances by one interval per repeat, so repeats come every interval
        int repeat = fb_id && !changed && t0 - last_send >= idle_after;
        if (!changed && !repeat) {
            struct timespec ts = {0, 500000};
            nanosleep(&ts, NULL);
            continue;
        }
        if (fb_id != last_fb || !src) {
            struct cached *got = import_fb(fb_id);
            if (!got) continue;  // already freed: read the plane again
            src = got;
        }
        fresh += changed;
        last_fb = fb_id;
        last_cursor = cursor;
        gl_bind_fbo(GL_READ_FRAMEBUFFER, src->fbo);
        gl_bind_fbo(GL_DRAW_FRAMEBUFFER, dst_fbo);
        gl_blit(0, 0, WIDTH, HEIGHT, 0, 0, WIDTH, HEIGHT, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        if (cursor.fb_id) draw_cursor(&cursor);
        glFlush();
        encode_texture(n++);
        // repeats keep a fixed cadence from the last send
        last_send = repeat && last_send ? last_send + interval : t0;
        double dt = now_s() - t0;
        busy += dt;
        if (dt > busy_max) busy_max = dt;
        double t = now_s();
        if (t - report >= 5) {
            LOG("smoothness: %.0f frames/s sent, %.0f new pictures/s, capture+encode %.1f ms mean, %.1f ms max",
                (n - sent_before) / (t - report), fresh / (t - report), 1000 * busy / (n - sent_before),
                1000 * busy_max);
            report = t;
            sent_before = n;
            busy = busy_max = 0;
            fresh = 0;
        }
    }
    avcodec_send_frame(enc, NULL);
    write_packets();
    av_write_trailer(mux);
    avio_closep(&mux->pb);
    fflush(NULL);
    _exit(0);  // skip the NVIDIA teardown that can hang
}
