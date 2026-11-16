// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright 2019 IBM Corp.
 * Eddie James <eajames@linux.ibm.com>
 */

#include <common.h>
#include <clk.h>
#include <reset.h>
#include <dm.h>
#include <dm/device_compat.h>
#include <malloc.h>
#include <mmc.h>
#include <sdhci.h>
#include <linux/err.h>
#include <linux/delay.h>
#include <dm/lists.h>
#include <power/regulator.h>

#define ASPEED_SDC_PHASE		0xf4
#define   ASPEED_SDC_S1_PHASE_IN	GENMASK(25, 21)
#define   ASPEED_SDC_S1_PHASE_IN_SHIFT	21
#define   ASPEED_SDC_S0_PHASE_IN	GENMASK(20, 16)
#define   ASPEED_SDC_S0_PHASE_IN_SHIFT	16
#define   ASPEED_SDC_S0_PHASE_OUT_SHIFT 3
#define   ASPEED_SDC_S1_PHASE_OUT	GENMASK(15, 11)
#define   ASPEED_SDC_S1_PHASE_OUT_SHIFT 11
#define   ASPEED_SDC_S1_PHASE_IN_EN	BIT(10)
#define   ASPEED_SDC_S1_PHASE_OUT_EN	GENMASK(9, 8)
#define   ASPEED_SDC_S0_PHASE_OUT	GENMASK(7, 3)
#define   ASPEED_SDC_S0_PHASE_IN_EN	BIT(2)
#define   ASPEED_SDC_S0_PHASE_OUT_EN	GENMASK(1, 0)
#define   ASPEED_SDC_PHASE_MAX		31
/* each phase field: bits [3:0] tap, bit [4] ASPEED_SDHCI_TAP_PARAM_INVERT_CLK */
#define   ASPEED_SDC_PHASE_FIELD	GENMASK(4, 0)

/* slot N registers sit at sdc + ASPEED_SDC_SLOT_SIZE * (N + 1) */
#define ASPEED_SDC_SLOT_SIZE		0x100

#define ASPEED_SDHCI_TAP_PARAM_INVERT_CLK	BIT(4)
#define ASPEED_SDHCI_NR_TAPS		15
#define ASPEED_SDHCI_MAX_SWEEPS		10
/*
 * 15 taps span half a clock period at 200 MHz (~167 ps/tap), so only at
 * this clock do the rising- and falling-edge tap ranges join into one
 * continuous phase circle.
 */
#define ASPEED_SDHCI_TAP_HALF_CYCLE_HZ	200000000

/* per-slot fields of the shared ASPEED_SDC_PHASE register */
struct aspeed_sdc_phase_field {
	u32 in_shift;
	u32 out_shift;
	u32 enable;
};

#ifdef MMC_SUPPORTS_TUNING
static const struct aspeed_sdc_phase_field aspeed_sdc_phase_fields[] = {
	{
		.in_shift = ASPEED_SDC_S0_PHASE_IN_SHIFT,
		.out_shift = ASPEED_SDC_S0_PHASE_OUT_SHIFT,
		.enable = ASPEED_SDC_S0_PHASE_IN_EN | ASPEED_SDC_S0_PHASE_OUT_EN,
	},
	{
		.in_shift = ASPEED_SDC_S1_PHASE_IN_SHIFT,
		.out_shift = ASPEED_SDC_S1_PHASE_OUT_SHIFT,
		.enable = ASPEED_SDC_S1_PHASE_IN_EN | ASPEED_SDC_S1_PHASE_OUT_EN,
	},
};
#endif

struct aspeed_sdhci_plat {
	struct mmc_config cfg;
	struct mmc mmc;
	/* parent SD controller, holds ASPEED_SDC_PHASE; NULL = no phase tuning */
	void __iomem *sdc_regs;
	const struct aspeed_sdc_phase_field *phase;
};

