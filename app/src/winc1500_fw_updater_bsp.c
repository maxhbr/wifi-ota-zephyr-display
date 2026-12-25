/*
 * Minimal BSP/bus shim for the one-shot WINC1500 firmware updater
 * (CONFIG_APP_WINC1500_FW_UPDATER).
 *
 * Why this exists: with CONFIG_WIFI_WINC1500=n the Zephyr net driver
 * and its shims are not compiled — deliberately: the driver's
 * POST_KERNEL auto-init (winc1500_init → m2m_wifi_init →
 * wait_for_bootrom) hangs FOREVER on a chip whose flash is blank
 * (TIMEOUT is 0xffffffff there), which is exactly the state this
 * updater must recover. The ASF HAL itself still compiles
 * (CONFIG_ATMEL_WINC1500=y), but the driver shims that used to
 * provide the nm_bsp and nm_bus entry points are gone — so the
 * updater provides its own, the same DT-driven pattern
 * (atmel,winc1500 node from the adafruit_winc1500 shield + the
 * CS-polarity fixup overlay), without any net-stack dependencies.
 *
 * The ASF sources get CONF_WINC_USE_SPI / NM_EDGE_INTERRUPT via
 * image-wide compile definitions (app/CMakeLists.txt) because the
 * include chain that used to define them
 * (nm_bsp_internal.h → wifi_winc1500_nm_bsp_internal.h →
 * wifi_winc1500_config.h) is gated on CONFIG_WIFI_WINC1500.
 */

#define DT_DRV_COMPAT atmel_winc1500

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>

#include "bsp/include/nm_bsp.h"
#include "common/include/nm_common.h"
#include "bus_wrapper/include/nm_bus_wrapper.h"

/* Same bus limit as the driver shim: the ASF SPI transfer protocol
 * chunks nm_read_block/nm_write_block to this size. */
#define NM_BUS_MAX_TRX_SZ 256

tstrNmBusCapabilities egstrNmBusCapabilities = {
	NM_BUS_MAX_TRX_SZ
};

static const struct spi_dt_spec winc_spi =
	SPI_DT_SPEC_INST_GET(0, SPI_WORD_SET(8) | SPI_TRANSFER_MSB);
static const struct gpio_dt_spec winc_chip_en =
	GPIO_DT_SPEC_INST_GET(0, enable_gpios);
static const struct gpio_dt_spec winc_irq =
	GPIO_DT_SPEC_INST_GET(0, irq_gpios);
static const struct gpio_dt_spec winc_reset =
	GPIO_DT_SPEC_INST_GET(0, reset_gpios);

static struct gpio_callback winc_gpio_cb;
static void (*isr_function)(void);

static inline void chip_isr(const struct device *port,
			    struct gpio_callback *cb,
			    gpio_port_pins_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	if (isr_function) {
		isr_function();
	}
}

int8_t nm_bsp_init(void)
{
	isr_function = NULL;
	nm_bsp_reset();
	return 0;
}

int8_t nm_bsp_deinit(void)
{
	return 0;
}

void nm_bsp_reset(void)
{
	gpio_pin_set_dt(&winc_chip_en, 0);
	gpio_pin_set_dt(&winc_reset, 1);
	nm_bsp_sleep(100);

	gpio_pin_set_dt(&winc_chip_en, 1);
	nm_bsp_sleep(10);

	gpio_pin_set_dt(&winc_reset, 0);
	nm_bsp_sleep(10);
}

void nm_bsp_sleep(uint32 u32TimeMsec)
{
	k_busy_wait(u32TimeMsec * 1000);
}

void nm_bsp_register_isr(void (*isr_fun)(void))
{
	isr_function = isr_fun;

	gpio_init_callback(&winc_gpio_cb, chip_isr, BIT(winc_irq.pin));
	(void)gpio_add_callback(winc_irq.port, &winc_gpio_cb);
}

void nm_bsp_interrupt_ctrl(uint8 enable)
{
	gpio_pin_interrupt_configure_dt(&winc_irq,
		enable ? GPIO_INT_EDGE_TO_ACTIVE : GPIO_INT_DISABLE);
}

static int8_t spi_rw(uint8_t *mosi, uint8_t *miso, uint16_t size)
{
	const struct spi_buf buf_tx = {
		.buf = mosi,
		.len = size
	};
	const struct spi_buf_set tx = {
		.buffers = &buf_tx,
		.count = 1
	};
	const struct spi_buf buf_rx = {
		.buf = miso,
		.len = miso ? size : 0
	};
	const struct spi_buf_set rx = {
		.buffers = &buf_rx,
		.count = 1
	};

	if (spi_transceive_dt(&winc_spi, &tx, &rx)) {
		return M2M_ERR_BUS_FAIL;
	}

	return M2M_SUCCESS;
}

int8_t nm_bus_init(void *pvinit)
{
	ARG_UNUSED(pvinit);

	if (!gpio_is_ready_dt(&winc_chip_en)) {
		return -ENODEV;
	}
	gpio_pin_configure_dt(&winc_chip_en, GPIO_OUTPUT_LOW);

	if (!gpio_is_ready_dt(&winc_irq)) {
		return -ENODEV;
	}
	gpio_pin_configure_dt(&winc_irq, GPIO_INPUT);

	if (!gpio_is_ready_dt(&winc_reset)) {
		return -ENODEV;
	}
	gpio_pin_configure_dt(&winc_reset, GPIO_OUTPUT_LOW);

	if (!spi_is_ready_dt(&winc_spi)) {
		return -ENODEV;
	}

	nm_bsp_reset();
	nm_bsp_sleep(1);

	nm_bsp_interrupt_ctrl(1);

	return 0;
}

int8_t nm_bus_ioctl(uint8_t cmd, void *parameter)
{
	switch (cmd) {
	case NM_BUS_IOCTL_RW: {
		tstrNmSpiRw *param = (tstrNmSpiRw *)parameter;

		return spi_rw(param->pu8InBuf, param->pu8OutBuf, param->u16Sz);
	}
	default:
		return -1;
	}
}

int8_t nm_bus_deinit(void)
{
	return M2M_SUCCESS;
}

int8_t nm_bus_reinit(void *config)
{
	ARG_UNUSED(config);
	return 0;
}
