// SPDX-License-Identifier: GPL-2.0-only
/*
 * DSI PHY + PLL driver for the 12nm DSI PHY found on SDM429/SDM439.
 *
 * Based on the downstream msm-4.9 drivers:
 *   drivers/clk/msm/mdss/mdss-dsi-pll-12nm{,-util}.c
 *   drivers/video/fbdev/msm/mdss_dsi_phy_12nm.c
 * Copyright (c) 2018-2019, The Linux Foundation. All rights reserved.
 *
 * Clock tree:
 *
 *   ref (19.2 MHz) --> VCO (1..2 GHz)
 *                        |
 *          +-------------+-----------------+
 *          |                               |
 *   post_div (/1,/2,/4,/8,/16,/32)   gp_div (/1../32) x pixel_div (/1../128)
 *          |                               |
 *         /4                               |
 *          |                               |
 *     DSI_BYTE_PLL_CLK               DSI_PIXEL_PLL_CLK
 *
 * All divider settings are cached in software and committed to the hardware
 * when the VCO is prepared, exactly like the downstream driver does.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/log2.h>
#include <linux/of.h>

#include "dsi_phy.h"

/* PLL registers (relative to the PHY base) */
#define PLL_POWERUP_CTRL		0x034
#define PLL_PROP_CHRG_PUMP_CTRL		0x038
#define PLL_INTEG_CHRG_PUMP_CTRL	0x03c
#define PLL_ANA_TST_LOCK_ST_OVR_CTRL	0x044
#define PLL_VCO_CTRL			0x048
#define PLL_GMP_CTRL_DIG_TST		0x04c
#define PLL_PHA_ERR_CTRL_0		0x050
#define PLL_LOCK_FILTER			0x054
#define PLL_UNLOCK_FILTER		0x058
#define PLL_INPUT_DIV_PLL_OVR		0x05c
#define PLL_LOOP_DIV_RATIO_0		0x060
#define PLL_INPUT_LOOP_DIV_RAT_CTRL	0x064
#define PLL_PRO_DLY_RELOCK		0x06c
#define PLL_CHAR_PUMP_BIAS_CTRL		0x070
#define PLL_LOCK_DET_MODE_SEL		0x074
#define PLL_ANA_PROG_CTRL		0x07c
#define HS_FREQ_RAN_SEL			0x110
#define SLEWRATE_FSM_OVR_CTRL		0x280
#define SLEWRATE_DDL_LOOP_CTRL		0x28c
#define SLEWRATE_DDL_CYC_FRQ_ADJ_0	0x290
#define PLL_PHA_ERR_CTRL_1		0x2e4
#define PLL_LOOP_DIV_RATIO_1		0x2e8
#define SLEWRATE_DDL_CYC_FRQ_ADJ_1	0x328
#define SSC0				0x394
#define SSC9				0x3b8
#define STAT0				0x3e0
#define CTRL0				0x3e8
#define SYS_CTRL			0x3f0
#define PLL_CTRL			0x3f8

/* PHY registers */
#define T_TA_GO_TIM_COUNT		0x014
#define T_TA_SURE_TIM_COUNT		0x018
#define HSTX_DRIV_INDATA_CTRL_CLKLANE	0x0c0
#define HSTX_DATAREV_CTRL_CLKLANE	0x0d4
#define HSTX_DRIV_INDATA_CTRL_LANE0	0x100
#define HSTX_READY_DLY_DATA_REV_CTRL_LANE0 0x114
#define HSTX_DRIV_INDATA_CTRL_LANE1	0x140
#define HSTX_READY_DLY_DATA_REV_CTRL_LANE1 0x154
#define HSTX_CLKLANE_REQSTATE_TIM_CTRL	0x180
#define HSTX_CLKLANE_HS0STATE_TIM_CTRL	0x188
#define HSTX_CLKLANE_TRALSTATE_TIM_CTRL	0x18c
#define HSTX_CLKLANE_EXITSTATE_TIM_CTRL	0x190
#define HSTX_CLKLANE_CLKPOSTSTATE_TIM_CTRL 0x194
#define HSTX_DATALANE_REQSTATE_TIM_CTRL	0x1c0
#define HSTX_DATALANE_HS0STATE_TIM_CTRL	0x1c8
#define HSTX_DATALANE_TRAILSTATE_TIM_CTRL 0x1cc
#define HSTX_DATALANE_EXITSTATE_TIM_CTRL 0x1d0
#define HSTX_DRIV_INDATA_CTRL_LANE2	0x200
#define HSTX_READY_DLY_DATA_REV_CTRL_LANE2 0x214
#define HSTX_DRIV_INDATA_CTRL_LANE3	0x240
#define HSTX_READY_DLY_DATA_REV_CTRL_LANE3 0x254
#define REQ_DLY				0x3fc

#define VCO_REF_CLK_RATE		19200000UL
#define VCO_MIN_RATE			1000000000UL
#define VCO_MAX_RATE			2000000000UL

#define POLL_MAX_READS			15
#define POLL_TIMEOUT_US			1000

#define NUM_TIMINGS			8

struct pll_12nm_param {
	u32 hsfreqrange;
	u32 vco_cntrl;
	u32 cpbias_cntrl;
	u32 osc_freq_target;
	u32 m_div;
	u32 fsm_ovr_ctrl;
};

