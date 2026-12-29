/*
 * Speaker audio driver for Redmi Note 8 Pro (begonia):
 * TFA9874 SmartPA on I2C6 (0x11005000, addr 0x34, GPIO24 reset) + MT6785 AFE (0x11210000) DL1 -> I2S3.
 * Activated by boot-arg mtkaudio=1 when the board lists feature "audio-tfa9874".
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/hakios_audio.h>
#include <sys/hakios_input.h>
#include "hakios_board.h"
#include <sys/systm.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void delay(int usec);
extern kern_return_t thread_terminate(thread_t thread);

#define I2C_DATA_PORT           0x00
#define I2C_SLAVE_ADDR          0x04
#define I2C_INTR_MASK           0x08
#define I2C_INTR_STAT           0x0c
#define I2C_CONTROL             0x10
#define I2C_TRANSFER_LEN        0x14
#define I2C_TRANSAC_LEN         0x18
#define I2C_DELAY_LEN           0x1c
#define I2C_TIMING              0x20
#define I2C_START               0x24
#define I2C_FIFO_ADDR_CLR       0x38
#define I2C_IO_CONFIG           0x3c
#define I2C_HS                  0x44
#define I2C_CLOCK_DIV           0x48
#define I2C_TRANSFER_LEN_AUX    0x5c

#define TFA_ADDR                0x34u
#define GPIO_DIR0_SET           0x004u
#define GPIO_DOUT0_CLR          0x108u
#define GPIO_MODE3              0x330u

#define AFE_TOP_CON0            0x000u
#define AFE_DAC_CON0            0x010u
#define AFE_I2S_CON3            0x040u
#define AFE_DL1_CON0            0x04cu
#define AFE_DL1_BASE_MSB        0x050u
#define AFE_DL1_BASE            0x054u
#define AFE_DL1_CUR_MSB         0x058u
#define AFE_DL1_CUR             0x05cu
#define AFE_DL1_END_MSB         0x060u
#define AFE_DL1_END             0x064u
#define AFE_CONN32              0x480u
#define AFE_CONN33              0x484u

#define DMA_BYTES               4096u
#define DMA_FRAMES              (DMA_BYTES / 4u)

static vm_offset_t i2c6, afe, gpio, infracfg, topckgen, spm;
static int16_t *dma_buf;
static uint64_t dma_pa;
static uint32_t dma_wr_frame;

static inline uint32_t
rd32(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr32(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
}

static int
tfa_read16(uint8_t reg, uint16_t *out)
{
	/* 2-step read matching mtk_charger.c on i2c5 */
	wr32(i2c6, I2C_FIFO_ADDR_CLR, 1);
	wr32(i2c6, I2C_INTR_STAT, 0xffffu);
	wr32(i2c6, I2C_CONTROL, 0x28u); /* ACKERR_DET | CLK_EXT */
	wr32(i2c6, I2C_SLAVE_ADDR, TFA_ADDR << 1);
	wr32(i2c6, I2C_TRANSFER_LEN, 1);
	wr32(i2c6, I2C_TRANSFER_LEN_AUX, 0);
	wr32(i2c6, I2C_TRANSAC_LEN, 1);
	wr32(i2c6, I2C_DATA_PORT, reg);
	__builtin_arm_dsb(0xf);
	wr32(i2c6, I2C_START, 1);
	for (int i = 0; i < 4000; i++) {
		uint32_t st = rd32(i2c6, I2C_INTR_STAT);
		if (st & 0x7u) {
			wr32(i2c6, I2C_INTR_STAT, st);
			if ((st & 0x7u) != 1u) {
				return -1;
			}
			goto read_step;
		}
		delay(5);
	}
	return -2;

read_step:
	wr32(i2c6, I2C_FIFO_ADDR_CLR, 1);
	wr32(i2c6, I2C_INTR_STAT, 0xffffu);
	wr32(i2c6, I2C_CONTROL, 0x28u);
	wr32(i2c6, I2C_SLAVE_ADDR, (TFA_ADDR << 1) | 1u);
	wr32(i2c6, I2C_TRANSFER_LEN, 2);
	wr32(i2c6, I2C_TRANSFER_LEN_AUX, 0);
	wr32(i2c6, I2C_TRANSAC_LEN, 1);
	__builtin_arm_dsb(0xf);
	wr32(i2c6, I2C_START, 1);
	for (int i = 0; i < 4000; i++) {
		uint32_t st = rd32(i2c6, I2C_INTR_STAT);
		if (st & 0x7u) {
			wr32(i2c6, I2C_INTR_STAT, st);
			if ((st & 0x7u) != 1u) {
				return -3;
			}
			uint8_t hi = (uint8_t)(rd32(i2c6, I2C_DATA_PORT) & 0xffu);
			uint8_t lo = (uint8_t)(rd32(i2c6, I2C_DATA_PORT) & 0xffu);
			*out = ((uint16_t)hi << 8) | lo;
			return 0;
		}
		delay(5);
	}
	return -4;
}

