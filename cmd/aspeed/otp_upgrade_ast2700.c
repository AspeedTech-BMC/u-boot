// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright 2026 Aspeed Technology Inc.
 *
 * otp_upgrade: brings an AST2700-A2 chip already in the field up to the
 * final OTP provisioning state - OTPCAL vendor key hash, ROM patch v9 and
 * hardware-forced global ECC - by detecting which of these the chip still
 * lacks and running only the matching "otp 0 ..." steps:
 *
 *   OTPCAL           ROM patch  Global ECC  Steps
 *   vendor key hash  v9         on          (none)
 *   vendor key hash  v9         off         reprog_ecc, ecc enable
 *   vendor key hash  none       off         golden, reprog_ecc, ecc enable
 *   blank            none       off         vkh, golden, reprog_ecc, ecc enable
 *
 * followed by an AC cycle or SRST#. "vendor key hash" is either the single-
 * or dual-HSM hash, with or without the IDevID cert attributes. The state is
 * read from OTP and SCU1_180 rather than taken from the chip marking, so
 * running this again after the reset shows the result. Any other
 * combination is reported and left untouched.
 *
 * OTP reads go through otp_ast2700.c's helpers (otp_ast2700_api.h). OTP
 * programming goes through the otp command itself via run_command(), since
 * do_ast_otp() is what sets up the per-chip state those paths rely on.
 * This file only classifies the chip, validates both images before the
 * first write (so neither is found broken after the other was already
 * burned) and runs the steps in order.
 */

#include <common.h>
#include <command.h>
#include <console.h>
#include <malloc.h>
#include <mapmem.h>
#include <asm/io.h>
#include <asm/arch/otp_ast2700.h>
#include <asm/arch/platform.h>
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/stringify.h>
#include <u-boot/sha512.h>
#include "otp_ast2700_api.h"

/*
 * Image package layout in SPI flash (FMC CS0 at 0x100000000). Plain
 * literals, since they are also stringified into the otp commands below.
 */
#define OTPUP_VKH_IMAGE_ADDR		0x100300000	/* flash 0x300000: single-HSM vkh */
#define OTPUP_GOLDEN_IMAGE_ADDR		0x100301000	/* flash 0x301000: golden image */

/* A2 revision IDs, as in otp_ast2700.c's chip_version() */
#define OTPUP_ID_AST2750A2		0x06020003
#define OTPUP_ID_AST2700A2		0x06020103
#define OTPUP_ID_AST2720A2		0x06020203

#define OTPUP_ROM_PATCH_V9		0x3976		/* SCU1_180 for "v9" */

/* OTP word addresses */
#define OTPUP_STRAP_ECCBRP_ADDR		0x42e		/* OTPSTRAP word 0xe */
#define OTPUP_STRAP_ECCBRP_EN		BIT(0)
#define OTPUP_CAL_START			0x1c00
#define OTPUP_CAL_WORDS			0x380
#define OTPUP_CAL_VKH_OFFSET		0x12		/* 384-bit vendor key hash */
#define OTPUP_CAL_VKH_WORDS		24
#define OTPUP_CAL_IDEVID_ATTR_OFFSET	0x2a		/* 768-bit IDevID cert attributes */
#define OTPUP_CAL_IDEVID_ATTR_WORDS	48

/* First two vendor key hash words of the single-HSM hash, see "otp info hsm" */
#define OTPUP_VKH_SINGLE_HSM		0x428d18b0

/* OTP image header, as produced by otptool and parsed by otp_ast2700.c */
#define OTPUP_MAGIC			"SOCOTP"
#define OTPUP_SOC_AST2700A2		10
#define OTPUP_INC_CALIPTRA		BIT(25)
#define OTPUP_REGION_SIZE(info)		(((info) >> 16) & 0xffff)	/* bytes */
#define OTPUP_REGION_OFFSET(info)	((info) & 0xffff)
#define OTPUP_IMAGE_SIZE(info)		((info) & 0xffff)

struct otpup_header {
	u8	otp_magic[8];
	u32	soc_ver;
	u32	otptool_ver;
	u32	image_info;
	u32	rom_info;
	u32	rbp_info;
	u32	config_info;
	u32	strap_info;
	u32	strap_ext_info;
	u32	secure_info;
	u32	cptra_info;
	u32	user_info;
	u32	checksum_offset;
} __packed;

#define OTPUP_RED			"\e[91m"
#define OTPUP_GREEN			"\e[32m"
#define OTPUP_YELLOW			"\e[33m"
#define OTPUP_RESET			"\e[0m"