struct dsi_pll_12nm {
	struct clk_hw clk_hw;		/* VCO */
	struct clk_hw post_div_hw;
	struct clk_hw pixel_hw;

	struct msm_dsi_phy *phy;

	unsigned long vco_rate;		/* requested VCO rate */
	u32 post_div_sel;		/* post div = 1 << sel, sel 0..5 */
	u32 gp_div_sel;			/* gp div = 1 << sel, sel 0..5 */
	u32 pixel_divhf;		/* pixel div = divhf + 1, 0..127 */

	u8 timings[NUM_TIMINGS];
	u32 clk_pre, clk_post;
};

#define to_pll_12nm(x)		container_of(x, struct dsi_pll_12nm, clk_hw)
#define post_div_to_pll(x)	container_of(x, struct dsi_pll_12nm, post_div_hw)
#define pixel_to_pll(x)		container_of(x, struct dsi_pll_12nm, pixel_hw)

/* Timings from the stock BOE FT8201 panel DT, used if DT gives none */
static const u8 dsi_12nm_default_timings[NUM_TIMINGS] = {
	0x1a, 0x0a, 0x0c, 0x07, 0x04, 0x09, 0x07, 0x0a,
};

/*
 * Lookup tables, straight from downstream.
 * target_freq is the PLL output after the post divider (= bitclk / 2).
 */
static const struct {
	u16 max_mhz;	/* exclusive upper bound of bitclk in MHz */
	u8 val;
} hsfreq_table[] = {
	{   90, 0x00 }, {  100, 0x10 }, {  110, 0x20 }, {  120, 0x30 },
	{  130, 0x01 }, {  140, 0x11 }, {  150, 0x21 }, {  160, 0x31 },
	{  170, 0x02 }, {  180, 0x12 }, {  190, 0x22 }, {  205, 0x32 },
	{  220, 0x03 }, {  235, 0x13 }, {  250, 0x23 }, {  275, 0x33 },
	{  300, 0x04 }, {  325, 0x14 }, {  350, 0x25 }, {  400, 0x35 },
	{  450, 0x05 }, {  500, 0x16 }, {  550, 0x26 }, {  600, 0x37 },
	{  650, 0x07 }, {  700, 0x18 }, {  750, 0x28 }, {  800, 0x39 },
	{  850, 0x09 }, {  900, 0x19 }, {  950, 0x29 }, { 1000, 0x3a },
	{ 1050, 0x0a }, { 1100, 0x1a }, { 1150, 0x2a }, { 1200, 0x3b },
	{ 1250, 0x0b }, { 1300, 0x1b }, { 1350, 0x2b }, { 1400, 0x3c },
	{ 1450, 0x0c }, { 1500, 0x1c }, { 1550, 0x2c }, { 1600, 0x3d },
	{ 1650, 0x0d }, { 1700, 0x1d }, { 1750, 0x2e }, { 1800, 0x3e },
	{ 1850, 0x0e }, { 1900, 0x1e }, { 1950, 0x2f }, { 2000, 0x3f },
	{ 2050, 0x0f }, { 2100, 0x40 }, { 2150, 0x41 }, { 2200, 0x42 },
	{ 2250, 0x43 }, { 2300, 0x44 }, { 2350, 0x45 }, { 2400, 0x46 },
	{ 2450, 0x47 }, { 2500, 0x48 },
};

static u32 pll_12nm_get_hsfreqrange(u64 target_freq)
{
	u64 bitclk_mhz = div_u64(target_freq * 2, 1000000);
	int i;

	for (i = 0; i < ARRAY_SIZE(hsfreq_table); i++)
		if (bitclk_mhz < hsfreq_table[i].max_mhz)
			return hsfreq_table[i].val;

	return 0x49;
}

static void pll_12nm_get_vco_cntrl(u64 target_freq, u32 post_div_sel,
				   u32 *vco_cntrl, u32 *cpbias_cntrl)
{
	u64 mhz = div_u64(target_freq, 1000000);

	switch (post_div_sel) {
	case 0: /* /1 */
		*vco_cntrl = 0x00;
		*cpbias_cntrl = 0;
		break;
	case 1: /* /2 */
		*vco_cntrl = 0x30;
		*cpbias_cntrl = 1;
		break;
	case 2: /* /4 */
		*vco_cntrl = 0x10;
		*cpbias_cntrl = 0;
		break;
	case 3: /* /8 */
		*vco_cntrl = 0x20;
		*cpbias_cntrl = 0;
		break;
	case 4: /* /16 */
		*vco_cntrl = 0x30;
		*cpbias_cntrl = 0;
		break;
	default: /* /32 */
		*vco_cntrl = 0x00;
		*cpbias_cntrl = 1;
		break;
	}

	if (mhz <= 1250 && mhz >= 1092)
		*vco_cntrl |= 2;
	else if (mhz < 1092 && mhz >= 950)
		*vco_cntrl |= 3;
	else if (mhz < 950 && mhz >= 712)
		*vco_cntrl |= 1;
	else if (mhz < 712 && mhz >= 546)
		*vco_cntrl |= 2;
	else if (mhz < 546 && mhz >= 475)
		*vco_cntrl |= 3;
	else if (mhz < 475 && mhz >= 356)
		*vco_cntrl |= 1;
	else if (mhz < 356 && mhz >= 273)
		*vco_cntrl |= 2;
	else if (mhz < 273 && mhz >= 237)
		*vco_cntrl |= 3;
	else if (mhz < 237 && mhz >= 178)
		*vco_cntrl |= 1;
	else if (mhz < 178 && mhz >= 136)
		*vco_cntrl |= 2;
	else if (mhz < 136 && mhz >= 118)
		*vco_cntrl |= 3;
	else if (mhz < 118 && mhz >= 89)
		*vco_cntrl |= 1;
	else if (mhz < 89 && mhz >= 68)
		*vco_cntrl |= 2;
	else if (mhz < 68 && mhz >= 57)
		*vco_cntrl |= 3;
	else if (mhz < 57 && mhz >= 44)
		*vco_cntrl |= 1;
	else
		*vco_cntrl |= 2;
}

