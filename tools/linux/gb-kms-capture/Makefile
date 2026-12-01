# Build: make   (needs libdrm-devel, ffmpeg-devel, nv-codec-headers, libglvnd-devel)
# Then once, for the small privileged part only: sudo setcap cap_sys_admin+ep gb-kms-fd
PKGS = libdrm egl opengl libavcodec libavformat libavutil ffnvcodec
CFLAGS ?= -O2 -g -Wall -Wextra
all: gb-kms-capture gb-kms-fd
gb-kms-capture: gb_kms_capture.c gb_kms_fd.h
	$(CC) $(CFLAGS) $(shell pkg-config --cflags $(PKGS)) $(LDFLAGS) -o $@ $< $(shell pkg-config --libs $(PKGS)) -ldl
# rebuilding gb-kms-fd drops its capability: it only changes when gb_kms_fd.c does
gb-kms-fd: gb_kms_fd.c gb_kms_fd.h
	$(CC) $(CFLAGS) $(shell pkg-config --cflags libdrm) $(LDFLAGS) -o $@ $< $(shell pkg-config --libs libdrm)
clean:
	rm -f gb-kms-capture gb-kms-fd
.PHONY: all clean
