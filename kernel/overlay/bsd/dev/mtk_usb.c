/*
 * MediaTek MTU3 USB 2.0 High-Speed CDC-ACM serial gadget for live kernel logs.
 *
 * Streams the ramoops console ringbuffer (`hakios_board()->ramoops.console`)
 * over USB CDC-ACM (VID 0x0525 / PID 0xa4a7) so macOS/Linux hosts can read
 * kernel and userspace logs in real time via /dev/cu.usbmodem* while iOS runs.
 * Activated by boot-arg `mtkusb=1` when board features include `usb-mtu3`.
 */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/hakios_input.h>
#include "hakios_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void delay(int usec);

/* MTU3 IPPC registers (relative to mtu3_ippc 0x11203e00) */
#define IPPC_PW_CTRL0           0x0000u
#define IPPC_PW_CTRL1           0x0004u
#define IPPC_PW_CTRL2           0x0008u
#define IPPC_U3_CTRL_0P         0x0030u
#define IPPC_U2_CTRL_0P         0x0050u

#define IPPC_PORT_DIS           (1u << 0)
#define IPPC_PORT_PDN           (1u << 1)
#define IPPC_PORT_HOST_SEL      (1u << 2)

/* MTU3 Device registers (relative to mtu3 0x11201000) */
#define U3D_LV1ISR              0x0000u
#define U3D_EPISR               0x0030u
#define U3D_EP0CSR              0x0100u
#define U3D_TX1CSR0             0x0110u
#define U3D_TX1CSR1             0x0114u
#define U3D_TX1CSR2             0x0118u
#define U3D_RX1CSR0             0x0210u
#define U3D_RX1CSR1             0x0214u
#define U3D_RX1CSR2             0x0218u
#define U3D_FIFO0               0x0300u
#define U3D_FIFO(n)             (0x0300u + 4u * (uint32_t)(n))

/* EP0CSR bits (MTU3: MPS in [9:0], flags in [23:16]) */
#define EP0_MPS_MASK            0x3ffu
#define EP0_SETUPPKTRDY         (1u << 16)
#define EP0_RXPKTRDY            (1u << 17)
#define EP0_TXPKTRDY            (1u << 18)
#define EP0_DATAEND             (1u << 19)
#define EP0_SENDSTALL           (1u << 21)
#define EP0_SENTSTALL           (1u << 22)

/* TXnCSR0 bits (MTU3: MPS in [10:0], flags in [23:16]) */
#define TX_MPS_MASK             0x7ffu
#define TX_TXPKTRDY             (1u << 16)
#define TX_FIFOFULL             (1u << 17)
#define TX_FIFOEMPTY            (1u << 18)
#define TX_CLRDATATOG           (1u << 22)
#define TX_FLUSHFIFO            (1u << 23)

/* RXnCSR0 bits (MTU3: MPS in [10:0], flags in [23:16]) */
#define RX_MPS_MASK             0x7ffu
#define RX_RXPKTRDY             (1u << 16)
#define RX_CLRDATATOG           (1u << 22)
#define RX_FLUSHFIFO            (1u << 23)

/* MTU3 Device / USB2 CSR registers (relative to mtu3 0x11201000) */
#define U3D_DEVICE_CONF         0x0c80u
#define U3D_POWER_MANAGEMENT    0x2404u
#define U3D_DEVICE_CONTROL      0x240cu
#define U3D_COMMON_USB_INTR_EN  0x2418u
#define U3D_COMMON_USB_INTR     0x241cu

#define DEV_ADDR_SHIFT          24
#define DEV_ADDR_MASK           (0x7fu << 24)
#define PM_SUSPENDM_EN          (1u << 0)
#define PM_HS_ENABLE            (1u << 5)
#define PM_SOFT_CONN            (1u << 6)

#define INTR_SUSPEND            (1u << 0)
#define INTR_RESUME             (1u << 1)
#define INTR_RESET              (1u << 2)

/* Ramoops persistent_ram_buffer header */
#define PERSISTENT_RAM_SIG      0x43474244u /* "DBGC" */
struct ramoops_hdr {
	uint32_t sig;
	uint32_t start;
	uint32_t size;
	uint8_t  data[];
};

