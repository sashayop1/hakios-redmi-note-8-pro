/*
 * Read-only MediaTek UFSHCI (0x11270000) block device for the "xnusys" partition
 * on 4096-byte UFS LUN 2 (begonia / MT6785). Boot-arg ufs_root=1 selects it.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern addr64_t kvtophys(vm_offset_t addr);
extern void CleanPoC_DcacheRegion(vm_offset_t addr, unsigned length);
extern void FlushPoC_DcacheRegion(vm_offset_t addr, unsigned length);

#define UFS_PHYS        0x11270000ULL
#define UFS_LUN         2u          /* sdc on begonia */
#define UFS_BLK         4096u
#define UFS_MAX_BLOCKS  64u         /* 256 KB per READ(10) */

#define REG_IS          0x20
#define REG_IE          0x24
#define REG_HCS         0x30
#define REG_HCE         0x34
#define REG_AHIT        0x18
#define REG_UTRLBA      0x50
#define REG_UTRLBAU     0x54
#define REG_UTRLDBR     0x58
#define REG_UTRLRSR     0x60
#define REG_UTMRLBA     0x70
#define REG_UTMRLBAU    0x74
#define REG_UTMRLRSR    0x80
#define REG_UICCMD      0x90
#define REG_UICCMDARG1  0x94
#define REG_UICCMDARG2  0x98
#define REG_UICCMDARG3  0x9c

static vm_offset_t ufs;
static uint32_t *utrd;
static uint8_t  *ucd;
static uint8_t  *utmrl;
static uint8_t  *dma_buf;
static uint64_t ufs_lba, ufs_blocks;
static int ufs_bmajor = -1, ufs_cmajor = -1;
static uint64_t ufs_reads, ufs_read_blocks, ufs_errors;
static LCK_GRP_DECLARE(ufs_lck_grp, "hakios-ufs");
static LCK_MTX_DECLARE(ufs_lock, &ufs_lck_grp);

static inline uint32_t rd(uint32_t reg) { return *(volatile uint32_t *)(ufs + reg); }
static inline void wr(uint32_t reg, uint32_t val) { *(volatile uint32_t *)(ufs + reg) = val; }

static inline uint64_t
ufs_smc(uint64_t fid, uint64_t a1, uint64_t a2)
{
	register uint64_t x0 __asm__("x0") = fid;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = 0;
	__asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "x4", "x5", "x6", "x7", "memory");
	return x0;
}

