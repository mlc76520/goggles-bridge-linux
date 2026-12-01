// gb-kms-fd: the only privileged part of gb-kms-capture (needs CAP_SYS_ADMIN, given with setcap).
//
// Started by gb-kms-capture with a connected UNIX socket as file descriptor 3. For each KMS
// framebuffer id it reads (uint32), it answers with the framebuffer's layout and passes its
// planes as dmabuf file descriptors (SCM_RIGHTS). DRM only hands out framebuffer handles to
// CAP_SYS_ADMIN, so this stays small and rarely changes, while gb-kms-capture can be rebuilt
// without setcap.
//
// Usage (by gb-kms-capture): gb-kms-fd /dev/dri/cardN   with the socket on fd 3
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "gb_kms_fd.h"

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s /dev/dri/cardN (socket on fd 3)\n", argv[0]);
        return 2;
    }
    int drm = open(argv[1], O_RDWR | O_CLOEXEC);
    if (drm < 0) {
        fprintf(stderr, "gb-kms-fd: cannot open %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    uint32_t fb_id;
    while (read(3, &fb_id, sizeof fb_id) == sizeof fb_id) {
        struct gb_fb_reply reply = {0};
        int fds[4] = {-1, -1, -1, -1};
        drmModeFB2 *fb = drmModeGetFB2(drm, fb_id);
        if (!fb) {
            reply.error = errno ? errno : ENOENT;
        } else if (!fb->handles[0]) {
            reply.error = EPERM;  // no CAP_SYS_ADMIN
        } else {
            reply.width = fb->width;
            reply.height = fb->height;
            reply.format = fb->pixel_format;
            reply.flags = fb->flags;
            reply.modifier = fb->modifier;
            for (int p = 0; p < 4 && fb->handles[p]; p++) {
                if (drmPrimeHandleToFD(drm, fb->handles[p], O_CLOEXEC | O_RDONLY, &fds[p])) {
                    reply.error = errno;
                    break;
                }
                reply.offsets[p] = fb->offsets[p];
                reply.pitches[p] = fb->pitches[p];
                reply.planes = p + 1;
            }
            // GETFB2 created handles for this client: close each distinct one
            for (int p = 0; p < 4; p++) {
                int dup = 0;
                for (int q = 0; q < p; q++) dup |= fb->handles[q] == fb->handles[p];
                if (fb->handles[p] && !dup) drmCloseBufferHandle(drm, fb->handles[p]);
            }
            drmModeFreeFB2(fb);
        }
        int count = reply.error ? 0 : (int)reply.planes;
        struct iovec iov = {&reply, sizeof reply};
        char control[CMSG_SPACE(sizeof(int) * 4)] = {0};
        struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
        if (count) {
            msg.msg_control = control;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * count);
            struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int) * count);
            memcpy(CMSG_DATA(c), fds, sizeof(int) * count);
        }
        if (sendmsg(3, &msg, MSG_NOSIGNAL) < 0) return 0;
        for (int p = 0; p < 4; p++)
            if (fds[p] >= 0) close(fds[p]);
    }
    return 0;
}