static volatile uint32_t *g_mtu3;
static volatile uint32_t *g_ippc;
static volatile uint32_t *g_phy;
static volatile const struct ramoops_hdr *g_ramoops;
static uint32_t g_ramoops_cap;
static uint32_t g_read_pos;
static bool g_configured;
static bool g_dtr;
static uint8_t g_pending_addr;
static bool g_set_addr_pending;

static const uint8_t g_dev_desc[18] = {
	18, 1, 0x00, 0x02,      /* bLength, DEVICE, USB 2.00 */
	0x02, 0x00, 0x00,       /* CDC class */
	64,                     /* bMaxPacketSize0 */
	0x25, 0x05,             /* idVendor  0x0525 (Netchip / Linux Gadget) */
	0xa7, 0xa4,             /* idProduct 0xa4a7 (CDC Serial) */
	0x00, 0x01,             /* bcdDevice 1.00 */
	1, 2, 3,                /* iManufacturer, iProduct, iSerialNumber */
	1                       /* bNumConfigurations */
};

static const uint8_t g_cfg_desc[67] = {
	/* Configuration Descriptor */
	9, 2, 67, 0, 2, 1, 0, 0x80, 250,
	/* Interface 0: CDC Control */
	9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,
	/* CDC Header */
	5, 0x24, 0x00, 0x10, 0x01,
	/* CDC Call Management */
	5, 0x24, 0x01, 0x00, 1,
	/* CDC ACM */
	4, 0x24, 0x02, 0x02,
	/* CDC Union */
	5, 0x24, 0x06, 0, 1,
	/* Endpoint 3 Interrupt IN (notify) */
	7, 5, 0x83, 0x03, 16, 0, 10,
	/* Interface 1: CDC Data */
	9, 4, 1, 0, 2, 0x0a, 0x00, 0x00, 0,
	/* Endpoint 1 Bulk IN (512 bytes HS) */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,
	/* Endpoint 2 Bulk OUT (512 bytes HS) */
	7, 5, 0x02, 0x02, 0x00, 0x02, 0
};

static const uint8_t g_str0[] = { 4, 3, 0x09, 0x04 };
static const uint8_t g_str1[] = { 14, 3, 'H',0, 'a',0, 'k',0, 'i',0, 'O',0, 'S',0 };
static const uint8_t g_str2[] = { 28, 3, 'H',0, 'a',0, 'k',0, 'i',0, 'O',0, 'S',0, ' ',0, 'C',0, 'o',0, 'n',0, 's',0, 'o',0, 'l',0, 'e',0 };
static const uint8_t g_str3[] = { 18, 3, 'B',0, 'E',0, 'G',0, 'O',0, 'N',0, 'I',0, 'A',0, '1',0 };

static uint8_t g_line_coding[7] = { 0x00, 0xc2, 0x01, 0x00, 0, 0, 8 }; /* 115200 8N1 */

static inline uint32_t
u3d_rd(uint32_t off)
{
	return g_mtu3[off / 4];
}