#define otpup_err(fmt, ...) \
	printf(OTPUP_RED "otp_upgrade: " fmt OTPUP_RESET "\n", ##__VA_ARGS__)

enum otpup_cal {
	OTPUP_CAL_BLANK,	/* every OTPCAL word is 0 */
	OTPUP_CAL_VKH,		/* every vendor key hash word is non-zero */
	OTPUP_CAL_OTHER,	/* anything else, e.g. a partly programmed vendor key hash */
};

enum otpup_ecc {
	OTPUP_ECC_OFF,
	OTPUP_ECC_ON,		/* fuse burned and latched at this boot */
	OTPUP_ECC_PENDING,	/* fuse burned this boot, latches at the next AC cycle/SRST# */
};

struct otpup_state {
	enum otpup_cal cal;
	bool idevid_attr;
	u32 rom_patch;
	enum otpup_ecc ecc;
	bool golden_this_boot;	/* golden image step already ran in this boot */
};

#define OTPUP_STEP_VKH			BIT(0)
#define OTPUP_STEP_GOLDEN		BIT(1)
#define OTPUP_STEP_REPROG_ECC		BIT(2)
#define OTPUP_STEP_ECC_ENABLE		BIT(3)

/*
 * SCU1_180 only changes at reset, so once the golden image is burned the
 * ROM patch still reads as absent until then. Remember it for this boot,
 * so that a retry after a later step failed does not program the golden
 * image again (and abort on write protection it may have just set, since
 * "otp prog" reloads the protect bits from OTP on every run).
 */
static bool otpup_golden_done;

/* Same A2 check as otp_ast2700.c's chip_version(): either revision ID matches */
static bool otpup_is_ast2700_a2(void)
{
	static const u32 ids[] = {
		OTPUP_ID_AST2750A2, OTPUP_ID_AST2700A2, OTPUP_ID_AST2720A2,
	};
	u32 revid0 = readl((void __iomem *)ASPEED_CPU_REVISION_ID);
	u32 revid1 = readl((void __iomem *)ASPEED_IO_REVISION_ID);
	int i;

	for (i = 0; i < ARRAY_SIZE(ids); i++) {
		if (revid0 == ids[i] || revid1 == ids[i])
			return true;
	}

	return false;
}

static int otpup_read_state(struct otpup_state *st)
{
	u16 *cal;
	u16 eccbrp;
	int ecc_status;
	int i, n_vkh = 0, n_other = 0;

	cal = malloc(OTPUP_CAL_WORDS * sizeof(*cal));
	if (!cal)
		return -ENOMEM;

	if (otp_read_multi(OTPUP_CAL_START, cal, OTPUP_CAL_WORDS)) {
		otpup_err("OTPCAL read failed");
		free(cal);
		return -EIO;
	}

	for (i = 0; i < OTPUP_CAL_WORDS; i++) {
		if (i >= OTPUP_CAL_VKH_OFFSET && i < OTPUP_CAL_VKH_OFFSET + OTPUP_CAL_VKH_WORDS)
			n_vkh += !!cal[i];
		else
			n_other += !!cal[i];
	}

	if (!n_vkh && !n_other)
		st->cal = OTPUP_CAL_BLANK;
	else if (n_vkh == OTPUP_CAL_VKH_WORDS)
		st->cal = OTPUP_CAL_VKH;
	else
		st->cal = OTPUP_CAL_OTHER;

	st->idevid_attr = false;
	for (i = 0; i < OTPUP_CAL_IDEVID_ATTR_WORDS; i++)
		st->idevid_attr |= !!cal[OTPUP_CAL_IDEVID_ATTR_OFFSET + i];

	free(cal);

	if (otp_get_rom_patch_version(&st->rom_patch)) {
		otpup_err("ROM patch version (SCU1_180) read failed");
		return -EIO;
	}

	/*
	 * The fuse itself says whether ECC enable was burned; the driver's
	 * HW_ENABLED status is latched from it at probe, so a fuse that is
	 * set while the status is not was burned during this boot.
	 */
	if (otp_read_multi(OTPUP_STRAP_ECCBRP_ADDR, &eccbrp, 1) ||
	    otp_ecc_get_status(&ecc_status)) {
		otpup_err("global ECC state read failed");
		return -EIO;
	}

	if (!(eccbrp & OTPUP_STRAP_ECCBRP_EN))
		st->ecc = OTPUP_ECC_OFF;
	else if (ecc_status == OTP_ECC_GLOBAL_HW_ENABLED)
		st->ecc = OTPUP_ECC_ON;
	else
		st->ecc = OTPUP_ECC_PENDING;

	return 0;
}

static void otpup_print_state(const struct otpup_state *st)
{
	printf("otp_upgrade: chip state\n");

	switch (st->cal) {
	case OTPUP_CAL_BLANK:
		printf("  OTPCAL     : blank\n");
		break;
	case OTPUP_CAL_VKH:
		printf("  OTPCAL     : vendor key hash programmed, IDevID cert attr %s\n",
		       st->idevid_attr ? "present" : "blank");
		break;
	default:
		printf("  OTPCAL     : unrecognized - vendor key hash incomplete or other words set\n");
		break;
	}

	if (!st->rom_patch)
		printf("  ROM patch  : none (SCU1_180=0x0)\n");
	else if ((st->rom_patch & 0xff) == 'v')
		printf("  ROM patch  : %.4s (SCU1_180=0x%x)\n",
		       (const char *)&st->rom_patch, st->rom_patch);
	else
		printf("  ROM patch  : unknown (SCU1_180=0x%x)\n", st->rom_patch);

	if (st->golden_this_boot)
		printf("               golden image already programmed in this boot\n");

	switch (st->ecc) {
	case OTPUP_ECC_ON:
		printf("  Global ECC : enabled\n");
		break;
	case OTPUP_ECC_PENDING:
		printf("  Global ECC : fuse burned this boot, not latched yet\n");
		break;
	default:
		printf("  Global ECC : disabled\n");
		break;
	}

	if (st->cal != OTPUP_CAL_BLANK)
		otp_print_hsm_info();
}

/*
 * Picks the steps st still needs, per the table at the top. Returns 0 with
 * *steps == 0 (after saying why) when nothing is left, or -EINVAL with *why
 * set when st matches no supported row.
 */
static int otpup_plan(const struct otpup_state *st, u32 *steps, const char **why)
{
	bool v9 = st->rom_patch == OTPUP_ROM_PATCH_V9;

	*steps = 0;

	if (st->cal == OTPUP_CAL_OTHER) {
		*why = "OTPCAL is neither blank nor holding a complete vendor key hash";
		return -EINVAL;
	}

	if (st->rom_patch && !v9) {
		*why = "ROM patch is neither absent nor v9";
		return -EINVAL;
	}

	if (st->ecc == OTPUP_ECC_PENDING) {
		printf(OTPUP_YELLOW "otp_upgrade: global ECC is already programmed, but needs SRST# or an AC cycle to take effect"
		       OTPUP_RESET "\n");
		return 0;
	}

	if (st->ecc == OTPUP_ECC_ON) {
		if (!v9 || st->cal != OTPUP_CAL_VKH) {
			*why = "global ECC is on, but ROM patch v9 or vendor key hash is absent";
			return -EINVAL;
		}
		printf(OTPUP_GREEN "otp_upgrade: global ECC is already enabled, nothing more to do"
		       OTPUP_RESET "\n");
		return 0;
	}

	if (st->cal == OTPUP_CAL_BLANK) {
		if (v9) {
			*why = "ROM patch v9 is present but OTPCAL is blank";
			return -EINVAL;
		}
		*steps |= OTPUP_STEP_VKH;
	}

	if (!v9 && !st->golden_this_boot)
		*steps |= OTPUP_STEP_GOLDEN;

	*steps |= OTPUP_STEP_REPROG_ECC | OTPUP_STEP_ECC_ENABLE;

	return 0;
}

/* Same magic/SOC/checksum checks "otp prog" makes, run before any OTP write */
static const struct otpup_header *otpup_image_check(phys_addr_t addr, const char *name)
{
	const struct otpup_header *hdr;
	u8 digest[SHA384_SUM_LEN];
	u32 size;

	printf("otp_upgrade: checking %s image @ 0x%llx\n", name, (unsigned long long)addr);

	hdr = map_sysmem(addr, sizeof(*hdr));
	if (memcmp(hdr->otp_magic, OTPUP_MAGIC, sizeof(OTPUP_MAGIC))) {
		otpup_err("no OTP image at 0x%llx (bad magic)", (unsigned long long)addr);
		return NULL;
	}

	if (hdr->soc_ver != OTPUP_SOC_AST2700A2) {
		otpup_err("%s image is not for AST2700-A2 (soc_ver %u)", name, hdr->soc_ver);
		return NULL;
	}

	/* The digest covers [0, size) and is stored within [0, size + SHA384_SUM_LEN) */
	size = OTPUP_IMAGE_SIZE(hdr->image_info);
	if (size < sizeof(*hdr) || hdr->checksum_offset > size) {
		otpup_err("%s image header is corrupt (size 0x%x, checksum offset 0x%x)",
			  name, size, hdr->checksum_offset);
		return NULL;
	}

	hdr = map_sysmem(addr, size + SHA384_SUM_LEN);
	sha384_csum_wd((const u8 *)hdr, size, digest, CHUNKSZ_SHA384);
	if (memcmp(digest, (const u8 *)hdr + hdr->checksum_offset, SHA384_SUM_LEN)) {
		otpup_err("%s image checksum is invalid", name);
		return NULL;
	}

	return hdr;
}

/*
 * The image's OTPCAL region, or NULL if it has none, it is the wrong size,
 * or it is not inside the checksummed part of the image
 */
static const u16 *otpup_image_cptra(const struct otpup_header *hdr)
{
	u32 size = OTPUP_REGION_SIZE(hdr->cptra_info);
	u32 offset = OTPUP_REGION_OFFSET(hdr->cptra_info);

	if (!(hdr->image_info & OTPUP_INC_CALIPTRA) ||
	    size != OTPUP_CAL_WORDS * sizeof(u16) ||
	    offset < sizeof(*hdr) || (offset & 1) ||
	    offset + size > OTPUP_IMAGE_SIZE(hdr->image_info))
		return NULL;

	return (const u16 *)((const u8 *)hdr + offset);
}

static int otpup_check_vkh_image(phys_addr_t addr, const u16 **vkh)
{
	const struct otpup_header *hdr;
	const u16 *cptra;
	u32 prefix;

	hdr = otpup_image_check(addr, "vendor key hash");
	if (!hdr)
		return -EINVAL;

	cptra = otpup_image_cptra(hdr);
	if (!cptra) {
		otpup_err("vendor key hash image has no valid OTPCAL region");
		return -EINVAL;
	}

	/* Same word order as otp_print_hsm_info() */
	prefix = ((u32)be16_to_cpu(cptra[OTPUP_CAL_VKH_OFFSET]) << 16) |
		 be16_to_cpu(cptra[OTPUP_CAL_VKH_OFFSET + 1]);
	if (prefix != OTPUP_VKH_SINGLE_HSM) {
		otpup_err("vendor key hash image holds %08x..., expected the Single-HSM hash %08x...",
			  prefix, OTPUP_VKH_SINGLE_HSM);
		return -EINVAL;
	}

	*vkh = &cptra[OTPUP_CAL_VKH_OFFSET];

	return 0;
}

/*
 * OTPCAL is per-HSM and is either already on the chip or written by the
 * vendor key hash step, so a golden image must not carry any of it - "otp
 * prog" would otherwise try to burn it over the chip's own OTPCAL.
 */
static int otpup_check_golden_image(phys_addr_t addr)
{
	const struct otpup_header *hdr;
	const u16 *cptra;

	hdr = otpup_image_check(addr, "golden");
	if (!hdr)
		return -EINVAL;

	if (!(hdr->image_info & OTPUP_INC_CALIPTRA))
		return 0;

	cptra = otpup_image_cptra(hdr);
	if (!cptra) {
		otpup_err("golden image has a malformed OTPCAL region");
		return -EINVAL;
	}

	for (int i = 0; i < OTPUP_CAL_WORDS; i++) {
		if (cptra[i]) {
			otpup_err("golden image carries OTPCAL data (word 0x%x=0x%04x)",
				  i, cptra[i]);
			return -EINVAL;
		}
	}

	return 0;
}

static int otpup_run(int step, const char *cmd)
{
	printf("\n" OTPUP_YELLOW "otp_upgrade: step %d: %s" OTPUP_RESET "\n", step, cmd);

	return run_command(cmd, 0);
}

static int do_otp_upgrade(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	char *const drv_argv[] = { "otp", "0" };
	const char *vkh_cmd = "otp 0 prog o cptra " __stringify(OTPUP_VKH_IMAGE_ADDR);
	const char *golden_cmd = "otp 0 prog o " __stringify(OTPUP_GOLDEN_IMAGE_ADDR);
	const char *reprog_cmd = "otp 0 reprog_ecc o";
	const char *ecc_cmd = "otp 0 ecc enable o";
	struct otpup_state st;
	const u16 *image_vkh = NULL;
	u16 otp_vkh[OTPUP_CAL_VKH_WORDS];
	const char *why = NULL;
	u32 steps;
	int step = 0;

	if (argc != 1)
		return CMD_RET_USAGE;

	if (!otpup_is_ast2700_a2()) {
		otpup_err("only AST2700-A2 is supported");
		return CMD_RET_FAILURE;
	}

	if (do_driver_init(ARRAY_SIZE(drv_argv), drv_argv) || otpup_read_state(&st))
		return CMD_RET_FAILURE;
	st.golden_this_boot = otpup_golden_done;

	otpup_print_state(&st);

	if (otpup_plan(&st, &steps, &why)) {
		otpup_err("unsupported chip state - %s. Nothing was programmed.", why);
		return CMD_RET_FAILURE;
	}

	/* otpup_plan() already said why */
	if (!steps)
		return CMD_RET_SUCCESS;

	printf("otp_upgrade: plan\n");
	if (steps & OTPUP_STEP_VKH)
		printf("  step %d: %s  (single-HSM vendor key hash)\n", ++step, vkh_cmd);
	if (steps & OTPUP_STEP_GOLDEN)
		printf("  step %d: %s  (OTP golden image)\n", ++step, golden_cmd);
	if (steps & OTPUP_STEP_REPROG_ECC)
		printf("  step %d: %s\n", ++step, reprog_cmd);
	if (steps & OTPUP_STEP_ECC_ENABLE)
		printf("  step %d: %s\n", ++step, ecc_cmd);
	printf("  step %d: AC cycle or SRST#\n", ++step);

	/* Validate every image the plan uses before the first OTP write */
	if ((steps & OTPUP_STEP_VKH) &&
	    otpup_check_vkh_image(OTPUP_VKH_IMAGE_ADDR, &image_vkh))
		return CMD_RET_FAILURE;
	if ((steps & OTPUP_STEP_GOLDEN) && otpup_check_golden_image(OTPUP_GOLDEN_IMAGE_ADDR))
		return CMD_RET_FAILURE;

	printf("WARNING: OTP writes are permanent and cannot be undone, and \"ecc enable\" forces\n"
	       "global ECC on for good.\n");
	printf("type \"YES\" (no quotes) to continue:\n");
	if (!confirm_yesno()) {
		printf("Aborting\n");
		return CMD_RET_FAILURE;
	}

	step = 0;

	if (steps & OTPUP_STEP_VKH) {
		if (otpup_run(++step, vkh_cmd))
			goto fail;

		/* "otp prog" does not read back what it burned */
		if (otp_read_multi(OTPUP_CAL_START + OTPUP_CAL_VKH_OFFSET, otp_vkh,
				   OTPUP_CAL_VKH_WORDS) ||
		    memcmp(otp_vkh, image_vkh, sizeof(otp_vkh))) {
			otpup_err("vendor key hash readback does not match the image");
			goto fail;
		}
	}

	if (steps & OTPUP_STEP_GOLDEN) {
		if (otpup_run(++step, golden_cmd))
			goto fail;
		otpup_golden_done = true;
	}

	if ((steps & OTPUP_STEP_REPROG_ECC) && otpup_run(++step, reprog_cmd))
		goto fail;

	if ((steps & OTPUP_STEP_ECC_ENABLE) && otpup_run(++step, ecc_cmd))
		goto fail;

	printf("\n" OTPUP_GREEN "otp_upgrade: done - AC cycle or SRST# now, then run \"otp_upgrade\" again to confirm"
	       OTPUP_RESET "\n");

	return CMD_RET_SUCCESS;

fail:
	otpup_err("step %d failed - stopped, later steps were not run", step);
	return CMD_RET_FAILURE;
}

U_BOOT_CMD(otp_upgrade, 1, 0, do_otp_upgrade,
	   "bring an AST2700-A2 chip's OTP up to the final provisioning state",
	   "\n"
	   "  Reads OTPCAL, the ROM patch version (SCU1_180) and the global ECC fuse,\n"
	   "  then, after a \"type YES\" confirm, runs only the steps the chip still\n"
	   "  needs:\n"
	   "\n"
	   "    OTPCAL           ROM patch  Global ECC  Steps\n"
	   "    vendor key hash  v9         on          none\n"
	   "    vendor key hash  v9         off         3, 4\n"
	   "    vendor key hash  none       off         2, 3, 4\n"
	   "    blank            none       off         1, 2, 3, 4\n"
	   "\n"
	   "    1. otp 0 prog o cptra " __stringify(OTPUP_VKH_IMAGE_ADDR)
	   "  (single-HSM vendor key hash)\n"
	   "    2. otp 0 prog o " __stringify(OTPUP_GOLDEN_IMAGE_ADDR)
	   "        (OTP golden image)\n"
	   "    3. otp 0 reprog_ecc o\n"
	   "    4. otp 0 ecc enable o\n"
	   "\n"
	   "  followed by an AC cycle or SRST#. If global ECC was burned in this\n"
	   "  boot, it only reports that the reset is still needed. Any other state\n"
	   "  is reported and nothing is written.\n"
);
