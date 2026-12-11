// SPDX-License-Identifier: GPL-2.0
/*
 * steerdump: print the E1 P-Unit PCIe controllers' root port bus
 * numbers, inbound steering tables and enabled inbound iATU regions.
 * Reads only, but the steering tables are reached by the app block's
 * indirect access, which writes its row and control registers, as
 * xsl_core's xmemreg_rd() does.  Addresses and layout from
 * kmod-xsight 2.0.1 (e1_sam_ap.h, pciec_app_regs_api.h,
 * pciecx4_usp_regs_api.h, xsl_os.c).  FLAMEGRAPH round 209.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>

static const struct {
	const char *name;
	phys_addr_t base;
	int ibr;
} ctl[] = {
	{ "pu0 x16  IOB1", 0x43c00000, 64 },
	{ "pu0 x4_0 IOB0", 0x41000000, 32 },
	{ "pu0 x4_1 IOB1", 0x43400000, 32 },
	{ "pu0 x4_2 IOB1", 0x43000000, 32 },
	{ "pu1 x16  IOB4", 0x49c00000, 64 },
	{ "pu1 x4_0 IOB5", 0x4b000000, 32 },
	{ "pu1 x4_1 IOB4", 0x49400000, 32 },
	{ "pu1 x4_2 IOB4", 0x49000000, 32 },
};

#define CORE_SIZE	0x10000		/* DSP (and USP) block */
#define APP_OFF		0x100000
#define APP_SIZE	0x8000
#define IND		32256		/* indirect access general control */
#define IND_CTRL	0
#define IND_ROW		8
#define IND_STATUS	16
#define IND_DATA0	24
#define IBR0		0x8100		/* inbound region 0's CTRL_1 */
#define IBR_STRIDE	0x200

static int tbl_rd(void __iomem *app, int memsel, int row, u64 *v)
{
	u64 st;
	int n = 0;

	iowrite64(row & 0xffff, app + IND + IND_ROW);
	iowrite64(1 | (0 << 4) | ((memsel & 0xff) << 8), app + IND + IND_CTRL);
	while ((st = ioread64(app + IND + IND_STATUS)) & 1) {
		if (++n > 10000)
			return -ETIMEDOUT;
		udelay(1);
	}
	if (st & 2)
		return -EIO;
	*v = ioread64(app + IND + IND_DATA0);
	return 0;
}

#define F(v, off, w) ((unsigned int)(((v) >> (off)) & ((1ULL << (w)) - 1)))

static void tbl_dump(const char *c, void __iomem *app, int memsel)
{
	int row, err;
	u64 v;

	for (row = 0; row < 16; row++) {
		err = tbl_rd(app, memsel, row, &v);
		if (err) {
			pr_info("steerdump %s %s[%d]: error %d\n", c,
				memsel ? "wr" : "rd", row, err);
			return;
		}
		if (!v && row > 1)
			continue;
		pr_info("steerdump %s %s[%2d] %016llx ismrb %u p2p %u dest %#x rid %u/%#x stash %u/%#x addr %u/%#x cache %u/%#x snoop %u/%#x domain %#x\n",
			c, memsel ? "wr" : "rd", row, v,
			F(v, 0, 1), F(v, 1, 1), F(v, 2, 8),
			F(v, 10, 1), F(v, 11, 8), F(v, 19, 1), F(v, 20, 12),
			F(v, 32, 1), F(v, 33, 4), F(v, 37, 1), F(v, 38, 4),
			F(v, 42, 1), F(v, 43, 4), F(v, 47, 2));
	}
	pr_info("steerdump %s %s: rows 2-15 not shown are 0\n", c,
		memsel ? "wr" : "rd");
}

static int __init steerdump_init(void)
{
	int i, r;

	for (i = 0; i < ARRAY_SIZE(ctl); i++) {
		const char *c = ctl[i].name;
		void __iomem *core, *app;
		u32 id, bus;

		core = ioremap(ctl[i].base, CORE_SIZE);
		app = ioremap(ctl[i].base + APP_OFF, APP_SIZE);
		if (!core || !app) {
			pr_info("steerdump %s: ioremap failed\n", c);
			goto next;
		}
		id = ioread32(core + 0x00);
		bus = ioread32(core + 0x18);
		pr_info("steerdump %s at %pa: id %08x class %08x bus pri %02x sec %02x sub %02x\n",
			c, &ctl[i].base, id, ioread32(core + 0x08),
			bus & 0xff, (bus >> 8) & 0xff, (bus >> 16) & 0xff);
		tbl_dump(c, app, 0);
		tbl_dump(c, app, 1);
		for (r = 0; r < ctl[i].ibr; r++) {
			void __iomem *b = core + IBR0 + r * IBR_STRIDE;
			u32 c2 = ioread32(b + 0x04);

			if (!(c2 & BIT(31)))
				continue;
			pr_info("steerdump %s ibr[%d] ctrl1 %08x ctrl2 %08x base %08x%08x limit %08x target %08x%08x\n",
				c, r, ioread32(b + 0x00), c2,
				ioread32(b + 0x0c), ioread32(b + 0x08),
				ioread32(b + 0x10), ioread32(b + 0x18),
				ioread32(b + 0x14));
		}
		pr_info("steerdump %s: inbound regions not shown are disabled\n", c);
next:
		if (app)
			iounmap(app);
		if (core)
			iounmap(core);
	}
	return 0;
}

static void __exit steerdump_exit(void)
{
}

module_init(steerdump_init);
module_exit(steerdump_exit);
MODULE_DESCRIPTION("Print the E1 PCIe controllers' inbound steering tables");
MODULE_LICENSE("GPL");