static inline void
u3d_wr(uint32_t off, uint32_t val)
{
	g_mtu3[off / 4] = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t
ippc_rd(uint32_t off)
{
	return g_ippc[off / 4];
}

static inline void
ippc_wr(uint32_t off, uint32_t val)
{
	g_ippc[off / 4] = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
fifo_write(int ep, const uint8_t *buf, uint32_t len)
{
	volatile uint8_t *fifo8 = (volatile uint8_t *)((uintptr_t)g_mtu3 + U3D_FIFO(ep));
	uint32_t i = 0;

	while (i + 4 <= len) {
		uint32_t w = (uint32_t)buf[i] | ((uint32_t)buf[i + 1] << 8) |
		    ((uint32_t)buf[i + 2] << 16) | ((uint32_t)buf[i + 3] << 24);
		u3d_wr(U3D_FIFO(ep), w);
		i += 4;
	}
	while (i < len) {
		*fifo8 = buf[i++];
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
fifo_read(int ep, uint8_t *buf, uint32_t len)
{
	volatile uint8_t *fifo8 = (volatile uint8_t *)((uintptr_t)g_mtu3 + U3D_FIFO(ep));
	uint32_t i = 0;

	while (i + 4 <= len) {
		uint32_t w = u3d_rd(U3D_FIFO(ep));
		buf[i] = (uint8_t)(w & 0xffu);
		buf[i + 1] = (uint8_t)((w >> 8) & 0xffu);
		buf[i + 2] = (uint8_t)((w >> 16) & 0xffu);
		buf[i + 3] = (uint8_t)((w >> 24) & 0xffu);
		i += 4;
	}
	while (i < len) {
		buf[i++] = *fifo8;
	}
}

static void
ep0_send(const uint8_t *data, uint32_t len, uint32_t wlen)
{
	uint32_t n = len < wlen ? len : wlen;
	uint32_t off = 0;

	while (off < n) {
		uint32_t chunk = n - off;
		bool last;
		int t;

		if (chunk > 64) {
			chunk = 64;
		}
		last = (off + chunk == n);
		fifo_write(0, data + off, chunk);
		u3d_wr(U3D_EP0CSR, (u3d_rd(U3D_EP0CSR) & EP0_MPS_MASK) |
		    EP0_TXPKTRDY | (last ? EP0_DATAEND : 0));
		off += chunk;
		if (!last) {
			for (t = 0; t < 10000 && (u3d_rd(U3D_EP0CSR) & EP0_TXPKTRDY); t++) {
				delay(1);
			}
		}
	}
	if (n == 0) {
		u3d_wr(U3D_EP0CSR, (u3d_rd(U3D_EP0CSR) & EP0_MPS_MASK) | EP0_TXPKTRDY | EP0_DATAEND);
	}
}

static void
mtu3_config_eps(void)
{
	/* EP1 Bulk IN (MPS=512, FIFO addr=64/8=8, segsize=512->4) */
	u3d_wr(U3D_TX1CSR2, (8u & 0x1fffu) | (4u << 16));
	u3d_wr(U3D_TX1CSR1, (2u << 4)); /* Bulk */
	u3d_wr(U3D_TX1CSR0, 512u | TX_CLRDATATOG | TX_FLUSHFIFO);

	/* EP2 Bulk OUT (MPS=512, FIFO addr=576/8=72, segsize=512->4) */
	u3d_wr(U3D_RX1CSR2 + 0x10u, (72u & 0x1fffu) | (4u << 16));
	u3d_wr(U3D_RX1CSR1 + 0x10u, (2u << 4)); /* Bulk */
	u3d_wr(U3D_RX1CSR0 + 0x10u, 512u | RX_CLRDATATOG | RX_FLUSHFIFO);

	/* EP3 Interrupt IN (MPS=16, FIFO addr=1088/8=136, segsize=64->1) */
	u3d_wr(U3D_TX1CSR2 + 0x20u, (136u & 0x1fffu) | (1u << 16));
	u3d_wr(U3D_TX1CSR1 + 0x20u, (3u << 4) | (4u << 8)); /* Interrupt */
	u3d_wr(U3D_TX1CSR0 + 0x20u, 16u | TX_CLRDATATOG | TX_FLUSHFIFO);
}

static void
handle_setup(void)
{
	uint8_t setup[8];
	uint8_t bmReq, bReq;
	uint16_t wVal, wIdx, wLen;
	uint32_t csr;

	fifo_read(0, setup, 8);
	csr = u3d_rd(U3D_EP0CSR) & EP0_MPS_MASK;
	/* Clear SETUPPKTRDY */
	u3d_wr(U3D_EP0CSR, csr | EP0_SETUPPKTRDY);

	bmReq = setup[0];
	bReq = setup[1];
	wVal = (uint16_t)(setup[2] | (setup[3] << 8));
	wIdx = (uint16_t)(setup[4] | (setup[5] << 8));
	wLen = (uint16_t)(setup[6] | (setup[7] << 8));
	(void)wIdx;

	if ((bmReq & 0x60u) == 0x00u) {
		/* Standard request */
		if (bReq == 6) { /* GET_DESCRIPTOR */
			uint8_t dtype = (uint8_t)(wVal >> 8);
			uint8_t didx = (uint8_t)(wVal & 0xffu);
			if (dtype == 1) {
				ep0_send(g_dev_desc, sizeof(g_dev_desc), wLen);
				return;
			}
			if (dtype == 2) {
				ep0_send(g_cfg_desc, sizeof(g_cfg_desc), wLen);
				return;
			}
			if (dtype == 3) {
				if (didx == 0) { ep0_send(g_str0, sizeof(g_str0), wLen); return; }
				if (didx == 1) { ep0_send(g_str1, sizeof(g_str1), wLen); return; }
				if (didx == 2) { ep0_send(g_str2, sizeof(g_str2), wLen); return; }
				if (didx == 3) { ep0_send(g_str3, sizeof(g_str3), wLen); return; }
			}
		} else if (bReq == 5) { /* SET_ADDRESS */
			g_pending_addr = (uint8_t)(wVal & 0x7fu);
			g_set_addr_pending = true;
			ep0_send(NULL, 0, 0);
			return;
		} else if (bReq == 9) { /* SET_CONFIGURATION */
			g_configured = (wVal != 0);
			if (g_configured) {
				mtu3_config_eps();
			}
			ep0_send(NULL, 0, 0);
			return;
		} else if (bReq == 0) { /* GET_STATUS */
			static const uint8_t z[2] = { 0, 0 };
			ep0_send(z, 2, wLen);
			return;
		}
	} else if ((bmReq & 0x60u) == 0x20u) {
		/* CDC Class request */
		if (bReq == 0x20) { /* SET_LINE_CODING */
			int t;
			u3d_wr(U3D_EP0CSR, csr | EP0_DATAEND);
			for (t = 0; t < 5000 && !(u3d_rd(U3D_EP0CSR) & EP0_RXPKTRDY); t++) {
				delay(2);
			}
			if (u3d_rd(U3D_EP0CSR) & EP0_RXPKTRDY) {
				fifo_read(0, g_line_coding, 7);
				u3d_wr(U3D_EP0CSR, csr | EP0_RXPKTRDY | EP0_DATAEND);
			}
			return;
		} else if (bReq == 0x21) { /* GET_LINE_CODING */
			ep0_send(g_line_coding, sizeof(g_line_coding), wLen);
			return;
		} else if (bReq == 0x22) { /* SET_CONTROL_LINE_STATE */
			g_dtr = (wVal & 1u) != 0;
			ep0_send(NULL, 0, 0);
			return;
		}
	}

	u3d_wr(U3D_EP0CSR, csr | EP0_SENDSTALL);
}

static void
stream_ramoops_chunk(void)
{
	uint8_t buf[512];
	uint32_t wpos, avail, chunk;

	if (!g_configured || g_ramoops == NULL || g_ramoops->sig != PERSISTENT_RAM_SIG) {
		return;
	}
	if (u3d_rd(U3D_TX1CSR0) & TX_TXPKTRDY) {
		return;
	}
	wpos = g_ramoops->start;
	if (wpos >= g_ramoops_cap || g_read_pos == wpos) {
		return;
	}
	if (wpos > g_read_pos) {
		avail = wpos - g_read_pos;
	} else {
		avail = g_ramoops_cap - g_read_pos;
	}
	chunk = avail > 512u ? 512u : avail;
	for (uint32_t i = 0; i < chunk; i++) {
		buf[i] = g_ramoops->data[g_read_pos + i];
	}
	g_read_pos = (g_read_pos + chunk) % g_ramoops_cap;
	fifo_write(1, buf, chunk);
	u3d_wr(U3D_TX1CSR0, (u3d_rd(U3D_TX1CSR0) & ~TX_CLRDATATOG) | TX_TXPKTRDY);
}

static void
mtk_usb_thread(void *arg __unused, wait_result_t wr __unused)
{
	/* Match Android phy_init_soc() + phy_recover(): bit29 of phy+4, keep 0x368[25]=1, force VBUSVALID|BVALID|AVALID|IDDIG (0x2e2e), 0x320[18]=1 & [9:8]=0, 0x318[23,20]=0 & [7:4]=0xf */
	if (g_phy) {
		g_phy[0x004 / 4] |= 0x20000000u;
		g_phy[0x368 / 4] &= 0x02000000u;
		g_phy[0x36c / 4] = 0x2e2eu;
		g_phy[0x320 / 4] &= ~0x70300u; /* clear RG_USB20_BC11_SW_EN (bit 18) so D+/D- connects to UTMI */
		g_phy[0x318 / 4] = (g_phy[0x318 / 4] & ~((1u << 23) | (1u << 20))) | 0xf0u;
		__asm__ volatile("dsb sy" ::: "memory");
	}
	/* Power up MTU3 IPPC and do SSUSB IP SW reset (as in Android ssusb_ip_sw_reset) */
	ippc_wr(IPPC_PW_CTRL0, ippc_rd(IPPC_PW_CTRL0) | 1u);
	delay(100);
	ippc_wr(IPPC_PW_CTRL0, ippc_rd(IPPC_PW_CTRL0) & ~1u);
	ippc_wr(IPPC_PW_CTRL1, ippc_rd(IPPC_PW_CTRL1) & ~1u);
	ippc_wr(IPPC_PW_CTRL2, ippc_rd(IPPC_PW_CTRL2) & ~1u);
	delay_for_interval(10, NSEC_PER_MSEC);

	/* Re-enumerate cleanly as USB 2.0 HS CDC-ACM device (leaving LK's PHY/ippc50 intact) */
	u3d_wr(U3D_POWER_MANAGEMENT, u3d_rd(U3D_POWER_MANAGEMENT) & ~PM_SOFT_CONN);
	delay_for_interval(100, NSEC_PER_MSEC);
	ippc_wr(IPPC_PW_CTRL1, ippc_rd(IPPC_PW_CTRL1) & ~1u);
	ippc_wr(IPPC_PW_CTRL2, ippc_rd(IPPC_PW_CTRL2) & ~1u);
	ippc_wr(IPPC_U3_CTRL_0P, ippc_rd(IPPC_U3_CTRL_0P) | IPPC_PORT_DIS | IPPC_PORT_PDN);
	ippc_wr(IPPC_U2_CTRL_0P, ippc_rd(IPPC_U2_CTRL_0P) & ~(IPPC_PORT_DIS | IPPC_PORT_PDN | IPPC_PORT_HOST_SEL));
	u3d_wr(U3D_EPISR, u3d_rd(U3D_EPISR));
	u3d_wr(0x0008u, 0x37u); /* LV1IESR */
	u3d_wr(0x1610u, (u3d_rd(0x1610u) & ~0x3u) | 0x300u);
	u3d_wr(0x1410u, u3d_rd(0x1410u) & ~0x4u);
	u3d_wr(0x2424u, u3d_rd(0x2424u) & ~0xf0000u);
	u3d_wr(0x0400u, u3d_rd(0x0400u) | 1u);
	u3d_wr(0x153cu, 0x000624ffu);
	u3d_wr(0x0718u, 0x00160006u);
	u3d_wr(U3D_DEVICE_CONF, (u3d_rd(U3D_DEVICE_CONF) & ~(DEV_ADDR_MASK | 0x7u)) | 3u); /* DEV_SPEED = HS (3) */
	u3d_wr(U3D_EP0CSR, 64u);
	u3d_wr(U3D_COMMON_USB_INTR_EN, INTR_RESET | INTR_SUSPEND | INTR_RESUME);
	u3d_wr(0x0c84u, u3d_rd(0x0c84u) | 0x3u); /* U3D_MISC_CTRL: VBUS_FRC_EN | VBUS_ON */
	u3d_wr(0x2414u, u3d_rd(0x2414u) | 0x400u); /* U3D_USB2_TEST_MODE: FORCE_IDDIG/UTMI */
	u3d_wr(U3D_DEVICE_CONTROL, u3d_rd(U3D_DEVICE_CONTROL) | 1u); /* SESSION */
	u3d_wr(U3D_POWER_MANAGEMENT, (u3d_rd(U3D_POWER_MANAGEMENT) & ~0xffu) | PM_HS_ENABLE | PM_SOFT_CONN | PM_SUSPENDM_EN);

	delay_for_interval(50, NSEC_PER_MSEC);
	printf("mtkusb: armed pm=%#x devctl=%#x com=%#x lv1=%#x ep=%#x ep0=%#x devconf=%#x ippc[0=%#x 4=%#x 8=%#x 10=%#x 14=%#x 30=%#x 50=%#x] phy[004=%#x 318=%#x 320=%#x 368=%#x 36c=%#x]\n",
	    u3d_rd(U3D_POWER_MANAGEMENT), u3d_rd(U3D_DEVICE_CONTROL), u3d_rd(U3D_COMMON_USB_INTR),
	    u3d_rd(U3D_LV1ISR), u3d_rd(U3D_EPISR), u3d_rd(U3D_EP0CSR), u3d_rd(U3D_DEVICE_CONF),
	    ippc_rd(0x00), ippc_rd(0x04), ippc_rd(0x08), ippc_rd(0x10), ippc_rd(0x14), ippc_rd(0x30), ippc_rd(0x50),
	    g_phy ? g_phy[0x004/4] : 0, g_phy ? g_phy[0x318/4] : 0, g_phy ? g_phy[0x320/4] : 0,
	    g_phy ? g_phy[0x368/4] : 0, g_phy ? g_phy[0x36c/4] : 0);
	printf("mtkusb: MTU3 CDC-ACM live log stream active\n");

	for (;;) {
		uint32_t com = u3d_rd(U3D_COMMON_USB_INTR);
		uint32_t ep0;

		if (com) {
			u3d_wr(U3D_COMMON_USB_INTR, com);
			if (com & INTR_RESET) {
				g_configured = false;
				g_dtr = false;
				g_set_addr_pending = false;
				u3d_wr(U3D_DEVICE_CONF, (u3d_rd(U3D_DEVICE_CONF) & ~(DEV_ADDR_MASK | 0x7u)) | 3u); /* DEV_SPEED = HS (3) */
				u3d_wr(U3D_EP0CSR, 64u);
			}
		}

		ep0 = u3d_rd(U3D_EP0CSR);
		if (ep0 & EP0_SENTSTALL) {
			u3d_wr(U3D_EP0CSR, (ep0 & EP0_MPS_MASK) | EP0_SENTSTALL);
		}
		if (g_set_addr_pending && !(ep0 & EP0_TXPKTRDY)) {
			uint32_t dc = u3d_rd(U3D_DEVICE_CONF) & ~DEV_ADDR_MASK;
			u3d_wr(U3D_DEVICE_CONF, dc | ((uint32_t)g_pending_addr << DEV_ADDR_SHIFT));
			g_set_addr_pending = false;
		}
		if (ep0 & EP0_SETUPPKTRDY) {
			handle_setup();
		}

		/* Drain any incoming CDC OUT bytes */
		if (g_configured && (u3d_rd(U3D_RX1CSR0 + 0x10u) & RX_RXPKTRDY)) {
			u3d_wr(U3D_RX1CSR0 + 0x10u, u3d_rd(U3D_RX1CSR0 + 0x10u) | RX_FLUSHFIFO);
		}

		stream_ramoops_chunk();
		delay_for_interval(2, NSEC_PER_MSEC);
	}
}

void
mtk_usb_init(void)
{
	uint32_t on = 0;
	const struct hakios_board *b = hakios_board();
	thread_t th;

	if (!PE_parse_boot_argn("mtkusb", &on, sizeof(on)) || !on) {
		return;
	}
	if (!hakios_board_wants(HAKIOS_HAS_USB_MTU3, "mtkusb=1")) {
		return;
	}
	g_mtu3 = (volatile uint32_t *)ml_io_map((vm_offset_t)b->blocks.mtu3, 0x3000);
	g_ippc = (volatile uint32_t *)ml_io_map((vm_offset_t)b->blocks.mtu3_ippc, 0x100);
	g_phy = (volatile uint32_t *)ml_io_map((vm_offset_t)b->blocks.usb_phy, 0x2000);
	if (g_mtu3 == NULL || g_ippc == NULL) {
		printf("mtkusb: could not map mtu3/ippc\n");
		return;
	}
	if (b->ramoops.console != 0 && b->ramoops.console_size > sizeof(struct ramoops_hdr)) {
		g_ramoops = (volatile const struct ramoops_hdr *)ml_io_map(
		    (vm_offset_t)b->ramoops.console, (vm_size_t)b->ramoops.console_size);
		g_ramoops_cap = (uint32_t)(b->ramoops.console_size - sizeof(struct ramoops_hdr));
		g_read_pos = 0;
	}

	if (kernel_thread_start(mtk_usb_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