static void pll_12nm_calc(struct dsi_pll_12nm *pll, struct pll_12nm_param *p)
{
	u64 target_freq = pll->vco_rate >> pll->post_div_sel;
	u64 bitclk_mhz = div_u64(target_freq * 2, 1000000);
	u64 target_mhz = div_u64(target_freq, 1000000);

	p->hsfreqrange = pll_12nm_get_hsfreqrange(target_freq);
	pll_12nm_get_vco_cntrl(target_freq, pll->post_div_sel,
			       &p->vco_cntrl, &p->cpbias_cntrl);
	p->osc_freq_target = target_mhz <= 1000 ? 1315 :
			     target_mhz <= 1500 ? 1839 : 0;
	p->m_div = (u32)div_u64((u64)pll->vco_rate * 4, VCO_REF_CLK_RATE);
	p->fsm_ovr_ctrl = (bitclk_mhz > 1500 && bitclk_mhz <= 2500) ?
			  0 : BIT(6);
}

static bool pll_12nm_poll_for_lock(struct dsi_pll_12nm *pll)
{
	u32 status;

	return !readl_poll_timeout_atomic(pll->phy->base + STAT0, status,
					  status & BIT(1), POLL_MAX_READS,
					  POLL_TIMEOUT_US);
}

static void pll_12nm_commit(struct dsi_pll_12nm *pll,
			    const struct pll_12nm_param *p)
{
	void __iomem *base = pll->phy->base;

	writel(0x01, base + CTRL0);
	writel(0x05, base + PLL_CTRL);
	writel(0x01, base + SLEWRATE_DDL_LOOP_CTRL);

	writel((p->hsfreqrange & 0x7f) | BIT(7), base + HS_FREQ_RAN_SEL);
	writel((p->vco_cntrl & 0x3f) | BIT(6), base + PLL_VCO_CTRL);

	writel(p->osc_freq_target & 0x7f, base + SLEWRATE_DDL_CYC_FRQ_ADJ_0);
	writel((p->osc_freq_target & 0xf80) >> 7,
	       base + SLEWRATE_DDL_CYC_FRQ_ADJ_1);
	writel(0x30, base + PLL_INPUT_LOOP_DIV_RAT_CTRL);

	writel(p->m_div & 0x3f, base + PLL_LOOP_DIV_RATIO_0);
	writel((p->m_div & 0xfc0) >> 6, base + PLL_LOOP_DIV_RATIO_1);
	writel(0x60, base + PLL_INPUT_DIV_PLL_OVR);

	writel(0x05, base + PLL_PROP_CHRG_PUMP_CTRL);	/* prop_cntrl */
	writel(0x00, base + PLL_INTEG_CHRG_PUMP_CTRL);	/* int_cntrl */
	writel(0x1 << 4, base + PLL_GMP_CTRL_DIG_TST);	/* gmp_cntrl */
	writel(((p->cpbias_cntrl & 0x1) << 6) | BIT(4),
	       base + PLL_CHAR_PUMP_BIAS_CTRL);

	writel(((pll->gp_div_sel & 0x7) << 5) | 0x5, base + PLL_CTRL);
	writel(pll->pixel_divhf & 0x7f, base + SSC9);

	writel(0x03, base + PLL_ANA_PROG_CTRL);
	writel(0x50, base + PLL_ANA_TST_LOCK_ST_OVR_CTRL);
	writel(p->fsm_ovr_ctrl, base + SLEWRATE_FSM_OVR_CTRL);
	writel(0x01, base + PLL_PHA_ERR_CTRL_0);
	writel(0x00, base + PLL_PHA_ERR_CTRL_1);
	writel(0xff, base + PLL_LOCK_FILTER);
	writel(0x03, base + PLL_UNLOCK_FILTER);
	writel(0x0c, base + PLL_PRO_DLY_RELOCK);
	writel(0x02, base + PLL_LOCK_DET_MODE_SEL);

	/* make sure registers are committed before enabling the PLL */
	wmb();
}

