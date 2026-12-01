// Reply from gb-kms-fd for one framebuffer id; the planes' dmabufs come as SCM_RIGHTS.
#pragma once
#include <stdint.h>

struct gb_fb_reply {
    int32_t error;  // errno, 0 on success
    uint32_t width, height, format, flags, planes;
    uint64_t modifier;
    uint32_t offsets[4], pitches[4];
};