static bool
ufs_hw_init(void)
{
	utrd = kalloc_data(4096, Z_WAITOK | Z_ZERO);
	ucd = kalloc_data(4096, Z_WAITOK | Z_ZERO);
	utmrl = kalloc_data(4096, Z_WAITOK | Z_ZERO);
	dma_buf = kalloc_data(UFS_MAX_BLOCKS * UFS_BLK, Z_WAITOK | Z_ZERO);
	if (!utrd || !ucd || !utmrl || !dma_buf) {
		printf("ufs: out of memory\n");
		return false;
	}

	wr(REG_HCE, 0);
	for (uint32_t i = 0; i < 100000 && rd(REG_HCE); i++) {}
	wr(REG_HCE, 1);
	for (uint32_t i = 0; i < 100000 && !(rd(REG_HCE) & 1u); i++) {}

	(void)ufs_smc(0xc2000270ULL, 4, 0);

	wr(REG_IS, rd(REG_IS));
	wr(REG_UICCMDARG1, 0);
	wr(REG_UICCMDARG2, 0);
	wr(REG_UICCMDARG3, 0);
	wr(REG_UICCMD, 0x16u); /* DME_LINKSTARTUP */
	for (uint32_t i = 0; i < 500000 && !(rd(REG_IS) & (1u << 10)); i++) {}
	wr(REG_IS, rd(REG_IS));
	if (!(rd(REG_HCS) & 1u)) {
		printf("ufs: link startup failed HCS=%#x\n", rd(REG_HCS));
		return false;
	}
	wr(REG_AHIT, 0);
	wr(REG_IE, 0xffffffffu);

	/* Switch UniPro link to HS-G3 (FAST_MODE, rate B) just like Linux begonia */
	static const uint32_t dme[][2] = {
		{ 0x15600000u, 1 }, /* PA_ActiveTxDataLanes */
		{ 0x15800000u, 1 }, /* PA_ActiveRxDataLanes */
		{ 0x15680000u, 3 }, /* PA_TxGear = HS-G3 */
		{ 0x15830000u, 3 }, /* PA_RxGear = HS-G3 */
		{ 0x15690000u, 1 }, /* PA_TxTermination */
		{ 0x15840000u, 1 }, /* PA_RxTermination */
		{ 0x156a0000u, 2 }, /* PA_HSSeries = Rate B */
		{ 0x15710000u, 0x11u }, /* PA_PWRMode = FAST_MODE TX+RX */
	};
	for (unsigned k = 0; k < sizeof(dme) / sizeof(dme[0]); k++) {
		wr(REG_IS, rd(REG_IS));
		wr(REG_UICCMDARG1, dme[k][0]);
		wr(REG_UICCMDARG2, 0);
		wr(REG_UICCMDARG3, dme[k][1]);
		wr(REG_UICCMD, 0x02u); /* DME_SET */
		for (uint32_t i = 0; i < 200000 && !(rd(REG_IS) & (1u << 10)); i++) {}
	}
	for (uint32_t i = 0; i < 200000 && !(rd(REG_IS) & (1u << 4)); i++) {}
	wr(REG_IS, rd(REG_IS));
	printf("ufs: pwr change HCS=%#x\n", rd(REG_HCS));

	addr64_t utm_pa = kvtophys((vm_offset_t)utmrl);
	addr64_t utr_pa = kvtophys((vm_offset_t)utrd);
	wr(REG_UTMRLBA, (uint32_t)utm_pa);
	wr(REG_UTMRLBAU, (uint32_t)(utm_pa >> 32));
	wr(REG_UTMRLRSR, 1);

	wr(REG_UTRLBA, (uint32_t)utr_pa);
	wr(REG_UTRLBAU, (uint32_t)(utr_pa >> 32));
	wr(REG_UTRLRSR, 1);
	for (uint32_t i = 0; i < 100000 && !(rd(REG_UTRLRSR) & 1u); i++) {}
	printf("ufs: link up HCS=%#x UTRLBA=%#llx\n", rd(REG_HCS), (unsigned long long)utr_pa);
	return true;
}