/* Does the hardware already run with exactly these settings? */
static bool pll_12nm_hw_matches(struct dsi_pll_12nm *pll,
				const struct pll_12nm_param *p)
{
	void __iomem *base = pll->phy->base;
	u32 m_div, vco, cpbias, gp, divhf;

	m_div = (readl(base + PLL_LOOP_DIV_RATIO_1) & 0x3f) << 6 |
		(readl(base + PLL_LOOP_DIV_RATIO_0) & 0x3f);
	vco = readl(base + PLL_VCO_CTRL) & 0x3f;
	cpbias = (readl(base + PLL_CHAR_PUMP_BIAS_CTRL) >> 6) & 0x1;
	gp = (readl(base + PLL_CTRL) >> 5) & 0x7;
	divhf = readl(base + SSC9) & 0x7f;

	return m_div == p->m_div && vco == p->vco_cntrl &&
	       cpbias == p->cpbias_cntrl && gp == pll->gp_div_sel &&
	       divhf == pll->pixel_divhf;
}

static int pll_12nm_relock(struct dsi_pll_12nm *pll)
{
	void __iomem *base = pll->phy->base;
	u32 data;

	data = readl(base + PLL_POWERUP_CTRL);
	data &= ~BIT(1);	/* clear ONPLL_OVR_EN */
	data |= BIT(0);		/* set ONPLL_OVR */
	writel(data, base + PLL_POWERUP_CTRL);
	ndelay(500);

	writel(0x49, base + SYS_CTRL);
	wmb();
	udelay(5);
	writel(0xc9, base + SYS_CTRL);
	wmb();
	udelay(50);

	if (!pll_12nm_poll_for_lock(pll))
		return -ETIMEDOUT;
	ndelay(50);

	data = readl(base + PLL_CTRL);
	data |= 0x01;		/* CLK_SEL = 1 */
	writel(data, base + PLL_CTRL);
	ndelay(500);
	wmb();

	return 0;
}

static int pll_12nm_enable_seq(struct dsi_pll_12nm *pll)
{
	void __iomem *base = pll->phy->base;

	writel(0x49, base + SYS_CTRL);
	wmb();
	/* 5 us per downstream; a longer settle gave a cleaner picture */
	usleep_range(5000, 6000);
	writel(0xc9, base + SYS_CTRL);
	wmb();
	udelay(50);

	return pll_12nm_poll_for_lock(pll) ? 0 : -ETIMEDOUT;
}

static void dsi_12nm_phy_hstx_drv_ctrl(struct msm_dsi_phy *phy, bool enable)
{
	void __iomem *base = phy->base;
	u32 data = enable ? (BIT(2) | BIT(3)) : 0;

	writel(data, base + HSTX_DRIV_INDATA_CTRL_CLKLANE);
	writel(data, base + HSTX_DRIV_INDATA_CTRL_LANE0);
	writel(data, base + HSTX_DRIV_INDATA_CTRL_LANE1);
	writel(data, base + HSTX_DRIV_INDATA_CTRL_LANE2);
	writel(data, base + HSTX_DRIV_INDATA_CTRL_LANE3);
	wmb();
}

static void pll_12nm_log(struct msm_dsi_phy *phy, const char *where)
{
	void __iomem *base = phy->base;

	dev_info(&phy->pdev->dev,
		 "12nm %s: sys=%02x stat=%02x cal=%02x %02x %02x hstx=%02x\n",
		 where, readl(base + SYS_CTRL), readl(base + STAT0),
		 readl(base + 0x29c), readl(base + 0x2a0), readl(base + 0x2a4),
		 readl(base + HSTX_DRIV_INDATA_CTRL_LANE0));
}

/*
 * VCO clock ops
 */
static int dsi_pll_12nm_vco_determine_rate(struct clk_hw *hw,
					   struct clk_rate_request *req)
{
	req->rate = clamp_t(unsigned long, req->rate,
			    VCO_MIN_RATE, VCO_MAX_RATE);
	return 0;
}

static int dsi_pll_12nm_vco_set_rate(struct clk_hw *hw, unsigned long rate,
				     unsigned long parent_rate)
{
	struct dsi_pll_12nm *pll = to_pll_12nm(hw);

	pll->vco_rate = rate;
	return 0;
}

static unsigned long dsi_pll_12nm_vco_recalc_rate(struct clk_hw *hw,
						  unsigned long parent_rate)
{
	struct dsi_pll_12nm *pll = to_pll_12nm(hw);
	void __iomem *base = pll->phy->base;
	u32 m_div;

	if (pll->vco_rate)
		return pll->vco_rate;

	m_div = (readl(base + PLL_LOOP_DIV_RATIO_1) & 0x3f) << 6 |
		(readl(base + PLL_LOOP_DIV_RATIO_0) & 0x3f);

	return (unsigned long)div_u64((u64)VCO_REF_CLK_RATE * m_div, 4);
}

