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

/* MediaTek mt-i2c registers (MT6785 i2c5: SLAVE_ADDR is at 0x04) */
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

	/* Step 1: write 1-byte register index */
	i2c_wr(I2C_FIFO_ADDR_CLR, 1);
	i2c_wr(I2C_INTR_STAT, 0xffffu);
	i2c_wr(I2C_CONTROL, I2C_CTL_ACKERR_DET | I2C_CTL_CLK_EXT);
	i2c_wr(I2C_SLAVE_ADDR, (uint32_t)(slave << 1));
	i2c_wr(I2C_TRANSFER_LEN, 1);
	i2c_wr(I2C_TRANSFER_LEN_AUX, 0);
	i2c_wr(I2C_TRANSAC_LEN, 1);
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

	/* Step 2: read 1 byte */
	i2c_wr(I2C_FIFO_ADDR_CLR, 1);
	i2c_wr(I2C_INTR_STAT, 0xffffu);
	i2c_wr(I2C_CONTROL, I2C_CTL_ACKERR_DET | I2C_CTL_CLK_EXT);
	i2c_wr(I2C_SLAVE_ADDR, (uint32_t)((slave << 1) | 1u));
	i2c_wr(I2C_TRANSFER_LEN, 1);
	i2c_wr(I2C_TRANSFER_LEN_AUX, 0);
	i2c_wr(I2C_TRANSAC_LEN, 1);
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
		return -2;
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

volatile int g_mtk_charger_online = -1;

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
			/* CHG_STAT[7:6]: 01=charging, 10=done; bit 1: VBUS_RDY */
			g_mtk_charger_online = ((st & 0xc0u) == 0x40u || (st & 0xc0u) == 0x80u || (st & 0x02u)) ? 1 : 0;
			(void)c3;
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
	volatile uint32_t *infra = (volatile uint32_t *)ml_io_map((vm_offset_t)hakios_board()->blocks.infracfg_ao, 0x1000);
	printf("mtkchg: pre infra cg0=%#x cg1=%#x cg2=%#x cg3=%#x i2c5[04=%#x 0c=%#x 20=%#x 30=%#x 70=%#x 94=%#x]\n",
	    infra ? infra[0x90/4] : 0, infra ? infra[0x94/4] : 0,
	    infra ? infra[0xac/4] : 0, infra ? infra[0xc8/4] : 0,
	    i2c_rd(0x04), i2c_rd(0x0c), i2c_rd(0x20), i2c_rd(0x30), i2c_rd(0x70), i2c_rd(0x94));
	/* Un-gate I2C5 clock in infracfg_ao (SW_CG_1 bit 16 / SW_CG_0 bit 11) and soft-reset I2C5 */
	if (infra) {
		infra[0x8c / 4] = (1u << 16);
		__asm__ volatile("dsb sy" ::: "memory");
	}
	int rc = i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_DEV_INFO, &dev_id);
	if (rc != 0) {
		printf("mtkchg: MT6360 @ 0x34 did not ack on i2c5 (rc=%d intr=%#x fifo=%#x)\n",
		    rc, i2c_rd(I2C_INTR_STAT), i2c_rd(0x30));
		return;
	}
	i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL2, &c2);
	i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL3, &c3);
	i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL13, &c13);
	i2c5_read_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_STAT, &st);
	g_mtk_charger_online = ((st & 0xc0u) == 0x40u || (st & 0xc0u) == 0x80u || (st & 0x02u)) ? 1 : 0;

	/* Disable charger WDT (bit 7 of CHG_CTRL13) and ensure CHG_EN (bit 0 of CHG_CTRL2) */
	if (c13 & 0x80u) {
		i2c5_write_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL13, (uint8_t)(c13 & ~0x80u));
	}
	if (!(c2 & 0x01u)) {
		i2c5_write_reg(MT6360_SLAVE_ADDR, MT6360_REG_CHG_CTRL2, (uint8_t)(c2 | 0x01u));
	}
	/* Release D+/D- from MT6360 BC1.2 charger detection (DEVICE_TYPE 0x22 bit 7 = USBCHGEN) so MTU3 sees USB host */
	{
		uint8_t dt = 0;
		if (i2c5_read_reg(MT6360_SLAVE_ADDR, 0x22u, &dt) == 0 && (dt & 0x80u)) {
			i2c5_write_reg(MT6360_SLAVE_ADDR, 0x22u, (uint8_t)(dt & ~0x80u));
		}
		printf("mtkchg: MT6360 id=%#x ctrl2=%#x ctrl3=%#x ctrl13=%#x stat=%#x dt22=%#x (WDT off, CHG_EN on, USBCHGEN off)\n",
		    dev_id, c2, c3, c13, st, dt);
	}

	if (kernel_thread_start(mtk_charger_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