#ifdef MMC_SUPPORTS_TUNING
/*
 * aspeed_sdhci_find_center_tap - find the midpoint of the widest passing window
 * @pass:  boolean array [0..total-1], true = tuning passed at this position
 * @total: number of phase positions (ASPEED_SDHCI_NR_TAPS * 2 = 30)
 * @wrap:  the tap ranges form a continuous circle (clock at
 *         ASPEED_SDHCI_TAP_HALF_CYCLE_HZ)
 *
 * Phase space layout:
 *   pos [0..14]  - rising  edge, tap delay 0..14
 *   pos [15..29] - falling edge, tap delay 0..14
 *
 * With @wrap, 15 taps are exactly half a cycle, so rising tap 14 -> falling
 * tap 0 and falling tap 14 -> rising tap 0 are neighbours and the array is
 * scanned as a circle. Otherwise the 15 taps cover less than half a cycle,
 * the two edge ranges are not contiguous and each one is scored on its own.
 *
 * The caller guarantees that some, but not all, positions passed.
 *
 * Returns a 5-bit phase_bits value:
 *   bits [3:0] = tap index
 *   bit  [4]   = ASPEED_SDHCI_TAP_PARAM_INVERT_CLK (set for falling edge)
 */
static u32 aspeed_sdhci_find_center_tap(const bool *pass, int total, bool wrap)
{
	int pos, cur_start = -1, cur_len = 0, best_start = 0, best_len = 0;
	int center_pos, end = wrap ? total * 2 : total;

	/*
	 * With @wrap, double-scan the circular buffer: the second pass detects
	 * windows that straddle the index-0 wrap-around boundary.
	 */
	for (pos = 0; pos < end; pos++) {
		/* without @wrap, a window never runs across an edge boundary */
		if (!wrap && !(pos % ASPEED_SDHCI_NR_TAPS)) {
			cur_start = -1;
			cur_len = 0;
		}

		if (pass[pos % total]) {
			if (cur_start < 0)
				cur_start = pos;
			cur_len++;
			if (cur_len > best_len) {
				best_len = cur_len;
				best_start = cur_start;
			}
		} else {
			cur_start = -1;
			cur_len = 0;
		}
	}

	center_pos = (best_start + best_len / 2) % total;

	if (center_pos < ASPEED_SDHCI_NR_TAPS)
		return (u32)center_pos;

	return (u32)(center_pos - ASPEED_SDHCI_NR_TAPS) |
	       ASPEED_SDHCI_TAP_PARAM_INVERT_CLK;
}

/*
 * aspeed_sdhci_sweep_phase - tune one phase field of ASPEED_SDC_PHASE
 * @base:  register value to sweep from; only the field at @shift changes,
 *         so the other direction and the other slot are kept
 * @shift: shift of the 5-bit phase field being tuned
 * @val:   returns the register value programmed at the end
 *
 * Sweep all 30 positions. A sweep where every position passes has not
 * found the edges of the window (a marginal phase can pass once), so it
 * is repeated, up to ASPEED_SDHCI_MAX_SWEEPS times; the first sweep with
 * a failing position is used.
 *
 * Returns 0 with the window center programmed, or -EIO if no position
 * passed. If every position passed in every sweep there is no window to
 * center on, so the field keeps its value from @base (the DT
 * "timing-phase" or an earlier tuning).
 */