static bool
ufs_do_read(uint64_t lba, uint32_t count, void *dst)
{
	if (count == 0 || count > UFS_MAX_BLOCKS) {
		return false;
	}
	uint32_t bytes = count * UFS_BLK;
	memset(utrd, 0, 32);
	memset(ucd, 0, 0x400 + count * 16);

	addr64_t ucd_pa = kvtophys((vm_offset_t)ucd);
	utrd[0] = 0x15000000u; /* CT=1, DD=Device->Sys, I=1 */
	utrd[2] = 0x0fu;
	utrd[4] = (uint32_t)ucd_pa;
	utrd[5] = (uint32_t)(ucd_pa >> 32);
	utrd[6] = 0x00800080u;
	utrd[7] = (count << 16) | 0x0100u; /* PRDTL=count, PRDTO=0x100 DW (0x400) */
	/* Wait: in LK_S8 DW7 was 0x01000001 -> PRDTO=0x100 in high 16, PRDTL=1 in low 16! */
	utrd[7] = (0x0100u << 16) | count;

	ucd[0] = 0x01;
	ucd[1] = 0x40; /* READ */
	ucd[2] = UFS_LUN;
	ucd[3] = 0;
	ucd[12] = (uint8_t)(bytes >> 24);
	ucd[13] = (uint8_t)(bytes >> 16);
	ucd[14] = (uint8_t)(bytes >> 8);
	ucd[15] = (uint8_t)bytes;
	ucd[16] = 0x28; /* READ(10) */
	ucd[18] = (uint8_t)(lba >> 24);
	ucd[19] = (uint8_t)(lba >> 16);
	ucd[20] = (uint8_t)(lba >> 8);
	ucd[21] = (uint8_t)lba;
	ucd[23] = (uint8_t)(count >> 8);
	ucd[24] = (uint8_t)count;

	uint32_t *prdt = (uint32_t *)(ucd + 0x400);
	for (uint32_t i = 0; i < count; i++) {
		addr64_t pa = kvtophys((vm_offset_t)(dma_buf + i * UFS_BLK));
		prdt[i * 4 + 0] = (uint32_t)pa;
		prdt[i * 4 + 1] = (uint32_t)(pa >> 32);
		prdt[i * 4 + 2] = 0;
		prdt[i * 4 + 3] = UFS_BLK - 1u;
	}

	CleanPoC_DcacheRegion((vm_offset_t)utrd, 64);
	CleanPoC_DcacheRegion((vm_offset_t)ucd, 0x400 + count * 16);
	FlushPoC_DcacheRegion((vm_offset_t)dma_buf, bytes);
	__asm__ volatile("dsb sy" ::: "memory");

	wr(REG_IS, rd(REG_IS));
	wr(REG_UTRLDBR, 1u);
	for (uint32_t i = 0; i < 5000000u && (rd(REG_UTRLDBR) & 1u); i++) {}
	__asm__ volatile("dsb sy" ::: "memory");

	FlushPoC_DcacheRegion((vm_offset_t)utrd, 32);
	FlushPoC_DcacheRegion((vm_offset_t)ucd + 0x200, 64);
	FlushPoC_DcacheRegion((vm_offset_t)dma_buf, bytes);

	if ((rd(REG_UTRLDBR) & 1u) || (utrd[2] & 0xffu) != 0 || ucd[0x27] != 0) {
		ufs_errors++;
		return false;
	}
	memcpy(dst, dma_buf, bytes);
	return true;
}

static bool
find_partition(void)
{
	uint8_t *blk = kalloc_data(UFS_BLK, Z_WAITOK);
	if (!blk) return false;
	if (!ufs_do_read(1, 1, blk) || memcmp(blk, "EFI PART", 8) != 0) {
		printf("ufs: no GPT at LBA 1\n");
		kfree_data(blk, UFS_BLK);
		return false;
	}
	uint32_t nent = *(uint32_t *)(blk + 80);
	uint32_t esz  = *(uint32_t *)(blk + 84);
	uint64_t ent_lba = *(uint64_t *)(blk + 72);
	if (esz == 0 || nent == 0) {
		kfree_data(blk, UFS_BLK);
		return false;
	}
	uint32_t per_blk = UFS_BLK / esz;
	uint32_t ent_blks = (nent + per_blk - 1) / per_blk;
	for (uint32_t b = 0; b < ent_blks; b++) {
		if (!ufs_do_read(ent_lba + b, 1, blk)) break;
		for (uint32_t i = 0; i < per_blk; i++) {
			uint8_t *e = blk + i * esz;
			char name[37];
			int k;
			for (k = 0; k < 36; k++) {
				uint16_t ch = e[56 + k * 2] | ((uint16_t)e[56 + k * 2 + 1] << 8);
				if (ch == 0) break;
				name[k] = ch < 128 ? (char)ch : '?';
			}
			name[k] = 0;
			if (strcmp(name, "xnusys") == 0) {
				uint64_t first = *(uint64_t *)(e + 32);
				uint64_t last  = *(uint64_t *)(e + 40);
				ufs_lba = first;
				ufs_blocks = last - first + 1;
				printf("ufs: xnusys at LBA %llu..%llu (%llu MB)\n",
				    (unsigned long long)first, (unsigned long long)last,
				    (unsigned long long)(ufs_blocks * UFS_BLK >> 20));
				kfree_data(blk, UFS_BLK);
				return true;
			}
		}
	}
	printf("ufs: xnusys partition not found\n");
	kfree_data(blk, UFS_BLK);
	return false;
}

static int ufs_open(__unused dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	return (flags & FWRITE) ? EROFS : 0;
}
static int ufs_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p) { return 0; }

