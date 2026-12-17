#ifndef _LINUX_JZ_OSD0_H
#define _LINUX_JZ_OSD0_H

#include <linux/ioctl.h>
#include <linux/types.h>

/*
 * /dev/jz_osd0 - Hardware Dual-OSD Foreground 0 (FG0) userspace overlay API
 * for Ingenic JZ4760B (RS-97 Plus, RetroFW Kernel+ #16).
 *
 * FG0 sits directly above FG1 (the IPU game framebuffer) in the JZ4760B LCDC,
 * composited in hardware at 0% CPU with color-key transparency and global alpha.
 */

struct jz_osd0_info {
	__u32 width;       /* Native panel width (320) */
	__u32 height;      /* Native panel height (480) */
	__u32 bpp;         /* Bits per pixel (16 = RGB565) */
	__u32 stride;      /* Bytes per scanline (640) */
	__u32 size;        /* mmap byte size (PAGE_ALIGN(stride * height)) */
	__u32 flip_count;  /* Monotonic fb0 pan/flip counter for hardware FPS */
	__u32 vsync_count; /* LCDC/IPU VSync counter */
	__u32 ipu_ratio;   /* 0=Full, 1=Aspect, 2=Original, 3=4:3 */
	__u32 backlight;   /* Current backlight level (0..100) */
	__u32 tve_mode;    /* 0=LCD, 1=PAL, 2=NTSC */
	__u32 ipu_filter;  /* 0=Smooth (Bilinear), 1=Crisp (Sharp-Bilinear), 2=Sharp (Nearest) */
};

struct jz_osd0_state {
	__u8  enabled;     /* 0=hidden, 1=visible on LCD */
	__u8  alpha_en;    /* 0=opaque (except colorkey), 1=global alpha blend */
	__u8  alpha;       /* 0..255 (255=opaque, ~215=translucent glass) */
	__u8  colorkey_en; /* 1=pixels matching colorkey_rgb are 100% transparent */
	__u32 colorkey_rgb;/* 24-bit 0x00RRGGBB (0x000000 = RGB565 0x0000) */
};

struct jz_osd0_flush {
	__u32 y;           /* First scanline to flush */
	__u32 h;           /* Scanlines to flush (0 = full plane) */
};

#define JZ_OSD0_IOC_MAGIC          'O'
#define JZ_OSD0_IOC_GET_INFO       _IOR(JZ_OSD0_IOC_MAGIC, 1, struct jz_osd0_info)
#define JZ_OSD0_IOC_SET_STATE      _IOW(JZ_OSD0_IOC_MAGIC, 2, struct jz_osd0_state)
#define JZ_OSD0_IOC_FLUSH          _IOW(JZ_OSD0_IOC_MAGIC, 3, struct jz_osd0_flush)
#define JZ_OSD0_IOC_SET_IPU_RATIO  _IOW(JZ_OSD0_IOC_MAGIC, 4, __u32)
#define JZ_OSD0_IOC_SET_IPU_FILTER _IOW(JZ_OSD0_IOC_MAGIC, 5, __u32)

#endif /* _LINUX_JZ_OSD0_H */
