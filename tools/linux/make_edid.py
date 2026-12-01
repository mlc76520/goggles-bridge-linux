"""Write an EDID for the goggles' monitor: 1920x1080 at 100 Hz (CVT reduced blanking), 60 Hz fallback.

A CTA-861 extension with an HDMI vendor block declares a 340 MHz TMDS limit: without it the
driver treats the output as single-link DVI (165 MHz) and drops the 235.66 MHz 100 Hz mode.

The NVIDIA DRM driver applies the kernel's EDID override (debugfs edid_override or
drm.edid_firmware) to a connector forced on, so an empty HDMI output becomes a monitor.

Usage: make_edid.py OUTPUT.bin
"""
import struct
import sys


def dtd(clock_khz, ha, hb, hfp, hsync, va, vb, vfp, vsync, hpos=True, vpos=False, mm=(480, 270)):
    c = clock_khz // 10
    flags = 0x18 | (0x02 if hpos else 0) | (0x04 if vpos else 0)  # digital separate sync
    return bytes([
        c & 0xFF, c >> 8,
        ha & 0xFF, hb & 0xFF, ((ha >> 8) << 4) | (hb >> 8),
        va & 0xFF, vb & 0xFF, ((va >> 8) << 4) | (vb >> 8),
        hfp & 0xFF, hsync & 0xFF, ((vfp & 0xF) << 4) | (vsync & 0xF),
        ((hfp >> 8) << 6) | ((hsync >> 8) << 4) | ((vfp >> 4) << 2) | (vsync >> 4),
        mm[0] & 0xFF, mm[1] & 0xFF, ((mm[0] >> 8) << 4) | (mm[1] >> 8),
        0, 0, flags])


def text(tag, value):
    return bytes([0, 0, 0, tag, 0]) + (value.encode('ascii')[:13] + b'\n').ljust(13, b' ')


def edid():
    name = 'LNX'  # the kernel's own built-in EDIDs use this manufacturer id
    mfg = sum((ord(ch) - 64) << s for ch, s in zip(name, (10, 5, 0)))
    head = b'\x00\xff\xff\xff\xff\xff\xff\x00' + struct.pack('>H', mfg) + struct.pack('<HI', 0x0901, 1)
    head += bytes([1, 36, 1, 4])                 # week 1 of 2026, EDID 1.4
    head += bytes([0xA2, 48, 27, 120, 0x06])     # digital, 8 bpc, HDMI-a, 48x27 cm, gamma 2.2, RGB
    head += bytes([0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54])  # sRGB chromaticity
    head += bytes([0, 0, 0]) + b'\x01\x01' * 8   # no established or standard timings
    # 1920x1080 at 99.998 Hz: CVT-RB, htotal 2080, vtotal 1133, 235.66 MHz
    body = dtd(235660, 1920, 160, 48, 32, 1080, 53, 3, 5, hpos=True, vpos=False)
    # 1920x1080 at 60 Hz (CTA-861 VIC 16) as a fallback
    body += dtd(148500, 1920, 280, 88, 44, 1080, 45, 4, 5, hpos=True, vpos=True)
    # range limits: 50-100 Hz vertical, 30-160 kHz horizontal, 240 MHz
    body += bytes([0, 0, 0, 0xFD, 0, 50, 100, 30, 160, 24, 0x00, 0x0A]) + b' ' * 6
    body += text(0xFC, 'DJI Goggles')
    block = head + body + bytes([1])             # one extension block
    assert len(block) == 127, len(block)
    return block + bytes([(-sum(block)) & 0xFF]) + cta_extension()


def cta_extension():
    video = bytes([0x40 | 1, 16])                          # video data block: VIC 16, 1080p60
    hdmi = bytes([0x60 | 6, 0x03, 0x0C, 0x00,              # vendor block, HDMI OUI 00-0C-03
                  0x10, 0x00,                              # physical address 1.0.0.0
                  0x00, 340 // 5])                         # no deep colour; max TMDS 340 MHz
    hdmi = bytes([0x60 | (len(hdmi) - 1)]) + hdmi[1:]
    blocks = video + hdmi
    head = bytes([0x02, 0x03, 4 + len(blocks), 0x00])      # CTA rev 3, DTDs follow, RGB only
    ext = head + blocks
    ext += dtd(235660, 1920, 160, 48, 32, 1080, 53, 3, 5, hpos=True, vpos=False)
    ext = ext.ljust(127, b'\x00')
    return ext + bytes([(-sum(ext)) & 0xFF])


if __name__ == '__main__':
    data = edid()
    with open(sys.argv[1], 'wb') as f:
        f.write(data)
    ok = all(sum(data[i:i + 128]) % 256 == 0 for i in range(0, len(data), 128))
    print(f'wrote {len(data)} bytes, checksums ok: {ok}')
