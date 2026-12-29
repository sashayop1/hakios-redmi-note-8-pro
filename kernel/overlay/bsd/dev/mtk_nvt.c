/*
 * Novatek NT36672A SPI5 touchscreen driver for Redmi Note 8 Pro (begonia).
 * Activated by boot-arg touchscreen=3 when the board lists feature "touch-nvt".
 *
 * The loader uploads the SRAM firmware (novatek_nt36672a_g7_fw01.bin) over SPI5
 * and triggers BOOT_RDY (0x3f10d <- 1) before jumping to XNU. This driver polls
 * GPIO1 (active-low IRQ) and reads up to 5 finger reports from EVENT_BUF_ADDR
 * (0x21c00) in a single 32-byte SPI5 FIFO transfer.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios_input.h>
#include "hakios_board.h"
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define SPI5_PHYS               ((vm_offset_t)hakios_board()->blocks.spi5)
#define SPI5_SIZE               0x1000
#define GPIO_PHYS               ((vm_offset_t)hakios_board()->blocks.gpio)
#define GPIO_SIZE               0x1000

#define GPIO_DIN0               0x200
#define PIN_IRQ                 1

#define SPI_CFG0                0x00
#define SPI_CFG1                0x04
#define SPI_TX_DATA             0x10
#define SPI_RX_DATA             0x14
#define SPI_CMD                 0x18
#define SPI_STATUS0             0x1c
#define SPI_PAD_SEL             0x24
#define SPI_CFG2                0x28

#define SPI_CMD_ACT             (1u << 0)
#define SPI_CMD_RST             (1u << 2)
#define SPI_CMD_TXMSBF          (1u << 12)
#define SPI_CMD_RXMSBF          (1u << 13)
#define SPI_STATUS0_DONE        (1u << 0)
#define SPI_FIFO_BYTES          32
#define SPI_TICKS               4       /* 26 MHz / 8 = 3.25 MHz */

#define NVT_EVENT_BUF_ADDR      0x21c00u
#define NVT_FWINFO_ADDR         0x21c78u
#define MAX_FINGERS             4

static vm_offset_t spi, gpio;
static uint32_t panel_w = 1080, panel_h = 2340, fit;
static bool down[MAX_FINGERS], spi_bit_shift;
static uint32_t last_x[MAX_FINGERS], last_y[MAX_FINGERS];
static unsigned reports, touches;

static inline uint32_t
rd(vm_offset_t base, uint32_t at)
{
	return *(volatile uint32_t *)(base + at);
}

static inline void
wr(vm_offset_t base, uint32_t at, uint32_t value)
{
	*(volatile uint32_t *)(base + at) = value;
}

static inline bool
irq_asserted(void)
{
	return ((rd(gpio, GPIO_DIN0) >> PIN_IRQ) & 1u) != 0;
}

static bool
spi_fifo(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	uint32_t words = (length + 3) / 4;

	if (length == 0 || length > SPI_FIFO_BYTES) {
		return false;
	}
	wr(spi, SPI_CMD, SPI_CMD_RST);
	wr(spi, SPI_CMD, 0);
	wr(spi, SPI_CFG2, ((SPI_TICKS - 1) << 0) | ((SPI_TICKS - 1) << 16));
	wr(spi, SPI_CFG0, ((SPI_TICKS - 1) << 0) | ((SPI_TICKS - 1) << 16));
	wr(spi, SPI_PAD_SEL, 0);
	wr(spi, SPI_CMD, SPI_CMD_TXMSBF | SPI_CMD_RXMSBF);
	wr(spi, SPI_CFG1, ((length - 1) << 16) | ((SPI_TICKS - 1) << 0));

	for (uint32_t w = 0; w < words; w++) {
		uint32_t v = 0;
		for (uint32_t b = 0; b < 4; b++) {
			uint32_t i = w * 4 + b;
			v |= (uint32_t)(tx && i < length ? tx[i] : 0xff) << (8 * b);
		}
		wr(spi, SPI_TX_DATA, v);
	}
	wr(spi, SPI_CMD, rd(spi, SPI_CMD) | SPI_CMD_ACT);
	for (uint32_t spin = 0; !(rd(spi, SPI_STATUS0) & SPI_STATUS0_DONE); spin++) {
		if (spin > 200000) {
			return false;
		}
	}
	for (uint32_t w = 0; w < words; w++) {
		uint32_t v = rd(spi, SPI_RX_DATA);
		for (uint32_t b = 0; b < 4; b++) {
			uint32_t i = w * 4 + b;
			if (rx && i < length) {
				rx[i] = (uint8_t)(v >> (8 * b));
			}
		}
	}
	return true;
}

static bool
nvt_set_page(uint32_t addr)
{
	uint8_t pg[3] = { 0xff, (uint8_t)((addr >> 15) & 0xff), (uint8_t)((addr >> 7) & 0xff) };
	return spi_fifo(pg, NULL, 3);
}

static bool
nvt_read(uint32_t addr, uint8_t *out, uint32_t len)
{
	uint8_t tx[SPI_FIFO_BYTES], rx[SPI_FIFO_BYTES];
	uint32_t extra = spi_bit_shift ? 1 : 0;

	if (len + 2 + extra > SPI_FIFO_BYTES) {
		return false;
	}
	for (uint32_t i = 0; i < len + 2 + extra; i++) {
		tx[i] = 0xff;
	}
	tx[0] = (uint8_t)(addr & 0x7f);
	if (!nvt_set_page(addr) || !spi_fifo(tx, rx, len + 2 + extra)) {
		return false;
	}
	for (uint32_t i = 0; i < len; i++) {
		out[i] = spi_bit_shift
		    ? (uint8_t)((rx[i + 2] << 1) | (rx[i + 3] >> 7))
		    : rx[i + 2];
	}
	return true;
}