static int dsi_pll_12nm_vco_prepare(struct clk_hw *hw)
{
	struct dsi_pll_12nm *pll = to_pll_12nm(hw);
	struct device *dev = &pll->phy->pdev->dev;
	void __iomem *base = pll->phy->base;
	struct pll_12nm_param p;
	int ret;

	if (!pll->vco_rate)
		pll->vco_rate = clk_hw_get_rate(hw);

	pll_12nm_calc(pll, &p);

	/*
	 * PLL already running (continuous splash from the bootloader, or
	 * LP-11/ULPS): if it runs with the very same settings just re-lock
	 * it, otherwise shut it down and program it from scratch.
	 */
	if (readl(base + SYS_CTRL) & BIT(7)) {
		if (pll_12nm_hw_matches(pll, &p)) {
			ret = pll_12nm_relock(pll);
			if (!ret)
				goto enable_gp;
			dev_warn(dev, "DSI PLL relock failed, reprogramming\n");
		}
	}

	/*
	 * Always start from the PHY shutdown state (SYS_CTRL = 0x09), like the
	 * bootloader does ("Shutdown PHY initially") before programming the
	 * PLL. Starting the PLL straight from the post-reset value (0x00)
	 * skips the HS driver slew-rate calibration: the DDL results stay at
	 * 0x3f/0x00/0x40 instead of ~0x3c/0x5e/0x7e, the HS signal is bad and
	 * the panel shows nothing but occasional garbage.
	 */
	writel(BIT(0) | BIT(3), base + SYS_CTRL);
	wmb();
	udelay(10);

	pll_12nm_commit(pll, &p);

	ret = pll_12nm_enable_seq(pll);
	if (ret) {
		dev_err(dev, "DSI PLL failed to lock (vco %lu Hz)\n",
			pll->vco_rate);
		return ret;
	}

enable_gp:
	writel(readl(base + SSC0) | BIT(6), base + SSC0);	/* GP_CLK_EN */
	wmb();

	/*
	 * Like downstream, only turn the HS TX drivers on once the PLL is
	 * locked and the HS clock is running. Enabling them earlier leaves
	 * the lanes' HS handshake stuck: the DSI lane FIFOs over/underflow,
	 * HS_TX timeouts fire and the panel never gets a picture.
	 */
	dsi_12nm_phy_hstx_drv_ctrl(pll->phy, false);
	udelay(1);
	dsi_12nm_phy_hstx_drv_ctrl(pll->phy, true);

	pll->phy->pll_on = true;
	pll_12nm_log(pll->phy, "vco_prepare");

	dev_dbg(dev, "DSI PLL locked: vco %lu post_div %u gp_div %u pix_div %u\n",
		pll->vco_rate, 1 << pll->post_div_sel, 1 << pll->gp_div_sel,
		pll->pixel_divhf + 1);

	return 0;
}

static void dsi_pll_12nm_vco_unprepare(struct clk_hw *hw)
{
	struct dsi_pll_12nm *pll = to_pll_12nm(hw);
	void __iomem *base = pll->phy->base;
	u32 data;

	/* HS TX drivers off before the HS clock goes away (downstream) */
	dsi_12nm_phy_hstx_drv_ctrl(pll->phy, false);

	data = readl(base + SSC0);
	data &= ~BIT(6);	/* GP_CLK_EN */
	writel(data, base + SSC0);
	ndelay(500);

	data = readl(base + PLL_CTRL);
	data &= ~0x03;		/* CLK_SEL */
	writel(data, base + PLL_CTRL);
	ndelay(500);

	data = readl(base + PLL_POWERUP_CTRL);
	data &= ~BIT(0);	/* ONPLL_OVR */
	data |= BIT(1);		/* ONPLL_OVR_EN */
	writel(data, base + PLL_POWERUP_CTRL);
	ndelay(500);
	wmb();

	pll->phy->pll_on = false;
}

static int dsi_pll_12nm_vco_is_enabled(struct clk_hw *hw)
{
	struct dsi_pll_12nm *pll = to_pll_12nm(hw);

	return pll->phy->pll_on;
}

static const struct clk_ops clk_ops_dsi_pll_12nm_vco = {
	.determine_rate = dsi_pll_12nm_vco_determine_rate,
	.set_rate = dsi_pll_12nm_vco_set_rate,
	.recalc_rate = dsi_pll_12nm_vco_recalc_rate,
	.prepare = dsi_pll_12nm_vco_prepare,
	.unprepare = dsi_pll_12nm_vco_unprepare,
	.is_enabled = dsi_pll_12nm_vco_is_enabled,
};

/*
 * Post divider (feeds the byte clock through a fixed /4)
 */
static unsigned long dsi_pll_12nm_post_div_recalc_rate(struct clk_hw *hw,
						       unsigned long parent_rate)
{
	struct dsi_pll_12nm *pll = post_div_to_pll(hw);

	return parent_rate >> pll->post_div_sel;
}

static int dsi_pll_12nm_post_div_determine_rate(struct clk_hw *hw,
						struct clk_rate_request *req)
{
	struct clk_hw *parent = clk_hw_get_parent(hw);
	unsigned long want, best_parent;
	u32 sel;

	if (!req->rate)
		return -EINVAL;

	/* Pick the divider that puts the VCO into its 1..2 GHz range */
	for (sel = 0; sel <= 5; sel++) {
		want = req->rate << sel;
		if (want >= VCO_MIN_RATE)
			break;
	}
	if (sel > 5)
		sel = 5;

	best_parent = clk_hw_round_rate(parent, req->rate << sel);
	req->best_parent_hw = parent;
	req->best_parent_rate = best_parent;
	req->rate = best_parent >> sel;

	return 0;
}

