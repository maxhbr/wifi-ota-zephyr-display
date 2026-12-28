/*
 * Copyright (c) 2026 Marcus Huber
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_IMG_BUF_H_
#define APP_IMG_BUF_H_

#include <stddef.h>
#include <stdint.h>

/* The /img contract: raw RGB565, exactly 480x272 pixels, little-
 * endian (byte per pixel LOW first — same layout the LTDC panel
 * scans out of its own framebuffer), no header, no compression.
 * scripts/notify-img.py produces this from any Pillow-openable
 * input. 480*272*2 bytes. */
#define IMG_W 480
#define IMG_H 272
#define IMG_BYTES (IMG_W * IMG_H * 2)

/**
 * @brief The image receive buffer (SDRAM2, 261120 bytes).
 *
 * Linker-placed in the same 16 MB SDRAM2 region as the LTDC
 * framebuffer (both are static objects in the region section;
 * the linker allocates them without overlap). NOT cacheable
 * (the region declares ATTR_MPU_RAM_NOCACHE), so the display
 * never sees stale lines while the server thread is still
 * draining into the buffer.
 *
 * Single-owner hand-off: the notification server is the only
 * writer, and it calls ui_notify_image() only AFTER the full
 * body has arrived — no tearing, no locking.
 *
 * @return pointer to IMG_BYTES bytes of RGB565
 */
uint8_t *img_buf_get(void);

#endif /* APP_IMG_BUF_H_ */