static uint32_t
picture_x(uint32_t x)
{
	if (fit == 2 && panel_h != 0) {
		uint32_t fill_w = (uint32_t)((uint64_t)panel_h * 750u / 1624u);
		uint32_t crop_x = fill_w > panel_w ? (fill_w - panel_w) / 2 : 0;
		return (x + crop_x) * 65535u / (fill_w > 1 ? fill_w - 1 : 1);
	}
	return x * 65535u / (panel_w > 1 ? panel_w - 1 : 1);
}

static uint32_t
picture_y(uint32_t y)
{
	if (fit == 1 && panel_w != 0) {
		uint32_t pic_h = (uint32_t)((uint64_t)panel_w * 1624u / 750u);
		uint32_t top = panel_h > pic_h ? (panel_h - pic_h) / 2 : 0;
		if (y <= top) {
			return 0;
		}
		y -= top;
		return y >= pic_h ? 65535u : y * 65535u / (pic_h > 1 ? pic_h - 1 : 1);
	}
	return y * 65535u / (panel_h > 1 ? panel_h - 1 : 1);
}

static void
process_report(const uint8_t *pt)
{
	bool seen[MAX_FINGERS] = { false };

	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		unsigned pos = 1 + 6 * i;
		uint8_t id = pt[pos] >> 3;
		uint8_t status = pt[pos] & 0x07;

		if (id == 0 || id > MAX_FINGERS) {
			continue;
		}
		uint32_t which = id - 1;
		if (status == 1 || status == 2) {
			uint32_t x = ((uint32_t)pt[pos + 1] << 4) | ((uint32_t)pt[pos + 3] >> 4);
			uint32_t y = ((uint32_t)pt[pos + 2] << 4) | ((uint32_t)pt[pos + 3] & 0x0f);

			if (x >= panel_w) {
				x = panel_w - 1;
			}
			if (y >= panel_h) {
				y = panel_h - 1;
			}
			last_x[which] = x;
			last_y[which] = y;
			seen[which] = true;
			touches++;
			if (!down[which] && touches <= 10) {
				printf("nvt: touch down f=%u (%u, %u)\n", which, x, y);
			}
			hakios_touch_post(down[which] ? HAKIOS_TOUCH_MOVE : HAKIOS_TOUCH_DOWN,
			    which, picture_x(x), picture_y(y));
			down[which] = true;
		}
	}
	for (unsigned which = 0; which < MAX_FINGERS; which++) {
		if (down[which] && !seen[which]) {
			if (touches <= 10) {
				printf("nvt: touch up f=%u (%u, %u)\n", which, last_x[which], last_y[which]);
			}
			hakios_touch_post(HAKIOS_TOUCH_UP, which,
			    picture_x(last_x[which]), picture_y(last_y[which]));
			down[which] = false;
		}
	}
	reports++;
}

static void
nvt_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t buf[30];
	uint32_t poll_us = 8000;

	PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));
	PE_parse_boot_argn("fbfit", &fit, sizeof(fit));
	if (poll_us < 250 || poll_us > 100000) {
		poll_us = 8000;
	}
	if (hakios_board()->display.width) {
		panel_w = hakios_board()->display.width;
	}
	if (hakios_board()->display.height) {
		panel_h = hakios_board()->display.height;
	}
	spi = ml_io_map(SPI5_PHYS, SPI5_SIZE);
	gpio = ml_io_map(GPIO_PHYS, GPIO_SIZE);

	if (nvt_read(NVT_FWINFO_ADDR, buf, 8)) {
		if (buf[0] == 0x8d) {
			spi_bit_shift = true;
			nvt_read(NVT_FWINFO_ADDR, buf, 8);
		}
		printf("nvt: fw_ver=0x%02x (%ux%u, %ux%u px, shift=%d)\n",
		    buf[0], buf[2], buf[3], panel_w, panel_h, spi_bit_shift ? 1 : 0);
	} else {
		printf("nvt: SPI5 read failed\n");
	}

	for (unsigned tick = 1;; tick++) {
		if (nvt_read(NVT_EVENT_BUF_ADDR, buf + 1, 29)) {
			static uint8_t prev_b1 = 0xff;
			if (buf[1] != prev_b1 && touches < 10) {
				printf("nvt: raw %02x %02x %02x %02x %02x %02x\n",
				    buf[1], buf[2], buf[3], buf[4], buf[5], buf[6]);
				prev_b1 = buf[1];
			}
			process_report(buf);
		}
		if ((tick <= 625u * 8u && (tick % 625u) == 0) ||
		    (tick % (60 * (1000000 / poll_us)) == 0)) {
			printf("nvt: %u reports, %u touches, irq=%s raw=%02x\n",
			    reports, touches, irq_asserted() ? "high" : "low", buf[1]);
		}
		delay(poll_us);
	}
}

void
mtk_nvt_init(void)
{
	uint32_t which = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &which, sizeof(which)) || which != 3) {
		return;
	}
	if (!hakios_board_wants(HAKIOS_HAS_TOUCH_NVT, "touchscreen=3")) {
		return;
	}
	if (kernel_thread_start(nvt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("nvt: cannot start touch thread\n");
	}
}