static int dsi_pll_12nm_post_div_set_rate(struct clk_hw *hw,
					  unsigned long rate,
					  unsigned long parent_rate)
{
	struct dsi_pll_12nm *pll = post_div_to_pll(hw);
	unsigned long div;

	if (!rate)
		return -EINVAL;

	div = DIV_ROUND_CLOSEST(parent_rate, rate);
	if (!div || !is_power_of_2(div) || div > 32)
		return -EINVAL;

	pll->post_div_sel = ilog2(div);
	return 0;
}

static const struct clk_ops clk_ops_dsi_pll_12nm_post_div = {
	.recalc_rate = dsi_pll_12nm_post_div_recalc_rate,
	.determine_rate = dsi_pll_12nm_post_div_determine_rate,
	.set_rate = dsi_pll_12nm_post_div_set_rate,
};

/*
 * Pixel clock: gp_div mux (/2^n) followed by the (divhf + 1) divider.
 * Does not touch the VCO rate, that one is set up by the byte clock.
 *
 * The bootloader programs gp_div equal to the post divider (e.g. VCO 1.98 GHz,
 * gp /4, pixel /3), so the (divhf + 1) divider never sees the raw VCO clock.
 * Do the same.
 */
static void pll_12nm_pixel_calc(struct dsi_pll_12nm *pll,
				unsigned long parent_rate, unsigned long rate,
				u32 *gp_sel, u32 *divhf)
{
	unsigned long div;
	u32 sel = pll->post_div_sel;

	div = DIV_ROUND_CLOSEST(parent_rate >> sel, rate);
	while (div < 1 && sel > 0) {
		sel--;
		div = DIV_ROUND_CLOSEST(parent_rate >> sel, rate);
	}
	while (div > 128 && sel < 5) {
		sel++;
		div = DIV_ROUND_CLOSEST(parent_rate >> sel, rate);
	}
	div = clamp_t(unsigned long, div, 1, 128);

	*gp_sel = sel;
	*divhf = div - 1;
}

static unsigned long dsi_pll_12nm_pixel_recalc_rate(struct clk_hw *hw,
						    unsigned long parent_rate)
{
	struct dsi_pll_12nm *pll = pixel_to_pll(hw);

	return (parent_rate >> pll->gp_div_sel) / (pll->pixel_divhf + 1);
}

static int dsi_pll_12nm_pixel_determine_rate(struct clk_hw *hw,
					     struct clk_rate_request *req)
{
	struct dsi_pll_12nm *pll = pixel_to_pll(hw);
	unsigned long parent_rate = req->best_parent_rate;
	u32 sel, divhf;

	if (!req->rate || !parent_rate)
		return -EINVAL;

	pll_12nm_pixel_calc(pll, parent_rate, req->rate, &sel, &divhf);
	req->rate = (parent_rate >> sel) / (divhf + 1);

	return 0;
}

static int dsi_pll_12nm_pixel_set_rate(struct clk_hw *hw, unsigned long rate,
				       unsigned long parent_rate)
{
	struct dsi_pll_12nm *pll = pixel_to_pll(hw);

	if (!rate)
		return -EINVAL;

	pll_12nm_pixel_calc(pll, parent_rate, rate, &pll->gp_div_sel,
			    &pll->pixel_divhf);
	return 0;
}

static const struct clk_ops clk_ops_dsi_pll_12nm_pixel = {
	.recalc_rate = dsi_pll_12nm_pixel_recalc_rate,
	.determine_rate = dsi_pll_12nm_pixel_determine_rate,
	.set_rate = dsi_pll_12nm_pixel_set_rate,
};

/* Read back what the bootloader left in the hardware */
static void pll_12nm_read_hw_dividers(struct dsi_pll_12nm *pll)
{
	void __iomem *base = pll->phy->base;
	u32 vco = readl(base + PLL_VCO_CTRL) & 0x30;
	u32 cpbias = (readl(base + PLL_CHAR_PUMP_BIAS_CTRL) >> 6) & 0x1;
	u32 sel = 0;

	if (!cpbias) {
		switch (vco) {
		case 0x00: sel = 0; break;
		case 0x10: sel = 2; break;
		case 0x20: sel = 3; break;
		case 0x30: sel = 4; break;
		}
	} else {
		sel = (vco == 0x30) ? 1 : 5;
	}

	pll->post_div_sel = sel;
	pll->gp_div_sel = (readl(base + PLL_CTRL) >> 5) & 0x7;
	if (pll->gp_div_sel > 5)
		pll->gp_div_sel = 0;
	pll->pixel_divhf = readl(base + SSC9) & 0x7f;
}

static int pll_12nm_register(struct dsi_pll_12nm *pll,
			     struct clk_hw **provided_clocks)
{
	struct device *dev = &pll->phy->pdev->dev;
	struct clk_init_data vco_init = {
		.parent_data = &(const struct clk_parent_data) {
			.fw_name = "ref", .name = "xo",
		},
		.num_parents = 1,
		.flags = CLK_IGNORE_UNUSED,
		.ops = &clk_ops_dsi_pll_12nm_vco,
	};
	struct clk_init_data post_init = {
		.parent_hws = (const struct clk_hw*[]) { &pll->clk_hw },
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_ops_dsi_pll_12nm_post_div,
	};
	struct clk_init_data pix_init = {
		.parent_hws = (const struct clk_hw*[]) { &pll->clk_hw },
		.num_parents = 1,
		.ops = &clk_ops_dsi_pll_12nm_pixel,
	};
	char vco_name[32], post_name[32], byte_name[32], pix_name[32];
	struct clk_hw *hw;
	int ret, id = pll->phy->id;