static int aspeed_sdhci_sweep_phase(struct mmc *mmc, u8 opcode,
				    void __iomem *phase_reg, u32 base,
				    u32 shift, const char *name, u32 *val)
{
	const int total = ASPEED_SDHCI_NR_TAPS * 2;
	bool pass[ASPEED_SDHCI_NR_TAPS * 2];
	u32 cleared, phase_bits;
	int pos, pass_count = 0, sweep;
	bool wrap;

	cleared = base & ~(ASPEED_SDC_PHASE_FIELD << shift);

	for (sweep = 0; sweep < ASPEED_SDHCI_MAX_SWEEPS; sweep++) {
		pass_count = 0;
		for (pos = 0; pos < total; pos++) {
			phase_bits = (pos < ASPEED_SDHCI_NR_TAPS)
				? (u32)pos
				: (u32)(pos - ASPEED_SDHCI_NR_TAPS) |
				  ASPEED_SDHCI_TAP_PARAM_INVERT_CLK;

			writel(cleared | (phase_bits << shift), phase_reg);

			pass[pos] = !mmc_send_tuning(mmc, opcode, NULL);
			if (pass[pos])
				pass_count++;

			dev_dbg(mmc->dev, "%s pos=%2d (%s tap%2u) %s\n", name, pos,
				pos < ASPEED_SDHCI_NR_TAPS ? "rise" : "fall",
				pos % ASPEED_SDHCI_NR_TAPS,
				pass[pos] ? "pass" : "fail");
		}

		dev_dbg(mmc->dev, "%s phase: sweep %d, %d/%d passed\n",
			name, sweep, pass_count, total);

		if (pass_count < total)
			break;
	}

	if (!pass_count) {
		dev_err(mmc->dev, "%s phase: no position passed tuning\n", name);
		return -EIO;
	}

	if (pass_count == total) {
		dev_warn(mmc->dev,
			 "%s phase: all positions passed in %d sweeps, keeping current phase\n",
			 name, ASPEED_SDHCI_MAX_SWEEPS);
		*val = base;
	} else {
		wrap = mmc->clock >= ASPEED_SDHCI_TAP_HALF_CYCLE_HZ;
		phase_bits = aspeed_sdhci_find_center_tap(pass, total, wrap);
		*val = cleared | (phase_bits << shift);
		dev_dbg(mmc->dev, "%s center: phase_bits=0x%02x wrap=%d\n",
			name, phase_bits, wrap);
	}

	writel(*val, phase_reg);
	dev_dbg(mmc->dev, "%s result: reg=0x%08x\n", name, *val);

	return 0;
}

static int aspeed_execute_tuning(struct mmc *mmc, u8 opcode)
{
	struct aspeed_sdhci_plat *plat = dev_get_plat(mmc->dev);
	const struct aspeed_sdc_phase_field *f = plat->phase;
	void __iomem *phase_reg;
	u32 orig, val;
	int ret;

	/* no phase register: run with the current phase */
	if (!plat->sdc_regs)
		return mmc_send_tuning(mmc, opcode, NULL);

	phase_reg = plat->sdc_regs + ASPEED_SDC_PHASE;
	orig = readl(phase_reg);

	/*
	 * Step 1: input phase. Start with the output phase on the falling
	 * edge (tap 0), as the kernel's aspeed_sdhci_voltage_switch() leaves
	 * it on the switch to 1.8V signaling: with the output on the rising
	 * edge, the input sweep can fail at every position.
	 */
	val = (orig & ~(ASPEED_SDC_PHASE_FIELD << f->out_shift)) |
	      (ASPEED_SDHCI_TAP_PARAM_INVERT_CLK << f->out_shift) | f->enable;
	ret = aspeed_sdhci_sweep_phase(mmc, opcode, phase_reg, val,
				       f->in_shift, "in ", &val);
	if (ret)
		goto restore;

	/* Step 2: output phase, with the tuned input phase */
	ret = aspeed_sdhci_sweep_phase(mmc, opcode, phase_reg, val,
				       f->out_shift, "out", &val);
	if (ret)
		goto restore;

	return mmc_send_tuning(mmc, opcode, NULL);

restore:
	/* leave the phase as it was for the fallback to a slower mode */
	writel(orig, phase_reg);
	return ret;
}

#ifdef MMC_SUPPORTS_TUNING
/*
 * ASPEED_SDC_PHASE lives in the parent SD controller and holds the phase
 * fields of all its slots. If it cannot be found, only phase tuning is
 * disabled; the slot still probes.
 */