static int
tfa_write16(uint8_t reg, uint16_t val)
{
	wr32(i2c6, I2C_FIFO_ADDR_CLR, 1);
	wr32(i2c6, I2C_INTR_STAT, 0xffffu);
	wr32(i2c6, I2C_CONTROL, 0x28u); /* ACKERR_DET | CLK_EXT */
	wr32(i2c6, I2C_SLAVE_ADDR, TFA_ADDR << 1);
	wr32(i2c6, I2C_TRANSFER_LEN, 3);
	wr32(i2c6, I2C_TRANSFER_LEN_AUX, 0);
	wr32(i2c6, I2C_TRANSAC_LEN, 1);
	wr32(i2c6, I2C_DATA_PORT, reg);
	wr32(i2c6, I2C_DATA_PORT, (uint8_t)(val >> 8));
	wr32(i2c6, I2C_DATA_PORT, (uint8_t)(val & 0xffu));
	__builtin_arm_dsb(0xf);
	wr32(i2c6, I2C_START, 1);
	for (int i = 0; i < 4000; i++) {
		uint32_t st = rd32(i2c6, I2C_INTR_STAT);
		if (st & 0x7u) {
			wr32(i2c6, I2C_INTR_STAT, st);
			return (st & 0x7u) == 1u ? 0 : -1;
		}
		delay(5);
	}
	return -2;
}

static uint32_t
mtk_audio_sink(const int16_t *frames, uint32_t count)
{
	if (!dma_buf || count == 0) {
		return count;
	}
	uint32_t todo = count;
	if (todo > DMA_FRAMES) {
		frames += (todo - DMA_FRAMES) * 2u;
		todo = DMA_FRAMES;
	}
	for (uint32_t i = 0; i < todo; i++) {
		uint32_t pos = (dma_wr_frame % DMA_FRAMES) * 2u;
		dma_buf[pos] = frames[i * 2u];
		dma_buf[pos + 1] = frames[i * 2u + 1];
		dma_wr_frame++;
	}
	__builtin_arm_dsb(0xf);
	return count;
}