	snprintf(vco_name, sizeof(vco_name), "dsi%dvco_clk", id);
	snprintf(post_name, sizeof(post_name), "dsi%dpll_post_div", id);
	snprintf(byte_name, sizeof(byte_name), "dsi%dpllbyte", id);
	snprintf(pix_name, sizeof(pix_name), "dsi%dpll", id);

	vco_init.name = vco_name;
	pll->clk_hw.init = &vco_init;
	ret = devm_clk_hw_register(dev, &pll->clk_hw);
	if (ret)
		return ret;

	post_init.name = post_name;
	pll->post_div_hw.init = &post_init;
	ret = devm_clk_hw_register(dev, &pll->post_div_hw);
	if (ret)
		return ret;

	hw = devm_clk_hw_register_fixed_factor_parent_hw(dev, byte_name,
							  &pll->post_div_hw,
							  CLK_SET_RATE_PARENT,
							  1, 4);
	if (IS_ERR(hw))
		return PTR_ERR(hw);
	provided_clocks[DSI_BYTE_PLL_CLK] = hw;

	pix_init.name = pix_name;
	pll->pixel_hw.init = &pix_init;
	ret = devm_clk_hw_register(dev, &pll->pixel_hw);
	if (ret)
		return ret;
	provided_clocks[DSI_PIXEL_PLL_CLK] = &pll->pixel_hw;

	return 0;
}

static int dsi_pll_12nm_init(struct msm_dsi_phy *phy)
{
	struct device *dev = &phy->pdev->dev;
	struct dsi_pll_12nm *pll;
	int ret;

	pll = devm_kzalloc(dev, sizeof(*pll), GFP_KERNEL);
	if (!pll)
		return -ENOMEM;

	pll->phy = phy;
	phy->tuning_cfg = pll;

	memcpy(pll->timings, dsi_12nm_default_timings, NUM_TIMINGS);
	ret = of_property_read_u8_array(dev->of_node, "qcom,phy-timings-12nm",
					pll->timings, NUM_TIMINGS);
	if (ret && ret != -EINVAL)
		dev_warn(dev, "bad qcom,phy-timings-12nm, using defaults\n");

	/*
	 * Neither the bootloader nor the downstream kernel program
	 * DSI_CLKOUT_TIMING_CTRL for the 12nm PHY (it stays 0); the clock lane
	 * timing is handled by the PHY itself. Keep it at 0 by default.
	 */
	pll->clk_pre = 0;
	pll->clk_post = 0;
	of_property_read_u32(dev->of_node, "qcom,phy-clk-pre", &pll->clk_pre);
	of_property_read_u32(dev->of_node, "qcom,phy-clk-post", &pll->clk_post);

	pll_12nm_read_hw_dividers(pll);

	ret = pll_12nm_register(pll, phy->provided_clocks->hws);
	if (ret) {
		dev_err(dev, "failed to register PLL: %d\n", ret);
		return ret;
	}

	phy->vco_hw = &pll->clk_hw;

	return 0;
}

/*
 * PHY ops
 */

static int dsi_12nm_phy_enable(struct msm_dsi_phy *phy,
			       struct msm_dsi_phy_clk_request *clk_req)
{
	struct dsi_pll_12nm *pll = phy->tuning_cfg;
	void __iomem *base = phy->base;
	const u8 *t = pll->timings;

	/*
	 * The 12nm PHY timings come from DT; the generic calculation is only
	 * used to fill the shared timings (clk_pre/clk_post) for the host.
	 */
	if (msm_dsi_dphy_timing_calc(&phy->timing, clk_req)) {
		DRM_DEV_ERROR(&phy->pdev->dev,
			      "%s: D-PHY timing calculation failed\n", __func__);
		return -EINVAL;
	}

	/* See dsi_pll_12nm_init(): CLKOUT_TIMING_CTRL stays 0 on 12nm */
	phy->timing.shared_timings.clk_pre = pll->clk_pre;
	phy->timing.shared_timings.clk_post = pll->clk_post;
	phy->timing.shared_timings.clk_pre_inc_by_2 = false;
	/* the bootloader / downstream driver run with this bit set */
	phy->timing.shared_timings.last_line_interleave = true;
	/*
	 * Downstream/bootloader HS TX timeout. With the ~3.4 ms reset value
	 * the HS TX timeout fires every frame on this PHY, the controller
	 * aborts HS transmission and the lane FIFOs run dry or overflow.
	 */
	phy->timing.shared_timings.hs_timer_ctrl = 0x3fd08;

	/* Shutdown PHY initially (bootloader sequence), unless the PLL runs */
	if (!phy->pll_on) {
		writel(BIT(0) | BIT(3), base + SYS_CTRL);
		wmb();
	}

	writel(BIT(0), base + CTRL0);	/* CFG_CLK_EN */