static void aspeed_sdhci_get_phase_reg(struct udevice *dev,
				       struct aspeed_sdhci_plat *plat,
				       void __iomem *slot_regs)
{
	void __iomem *sdc_regs = dev_read_addr_ptr(dev_get_parent(dev));
	uintptr_t offset;
	unsigned long slot;

	plat->sdc_regs = NULL;

	if (!sdc_regs || !slot_regs || slot_regs <= sdc_regs)
		goto none;

	offset = (uintptr_t)slot_regs - (uintptr_t)sdc_regs;
	slot = offset / ASPEED_SDC_SLOT_SIZE - 1;
	if (offset % ASPEED_SDC_SLOT_SIZE ||
	    slot >= ARRAY_SIZE(aspeed_sdc_phase_fields))
		goto none;

	plat->sdc_regs = sdc_regs;
	plat->phase = &aspeed_sdc_phase_fields[slot];
	return;

none:
	dev_warn(dev, "SD controller phase register not found, phase tuning disabled\n");
}
#endif

static int aspeed_set_ios_post(struct sdhci_host *host)
{
	struct mmc *mmc = host->mmc;
	u32 reg;
	u32 drv;

	drv = dev_read_u32_default(mmc->dev, "sdhci-drive-type", 0);

	reg = sdhci_readw(host, SDHCI_HOST_CONTROL2);
	reg &= ~SDHCI_CTRL_DRV_TYPE_MASK;

	switch (mmc->selected_mode) {
	case MMC_LEGACY:
	case SD_HS:
	case UHS_SDR50:
	case UHS_DDR50:
	case UHS_SDR104:
		reg |= ((drv & 0x3) << 4);
		break;
	default:
		break;
	}

	sdhci_writew(host, reg, SDHCI_HOST_CONTROL2);

	return 0;
}

static struct sdhci_ops aspeed_sdhci_ops = {
	.set_control_reg = sdhci_set_control_reg,
	.set_ios_post = aspeed_set_ios_post,
	.platform_execute_tuning = aspeed_execute_tuning,
};
#endif

static int aspeed_sdhci_probe(struct udevice *dev)
{
	struct mmc_uclass_priv *upriv = dev_get_uclass_priv(dev);
	struct aspeed_sdhci_plat *plat = dev_get_plat(dev);
	struct sdhci_host *host = dev_get_priv(dev);
	u32 max_clk;
	u32 max_freq;
	struct clk clk;
	int ret;

	max_freq = dev_read_u32_default(dev, "max-frequency", 4);

	ret = clk_get_by_index(dev, 0, &clk);
	if (ret) {
		dev_err(dev, "clock get failed\n");
		return ret;
	}

	ret = clk_enable(&clk);
	if (ret) {
		dev_err(dev, "clock enable failed");
		goto free;
	}

	host->name = dev->name;
	host->ioaddr = dev_read_addr_ptr(dev);
#ifdef MMC_SUPPORTS_TUNING
	aspeed_sdhci_get_phase_reg(dev, plat, host->ioaddr);
#endif

	max_clk = clk_get_rate(&clk);
	if (IS_ERR_VALUE(max_clk)) {
		ret = max_clk;
		dev_err(dev, "clock rate get failed\n");
		goto err;
	}

#ifdef MMC_SUPPORTS_TUNING
	host->ops = &aspeed_sdhci_ops;
#endif
	host->max_clk = max_clk;
	host->mmc = &plat->mmc;
	host->mmc->dev = dev;
	host->mmc->priv = host;
	upriv->mmc = host->mmc;

	host->bus_width = dev_read_u32_default(dev, "bus-width", 4);

	if (host->bus_width == 8)
		host->host_caps |= MMC_MODE_8BIT;

	ret = sdhci_setup_cfg(&plat->cfg, host, max_freq, 400000);
	if (ret)
		goto err;

	ret = sdhci_probe(dev);
	if (ret)
		goto err;

	return 0;

err:
	clk_disable(&clk);
free:
	clk_free(&clk);
	return ret;
}