static void
mtk_audio_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint16_t rev = 0, sys = 0, sts = 0;
	vm_offset_t kva = 0;

	/* Un-gate infra_audio (CG0 bit 25), infra_audio_26m_bclk (CG2 bit 4), infra_i2c6 (CG1 bit 17), and topckgen audio clocks */
	if (infracfg) {
		wr32(infracfg, 0x84u, 1u << 25);
		wr32(infracfg, 0x8cu, 1u << 17); /* CLK_INFRA_I2C6 */
		wr32(infracfg, 0xa8u, 1u << 4);
	}
	if (topckgen) {
		wr32(topckgen, 0x088u, (1u << 7) | (1u << 15) | (1u << 23) | (1u << 31)); /* CLK_CFG_4_CLR */
		wr32(topckgen, 0x004u, (1u << 16) | (1u << 17) | (1u << 18) | (1u << 19)); /* CLK_CFG_UPDATE */
	}
	/* Power on MTCMOS_AUDIO (spm_mtcmos_ctrl_audio from Android kernel) */
	if (spm) {
		wr32(spm, 0x31cu, rd32(spm, 0x31cu) | (1u << 2));
		wr32(spm, 0x31cu, rd32(spm, 0x31cu) | (1u << 3));
		__builtin_arm_dsb(0xf);
		for (int i = 0; i < 1000; i++) {
			if ((rd32(spm, 0x160u) & (1u << 24)) && (rd32(spm, 0x164u) & (1u << 24))) {
				break;
			}
			delay(10);
		}
		wr32(spm, 0x31cu, rd32(spm, 0x31cu) & ~(1u << 4));
		wr32(spm, 0x31cu, rd32(spm, 0x31cu) & ~(1u << 1));
		wr32(spm, 0x31cu, rd32(spm, 0x31cu) | (1u << 0));
		wr32(spm, 0x31cu, rd32(spm, 0x31cu) & ~(1u << 8));
		__builtin_arm_dsb(0xf);
		for (int i = 0; i < 1000; i++) {
			if (!(rd32(spm, 0x31cu) & (1u << 12))) {
				break;
			}
			delay(10);
		}
		if (infracfg) {
			wr32(infracfg, 0x2a4u, 0x80000000u); /* INFRA_TOPAXI_PROTECTEN_CLR */
			__builtin_arm_dsb(0xf);
		}
		printf("mtkaudio: spm160=0x%08x pwr_con=0x%08x\n", rd32(spm, 0x160u), rd32(spm, 0x31cu));
	}

	/* Mirror working i2c5 config registers (0x1c..0x50) onto i2c6 */
	vm_offset_t i2c5 = ml_io_map((vm_offset_t)hakios_board()->blocks.i2c5, 0x1000);
	if (i2c5) {
		printf("mtkaudio: i2c5 1c=%x 20=%x 28=%x 2c=%x 30=%x 34=%x 3c=%x 44=%x 48=%x 4c=%x 50=%x\n",
		    rd32(i2c5, 0x1cu), rd32(i2c5, 0x20u), rd32(i2c5, 0x28u), rd32(i2c5, 0x2cu),
		    rd32(i2c5, 0x30u), rd32(i2c5, 0x34u), rd32(i2c5, 0x3cu), rd32(i2c5, 0x44u),
		    rd32(i2c5, 0x48u), rd32(i2c5, 0x4cu), rd32(i2c5, 0x50u));
		wr32(i2c6, 0x1cu, rd32(i2c5, 0x1cu));
		wr32(i2c6, 0x20u, rd32(i2c5, 0x20u));
		wr32(i2c6, 0x28u, rd32(i2c5, 0x28u));
		wr32(i2c6, 0x2cu, rd32(i2c5, 0x2cu));
		wr32(i2c6, 0x34u, rd32(i2c5, 0x34u));
		wr32(i2c6, 0x3cu, 0x3u);
		wr32(i2c6, 0x44u, rd32(i2c5, 0x44u));
		wr32(i2c6, 0x48u, 0x0505u);
		wr32(i2c6, 0x4cu, rd32(i2c5, 0x4cu));
		wr32(i2c6, 0x50u, rd32(i2c5, 0x50u));
	}
	printf("mtkaudio: i2c6 post timing=0x%x io=0x%x div=0x%x gpiom5=0x%x\n",
	    rd32(i2c6, I2C_TIMING), rd32(i2c6, I2C_IO_CONFIG), rd32(i2c6, I2C_CLOCK_DIV), rd32(gpio, 0x350u));
	wr32(gpio, GPIO_MODE3, rd32(gpio, GPIO_MODE3) & ~0xfu);
	wr32(gpio, GPIO_DIR0_SET, 1u << 24);
	wr32(gpio, GPIO_DOUT0_CLR, 1u << 24);
	delay(10000);

	int rc_rev = tfa_read16(0x03u, &rev);
	int rc_sys = tfa_read16(0x00u, &sys);
	printf("mtkaudio: tfa9874(gpio24=0) rev=0x%04x (rc=%d) sys=0x%04x (rc=%d) fifo=0x%x\n",
	    rev, rc_rev, sys, rc_sys, rd32(i2c6, 0x30u));
	if (rev == 0x0000u || rev == 0xffffu) {
		wr32(gpio, 0x104u, 1u << 24); /* GPIO_DOUT0_SET -> test gpio24=1 */
		delay(10000);
		rc_rev = tfa_read16(0x03u, &rev);
		rc_sys = tfa_read16(0x00u, &sys);
		printf("mtkaudio: tfa9874(gpio24=1) rev=0x%04x (rc=%d) sys=0x%04x (rc=%d) fifo=0x%x\n",
		    rev, rc_rev, sys, rc_sys, rd32(i2c6, 0x30u));
	}

	if (rc_rev == 0 && (rev & 0x00ffu) == 0x74u) {
		static const struct { uint8_t reg; uint16_t val; } tfa_init[] = {
			{ 0x00u, 0x0002u }, /* I2CR soft reset */
			{ 0x02u, 0x07c0u },
			{ 0x20u, 0xf000u },
			{ 0x21u, 0x0171u },
			{ 0x22u, 0x0004u },
			{ 0x23u, 0x0018u },
			{ 0x26u, 0x0001u },
			{ 0x27u, 0x0002u },
			{ 0x51u, 0x0020u },
			{ 0x52u, 0x0040u },
			{ 0x56u, 0x0200u },
			{ 0x58u, 0x0010u },
			{ 0x61u, 0x03c4u },
			{ 0x64u, 0x4000u },
			{ 0x68u, 0x0050u },
			{ 0x6fu, 0x01a1u },
			{ 0x70u, 0x00d0u },
			{ 0x74u, 0x0260u },
			{ 0x75u, 0x1e80u },
			{ 0x76u, 0x1bf8u },
		};
		tfa_write16(0x00u, 0x0002u);
		delay(2000);
		for (unsigned i = 1; i < sizeof(tfa_init) / sizeof(tfa_init[0]); i++) {
			tfa_write16(tfa_init[i].reg, tfa_init[i].val);
		}
		tfa_write16(0x00u, 0x0338u); /* AMPE | DCA | SBSL | MANSCONF | MANAOOSC */
		delay(5000);
		tfa_read16(0x00u, &sys);
		tfa_read16(0x10u, &sts);
		printf("mtkaudio: tfa9874 init sys=0x%04x sts10=0x%04x\n", sys, sts);
	}

	if (kmem_alloc(kernel_map, &kva, DMA_BYTES, KMA_ZERO, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
		dma_buf = (int16_t *)kva;
		dma_pa = kvtophys(kva);

		/* Un-gate AFE clocks and route DL1 (I05/I06) -> I2S3 (O32/O33) at 48 kHz */
		uint32_t top0 = rd32(afe, AFE_TOP_CON0);
		wr32(afe, AFE_TOP_CON0, top0 & ~0x0b300044u);
		wr32(afe, AFE_DL1_BASE_MSB, (uint32_t)(dma_pa >> 32));
		wr32(afe, AFE_DL1_BASE, (uint32_t)dma_pa);
		wr32(afe, AFE_DL1_END_MSB, (uint32_t)((dma_pa + DMA_BYTES - 1) >> 32));
		wr32(afe, AFE_DL1_END, (uint32_t)(dma_pa + DMA_BYTES - 1));
		wr32(afe, AFE_DL1_CON0, 0x0a003000u);
		wr32(afe, AFE_CONN32, rd32(afe, AFE_CONN32) | (1u << 5));
		wr32(afe, AFE_CONN33, rd32(afe, AFE_CONN33) | (1u << 6));
		/* Generate a short 500 Hz (96 frames/cycle) soft test beep for 250 ms, then zero */
		for (uint32_t i = 0; i < DMA_FRAMES; i++) {
			uint32_t ph = i % 96u;
			int16_t s = (ph < 48u) ? 4000 : -4000;
			dma_buf[i * 2u] = s;
			dma_buf[i * 2u + 1u] = s;
		}
		__builtin_arm_dsb(0xf);

		wr32(afe, AFE_I2S_CON3, 0x0a09u);
		wr32(afe, AFE_DAC_CON0, rd32(afe, AFE_DAC_CON0) | 0x11u); /* AFE_ON (bit 0) | DL1_ON (bit 4) */
		uint32_t cur0 = rd32(afe, AFE_DL1_CUR);
		delay(250000);
		uint32_t cur1 = rd32(afe, AFE_DL1_CUR);
		bzero(dma_buf, DMA_BYTES);
		__builtin_arm_dsb(0xf);
		printf("mtkaudio: afe top0=0x%08x->0x%08x pa=0x%llx i2s3=0x%08x cur=0x%08x->0x%08x\n",
		    top0, rd32(afe, AFE_TOP_CON0), (unsigned long long)dma_pa, rd32(afe, AFE_I2S_CON3), cur0, cur1);
		hakios_audio_set_sink("mt6785-tfa9874", mtk_audio_sink);
	} else {
		printf("mtkaudio: dma alloc failed\n");
	}

	thread_terminate(current_thread());
}

void
mtk_audio_init(void)
{
	uint32_t en = 0;

	if (!hakios_board_has(HAKIOS_HAS_AUDIO_TFA9874)) {
		return;
	}
	if (!PE_parse_boot_argn("mtkaudio", &en, sizeof(en)) || !en) {
		return;
	}
	i2c6 = ml_io_map((vm_offset_t)hakios_board()->blocks.i2c6, 0x1000);
	afe = ml_io_map((vm_offset_t)hakios_board()->blocks.afe, 0x2000);
	gpio = ml_io_map((vm_offset_t)hakios_board()->blocks.gpio, 0x1000);
	infracfg = ml_io_map((vm_offset_t)hakios_board()->blocks.infracfg_ao, 0x1000);
	topckgen = ml_io_map((vm_offset_t)hakios_board()->blocks.topckgen, 0x1000);
	spm = ml_io_map((vm_offset_t)hakios_board()->blocks.spm, 0x1000);
	if (!i2c6 || !afe || !gpio) {
		printf("mtkaudio: io_map failed\n");
		return;
	}
	thread_t th = NULL;
	if (kernel_thread_start(mtk_audio_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