	/* clock lane */
	writel(t[0] | BIT(7), base + HSTX_CLKLANE_HS0STATE_TIM_CTRL);
	writel(t[1] | BIT(6), base + HSTX_CLKLANE_TRALSTATE_TIM_CTRL);
	writel(t[2] | BIT(6), base + HSTX_CLKLANE_CLKPOSTSTATE_TIM_CTRL);
	writel(t[3], base + HSTX_CLKLANE_REQSTATE_TIM_CTRL);
	writel(t[7] | BIT(6) | BIT(7), base + HSTX_CLKLANE_EXITSTATE_TIM_CTRL);

	/* data lanes */
	writel(t[4] | BIT(7), base + HSTX_DATALANE_HS0STATE_TIM_CTRL);
	writel(t[5] | BIT(6), base + HSTX_DATALANE_TRAILSTATE_TIM_CTRL);
	writel(t[6], base + HSTX_DATALANE_REQSTATE_TIM_CTRL);
	writel(t[7] | BIT(6) | BIT(7), base + HSTX_DATALANE_EXITSTATE_TIM_CTRL);

	writel(0x03, base + T_TA_GO_TIM_COUNT);
	writel(0x01, base + T_TA_SURE_TIM_COUNT);
	writel(0x85, base + REQ_DLY);

	writel(0x00, base + HSTX_READY_DLY_DATA_REV_CTRL_LANE0);
	writel(0x00, base + HSTX_READY_DLY_DATA_REV_CTRL_LANE1);
	writel(0x00, base + HSTX_READY_DLY_DATA_REV_CTRL_LANE2);
	writel(0x00, base + HSTX_READY_DLY_DATA_REV_CTRL_LANE3);
	writel(0x00, base + HSTX_DATAREV_CTRL_CLKLANE);
	wmb();

	/* HS TX drivers are switched on by the PLL once it is locked */
	dsi_12nm_phy_hstx_drv_ctrl(phy, phy->pll_on);
	pll_12nm_log(phy, "phy_enable");

	return 0;
}

/*
 * Started at clk_prepare time the PLL locks, but the HS driver slew-rate
 * calibration (DDL results at 0x29c/0x2a0/0x2a4) does not complete: the
 * DSI controller clocks are not running yet. With bad calibration the HS
 * signal is unusable and the panel stays black. Restarting the PLL once the
 * controller is clocked (exactly what fixed it live) gives the same
 * calibration as the bootloader (~0x3c/0x5e/0x7e).
 */
static bool pll_12nm_cal_ok(struct msm_dsi_phy *phy)
{
	/* bad/unfinished calibration reads 3f 00 40, good ~3c 5e 7e */
	return readl(phy->base + 0x2a0) != 0;
}

static void dsi_12nm_phy_link_clk_on(struct msm_dsi_phy *phy)
{
	struct dsi_pll_12nm *pll = phy->tuning_cfg;
	void __iomem *base = phy->base;
	int i;

	pll_12nm_log(phy, "link_clk_on before");
	if (!phy->pll_on)
		return;

	/*
	 * The HS driver slew-rate calibration only runs for lanes the DSI
	 * controller has enabled (DSI_CTRL clock/data lane bits). At
	 * clk_prepare time they are still off and the calibration is stuck at
	 * 3f/00/40 with a black panel; the host calls us again once the lanes
	 * are on. Restart the PLL, verify the calibration and retry a few
	 * times, like downstream tries several enable sequences.
	 */
	for (i = 1; i <= 5 && !pll_12nm_cal_ok(phy); i++) {
		if (i > 1)
			msleep(20);

		writel(BIT(0) | BIT(3), base + SYS_CTRL);	/* 0x09 */
		wmb();
		udelay(10);

		if (pll_12nm_enable_seq(pll)) {
			dev_err(&phy->pdev->dev, "DSI PLL failed to re-lock\n");
			continue;
		}

		writel(readl(base + SSC0) | BIT(6), base + SSC0); /* GP_CLK_EN */
		usleep_range(1000, 1500);
		dev_info(&phy->pdev->dev, "12nm calibration attempt %d: %s\n",
			 i, pll_12nm_cal_ok(phy) ? "ok" : "failed");
	}

	pll_12nm_log(phy, "link_clk_on after");
}

static void dsi_12nm_phy_disable(struct msm_dsi_phy *phy)
{
	pll_12nm_log(phy, "phy_disable");
	dsi_12nm_phy_hstx_drv_ctrl(phy, false);
	writel(BIT(0) | BIT(3), phy->base + SYS_CTRL);
	wmb();
}

static const struct regulator_bulk_data dsi_phy_12nm_regulators[] = {
	{ .supply = "vcca", .init_load_uA = 17000 },
};

const struct msm_dsi_phy_cfg dsi_phy_12nm_cfgs = {
	.has_phy_regulator = false,
	.regulator_data = dsi_phy_12nm_regulators,
	.num_regulators = ARRAY_SIZE(dsi_phy_12nm_regulators),
	.ops = {
		.enable = dsi_12nm_phy_enable,
		.disable = dsi_12nm_phy_disable,
		.pll_init = dsi_pll_12nm_init,
		.link_clk_on = dsi_12nm_phy_link_clk_on,
	},
	.min_pll_rate = VCO_MIN_RATE,
	.max_pll_rate = VCO_MAX_RATE,
	.io_start = { 0x1a94400, 0x1a96400 },
	.num_dsi_phy = 2,
};