static void
ufs_strategy(buf_t bp)
{
	uint64_t block = (uint64_t)buf_blkno(bp);
	uint32_t count = buf_count(bp), done = 0;
	uint8_t *data = (uint8_t *)buf_dataptr(bp);
	int error = 0;

	if (!(buf_flags(bp) & B_READ)) { error = EROFS; goto out; }
	if (block >= ufs_blocks) {
		buf_setresid(bp, count);
		error = block == ufs_blocks ? 0 : EINVAL;
		goto out;
	}
	if (count > (ufs_blocks - block) * UFS_BLK)
		count = (uint32_t)((ufs_blocks - block) * UFS_BLK);

	lck_mtx_lock(&ufs_lock);
	while (done < count && error == 0) {
		uint32_t blks = (count - done) / UFS_BLK;
		if (blks == 0) {
			uint8_t tmp[UFS_BLK];
			uint32_t n = count - done;
			if (!ufs_do_read(ufs_lba + block + done / UFS_BLK, 1, tmp)) { error = EIO; break; }
			memcpy(data + done, tmp, n);
			done += n;
			continue;
		}
		if (blks > UFS_MAX_BLOCKS) blks = UFS_MAX_BLOCKS;
		if (!ufs_do_read(ufs_lba + block + done / UFS_BLK, blks, data + done)) { error = EIO; break; }
		ufs_reads++;
		ufs_read_blocks += blks;
		done += blks * UFS_BLK;
	}
	lck_mtx_unlock(&ufs_lock);
	buf_setresid(bp, buf_count(bp) - done);
out:
	if (error) buf_seterror(bp, error);
	buf_biodone(bp);
}

static int
ufs_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	switch (cmd) {
	case DKIOCGETBLOCKSIZE: *(uint32_t *)data = UFS_BLK; return 0;
	case DKIOCSETBLOCKSIZE: return *(uint32_t *)data == UFS_BLK ? 0 : EINVAL;
	case DKIOCGETBLOCKCOUNT: *(uint64_t *)data = ufs_blocks; return 0;
	case DKIOCISWRITABLE: *(uint32_t *)data = 0; return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD: *(uint64_t *)data = UFS_MAX_BLOCKS; return 0;
	default: return ENOTTY;
	}
}

static int ufs_size(__unused dev_t dev) { return UFS_BLK; }
static int ufs_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(ufs_strategy, NULL, dev, B_READ, (u_int (*)(buf_t))ufs_size, uio, UFS_BLK);
}

static const struct bdevsw ufs_bdevsw = {
	.d_open = ufs_open, .d_close = ufs_close, .d_strategy = ufs_strategy,
	.d_ioctl = ufs_ioctl, .d_dump = eno_dump, .d_psize = ufs_size, .d_type = D_DISK,
};
static const struct cdevsw ufs_cdevsw = {
	.d_open = ufs_open, .d_close = ufs_close, .d_read = ufs_read, .d_write = eno_rdwrt,
	.d_ioctl = ufs_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_ttys = NULL,
	.d_select = eno_select, .d_mmap = eno_mmap, .d_strategy = eno_strat,
	.d_reserved_1 = eno_getc, .d_reserved_2 = eno_putc, .d_type = D_DISK,
};

int
mtk_ufs_root(dev_t *root)
{
	if (ufs_bmajor >= 0) {
		*root = makedev(ufs_bmajor, 0);
		return 0;
	}
	ufs = ml_io_map(UFS_PHYS, 0x2400);
	if (!ufs_hw_init() || !find_partition()) {
		return ENXIO;
	}
	ufs_bmajor = bdevsw_add(-1, &ufs_bdevsw);
	if (ufs_bmajor < 0 || (ufs_cmajor = cdevsw_add_with_bdev(-1, &ufs_cdevsw, ufs_bmajor)) < 0) {
		return ENXIO;
	}
	*root = makedev(ufs_bmajor, 0);
	return 0;
}

void
mtk_ufs_devfs(void)
{
	if (ufs_bmajor < 0 || ufs_cmajor < 0) return;
	devfs_make_node(makedev(ufs_bmajor, 0), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "emmc0");
	devfs_make_node(makedev(ufs_cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "remmc0");
}
