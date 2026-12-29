/*
 * MT6360 sub-PMIC charger keep-alive for MediaTek boards (I2C5 @ 0x34).
 *
 * Keeps charging enabled under XNU by disabling/petting the MT6360 charger
 * watchdog timer (CHG_CTRL13 bit 7) and ensuring CHG_EN (CHG_CTRL2 bit 0)
 * stays asserted. Activated by boot-arg `mtkchg=1` when board features
 * include `charger-mt6360`.
 */

#include <stdint.h>
#include <stdbool.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/hakios_input.h>
#include "hakios_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void delay(int usec);

/* MediaTek mt-i2c registers (v2) */
#define I2C_DATA_PORT           0x00
#define I2C_SLAVE_ADDR          0x04
#define I2C_INTR_MASK           0x08
#define I2C_INTR_STAT           0x0c
#define I2C_CONTROL             0x10
#define I2C_TRANSFER_LEN        0x14
#define I2C_TRANSAC_LEN         0x18
#define I2C_START               0x24
#define I2C_FIFO_ADDR_CLR       0x38
#define I2C_TRANSFER_LEN_AUX    0x6c

#define I2C_INTR_COMP           0x01u
#define I2C_INTR_ACKERR         0x02u
#define I2C_INTR_HS_NACKERR     0x04u

#define I2C_CTL_RS              0x02u
#define I2C_CTL_CLK_EXT         0x08u
#define I2C_CTL_DIR_CHANGE      0x10u
#define I2C_CTL_ACKERR_DET      0x20u

/* MT6360 PMU / Charger registers (7-bit I2C address 0x34) */
#define MT6360_SLAVE_ADDR       0x34u
#define MT6360_REG_DEV_INFO     0x00u
#define MT6360_REG_CHG_CTRL2    0x12u
#define MT6360_REG_CHG_CTRL3    0x13u
#define MT6360_REG_CHG_CTRL13   0x1du
#define MT6360_REG_CHG_STAT     0x4au

static volatile uint32_t *g_i2c5;

static inline uint32_t
i2c_rd(uint32_t off)
{
	return g_i2c5[off / 4];
}

static inline void
i2c_wr(uint32_t off, uint32_t val)
{
	g_i2c5[off / 4] = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static int
i2c5_read_reg(uint8_t slave, uint8_t reg, uint8_t *val)
{
	uint32_t st;
	int i;

	i2c_wr(I2C_FIFO_ADDR_CLR, 1);
	i2c_wr(I2C_INTR_STAT, 0xffffu);
	i2c_wr(I2C_CONTROL, I2C_CTL_ACKERR_DET | I2C_CTL_CLK_EXT | I2C_CTL_DIR_CHANGE | I2C_CTL_RS);
	i2c_wr(I2C_SLAVE_ADDR, (uint32_t)(slave << 1));
	i2c_wr(I2C_TRANSFER_LEN, 1);
	i2c_wr(I2C_TRANSFER_LEN_AUX, 1);
	i2c_wr(I2C_TRANSAC_LEN, 2);
	i2c_wr(I2C_DATA_PORT, reg);
	i2c_wr(I2C_START, 1);

	for (i = 0; i < 2000; i++) {
		st = i2c_rd(I2C_INTR_STAT);
		if (st & (I2C_INTR_COMP | I2C_INTR_ACKERR | I2C_INTR_HS_NACKERR)) {
			break;
		}
		delay(5);
	}
	i2c_wr(I2C_INTR_STAT, st);
	if (!(st & I2C_INTR_COMP) || (st & (I2C_INTR_ACKERR | I2C_INTR_HS_NACKERR))) {
		return -1;
	}
	*val = (uint8_t)(i2c_rd(I2C_DATA_PORT) & 0xffu);
	return 0;
}

static int
i2c5_write_reg(uint8_t slave, uint8_t reg, uint8_t val)
{
	uint32_t st;
	int i;

	i2c_wr(I2C_FIFO_ADDR_CLR, 1);
	i2c_wr(I2C_INTR_STAT, 0xffffu);
	i2c_wr(I2C_CONTROL, I2C_CTL_ACKERR_DET | I2C_CTL_CLK_EXT);
	i2c_wr(I2C_SLAVE_ADDR, (uint32_t)(slave << 1));
	i2c_wr(I2C_TRANSFER_LEN, 2);
	i2c_wr(I2C_TRANSFER_LEN_AUX, 0);
	i2c_wr(I2C_TRANSAC_LEN, 1);
	i2c_wr(I2C_DATA_PORT, reg);
	i2c_wr(I2C_DATA_PORT, val);
	i2c_wr(I2C_START, 1);

	for (i = 0; i < 2000; i++) {
		st = i2c_rd(I2C_INTR_STAT);
		if (st & (I2C_INTR_COMP | I2C_INTR_ACKERR | I2C_INTR_HS_NACKERR)) {
			break;
		}
		delay(5);
	}
	i2c_wr(I2C_INTR_STAT, st);
	if (!(st & I2C_INTR_COMP) || (st & (I2C_INTR_ACKERR | I2C_INTR_HS_NACKERR))) {
		return -1;
	}
	return 0;
}

static void
mtk_charger_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint8_t c2, c3, c13, st;

	for (;;) {
		delay_for_interval(5000, NSEC_PER_MSEC);
		if (i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL13, &c13) == 0 && (c13 & 0x80u)) {
			i2c5_write_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL13, (uint8_t)(c13 & ~0x80u));
		}
		if (i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL2, &c2) == 0 && !(c2 & 0x01u)) {
			i2c5_write_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL2, (uint8_t)(c2 | 0x01u));
		}
		if (i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL3, &c3) == 0 &&
		    i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_STAT, &st) == 0) {
			/* Periodically keep alive silently unless debugging */
			(void)c3;
			(void)st;
		}
	}
}

void
mtk_charger_init(void)
{
	uint32_t on = 0;
	uint8_t dev_id = 0, c2 = 0, c3 = 0, c13 = 0, st = 0;
	thread_t th;

	if (!PE_parse_boot_argn("mtkchg", &on, sizeof(on)) || !on) {
		return;
	}
	if (!hakios_board_wants(HAKIOS_HAS_CHARGER_MT6360, "mtkchg=1")) {
		return;
	}
	g_i2c5 = (volatile uint32_t *)ml_io_map((vm_offset_t)hakios_board()->blocks.i2c5, 0x1000);
	if (g_i2c5 == NULL) {
		printf("mtkchg: could not map i2c5\n");
		return;
	}
	if (i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_DEV_INFO, &dev_id) != 0) {
		printf("mtkchg: MT6360 @ 0x34 did not ack on i2c5 (intr %#x)\n", i2c_rd(I2C_INTR_STAT));
		return;
	}
	i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL2, &c2);
	i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL3, &c3);
	i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL13, &c13);
	i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_STAT, &st);

	/* Disable charger WDT (bit 7 of CHG_CTRL13) and ensure CHG_EN (bit 0 of CHG_CTRL2) */
	if (c13 & 0x80u) {
		i2c5_write_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL13, (uint8_t)(c13 & ~0x80u));
	}
	if (!(c2 & 0x01u)) {
		i2c5_write_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL2, (uint8_t)(c2 | 0x01u));
	}

	printf("mtkchg: MT6360 id=%#x ctrl2=%#x ctrl3=%#x ctrl13=%#x stat=%#x (WDT off, CHG_EN on)\n",
	    dev_id, c2, c3, c13, st);

	if (kernel_thread_start(mtk_charger_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