static int aspeed_sdhci_bind(struct udevice *dev)
{
	struct aspeed_sdhci_plat *plat = dev_get_plat(dev);

	return sdhci_bind(dev, &plat->mmc, &plat->cfg);
}

static const struct udevice_id aspeed_sdhci_ids[] = {
	{ .compatible = "aspeed,ast2400-sdhci" },
	{ .compatible = "aspeed,ast2500-sdhci" },
	{ .compatible = "aspeed,ast2600-sdhci" },
	{ .compatible = "aspeed,ast2700-sdhci" },
	{ }
};

U_BOOT_DRIVER(aspeed_sdhci_drv) = {
	.name		= "aspeed_sdhci",
	.id		= UCLASS_MMC,
	.of_match	= aspeed_sdhci_ids,
	.ops		= &sdhci_ops,
	.bind		= aspeed_sdhci_bind,
	.probe		= aspeed_sdhci_probe,
	.priv_auto	= sizeof(struct sdhci_host),
	.plat_auto	= sizeof(struct aspeed_sdhci_plat),
};

#define TIMING_PHASE_OFFSET 0xf4
#define SDHCI140_SLOT_0_MIRROR_OFFSET 0x10
#define SDHCI240_SLOT_0_MIRROR_OFFSET 0x20
#define SDHCI140_SLOT_0_CAP_REG_1_OFFSET 0x140
#define SDHCI240_SLOT_0_CAP_REG_1_OFFSET 0x240

static int aspeed_sdc_probe(struct udevice *dev)
{
	struct reset_ctl rst_ctl;
	void *sdhci_ctrl_base;
	struct clk clk;
	u32 timing_phase;
	u32 reg_val;
	int ret;

	ret = clk_get_by_index(dev, 0, &clk);
	if (ret) {
		dev_err(dev, "clock get failed\n");
		return ret;
	}

	ret = clk_enable(&clk);
	if (ret) {
		dev_err(dev, "clock enable failed");
		goto free;
	}

	ret = reset_get_by_index(dev, 0, &rst_ctl);
	if (!ret) {
		reset_assert(&rst_ctl);
		udelay(2);
		reset_deassert(&rst_ctl);
	}

	sdhci_ctrl_base = dev_read_addr_ptr(dev);
	if (!sdhci_ctrl_base)
		return -EINVAL;

	timing_phase = dev_read_u32_default(dev, "timing-phase", 0);
	writel(timing_phase, sdhci_ctrl_base + TIMING_PHASE_OFFSET);

	if (dev_read_bool(dev, "sdhci_hs200")) {
		reg_val = readl(sdhci_ctrl_base + SDHCI140_SLOT_0_CAP_REG_1_OFFSET);
		/* support 1.8V */
		reg_val |= BIT(26);
		writel(reg_val, sdhci_ctrl_base + SDHCI140_SLOT_0_MIRROR_OFFSET);
		reg_val = readl(sdhci_ctrl_base + SDHCI240_SLOT_0_CAP_REG_1_OFFSET);
		/* support 1.8V */
		reg_val |= BIT(26);
		writel(reg_val, sdhci_ctrl_base + SDHCI240_SLOT_0_MIRROR_OFFSET);
	}

	return 0;

free:
	clk_free(&clk);

	return ret;
}

static const struct udevice_id aspeed_sdc_ids[] = {
	{ .compatible = "aspeed,ast2400-sd-controller" },
	{ .compatible = "aspeed,ast2500-sd-controller" },
	{ .compatible = "aspeed,ast2600-sd-controller" },
	{ .compatible = "aspeed,ast2700-sd-controller" },
	{ }
};

U_BOOT_DRIVER(aspeed_sdc_drv) = {
	.name		= "aspeed_sdc",
	.id		= UCLASS_MISC,
	.of_match	= aspeed_sdc_ids,
	.probe		= aspeed_sdc_probe,
};
