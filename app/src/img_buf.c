/* wifi-ota-zephyr-display — the /img receive buffer.
 *
 * A single static buffer in the board's 16 MB SDRAM2 (the same
 * region the LTDC framebuffer lives in — see the board dts
 * sdram2 node and img_buf.h for the hand-off contract).
 *
 * Zephyr's linker support places any object into a devicetree
 * memory region by section name; the LTDC driver uses the same
 * trick for its framebuffers (display_stm32_ltdc.c), so the two
 * coexist without a shared-multi-heap.
 */

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <zephyr/linker/devicetree_regions.h>

#include "img_buf.h"

/* LINKER_DT_NODE_REGION_NAME(sdram2) resolves to the section the
 * board dts names for the sdram2 node ("SDRAM2") — same placement
 * as FRAME_BUFFER_SECTION in the LTDC driver. */
Z_GENERIC_SECTION(LINKER_DT_NODE_REGION_NAME(DT_NODELABEL(sdram2)))
__aligned(32) static uint8_t img_buf[IMG_BYTES];

uint8_t *img_buf_get(void)
{
	return img_buf;
}
