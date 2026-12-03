// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright 2023 Aspeed Technology Inc.
 */

#include <stdlib.h>
#include <ansi.h>
#include <common.h>
#include <console.h>
#include <bootretry.h>
#include <cli.h>
#include <command.h>
#include <console.h>
#include <malloc.h>
#include <inttypes.h>
#include <mapmem.h>
#include <asm/io.h>
#include <linux/compiler.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <u-boot/sha256.h>
#include <u-boot/sha512.h>
#include <u-boot/rsa.h>
#include <u-boot/rsa-mod-exp.h>
#include <dm.h>
#include <misc.h>
#include <asm/arch/otp_ast2700.h>
#include <display_options.h>
#include <u-boot/otp_ipc.h>
#include "otp_info_ast2700.h"

DECLARE_GLOBAL_DATA_PTR;

enum otp_region {
	OTP_REGION_ROM,
	OTP_REGION_RBP,
	OTP_REGION_CONF,
	OTP_REGION_STRAP,
	OTP_REGION_STRAP_EXT,
	OTP_REGION_STRAP_EXT_VLD,
	OTP_REGION_USER,
	OTP_REGION_SECURE,
	OTP_REGION_CALIPTRA,
	OTP_REGION_PUF,
};

/*
 * Whether to mirror OTPSTRAP's write-protect words and XOR'd effective
 * value into the RBP shadow (OTPRBP_STRAP_*_BK) when burning strap
 * write-protect bits. AUTO follows the running ROM patch version (see
 * otp_rom_patch_has_strap_shadow()); ON/OFF let "otp pb strap-pro" force
 * either path for testing.
 */
enum otp_strap_shadow_opt {
	OTP_STRAP_SHADOW_AUTO = 0,
	OTP_STRAP_SHADOW_ON,
	OTP_STRAP_SHADOW_OFF,
};

enum otp_status {
	OTP_FAILURE = -2,
	OTP_USAGE = -1,
	OTP_SUCCESS = 0,
	OTP_PROG_SKIP,
};

#define OTP_VER				"2.1.0"

#define ANSI_COLOR_RED			"\e[31m"
#define ANSI_COLOR_BRIGHT_RED		"\e[91m"
#define ANSI_COLOR_GREEN		"\e[32m"
#define ANSI_COLOR_YELLOW		"\e[33m"
#define ANSI_COLOR_CYAN			"\e[36m"
#define ANSI_COLOR_BOLD			"\e[1m"

/* Error/usage diagnostics in bright red, to stand out from normal command output. */
#define otp_err(fmt, ...) \
	printf(ANSI_COLOR_BRIGHT_RED fmt ANSI_COLOR_RESET "\n", ##__VA_ARGS__)

#define OTP_AST2700_A0			0
#define OTP_AST2700_A1			1
#define OTP_AST2700_A2			2

#define ID0_AST2700A0			0x06000003
#define ID1_AST2700A0			0x06000003
#define ID0_AST2750A1			0x06010003
#define ID1_AST2750A1			0x06010003
#define ID0_AST2700A1			0x06010103
#define ID1_AST2700A1			0x06010103
#define ID0_AST2720A1			0x06010203
#define ID1_AST2720A1			0x06010203
#define ID0_AST2750A2			0x06020003
#define ID1_AST2750A2			0x06020003
#define ID0_AST2700A2			0x06020103
#define ID1_AST2700A2			0x06020103
#define ID0_AST2720A2			0x06020203
#define ID1_AST2720A2			0x06020203

#define SOC_AST2700A0			8
#define SOC_AST2700A1			9
#define SOC_AST2700A2			10

/* OTP memory address from 0x0~0x2000. (unit: Single Word 16-bits) */
/* ----  0x0  -----
 *       ROM
 * ---- 0x3e0 -----
 *       RBP
 * ---- 0x400 -----
 *      CONF
 * ---- 0x420 -----
 *      STRAP
 * ---- 0x430 -----
 *    STRAP EXT
 * ---- 0x440 -----
 *   User Region
 * ---- 0x1000 ----
 *  Secure Region
 * ---- 0x1c00 ----
 *     Caliptra
 * ---- 0x1f80 ----
 *      SW PUF
 * ---- 0x1fc0 ----
 *      HW PUF
 * ---- 0x2000 ----
 */
#define ROM_REGION_START_ADDR		0x0
#define ROM_REGION_END_ADDR		0x3e0
#define RBP_REGION_START_ADDR		ROM_REGION_END_ADDR
#define RBP_REGION_END_ADDR		0x400
#define CONF_REGION_START_ADDR		RBP_REGION_END_ADDR
#define CONF_REGION_END_ADDR		0x420
#define STRAP_REGION_START_ADDR		CONF_REGION_END_ADDR
#define STRAP_REGION_END_ADDR		0x430
#define STRAPEXT_REGION_START_ADDR	STRAP_REGION_END_ADDR
#define STRAPEXT_REGION_END_ADDR	0x440
#define USER_REGION_START_ADDR		STRAPEXT_REGION_END_ADDR
#define USER_REGION_END_ADDR		0x1000
/* within USER: [START, ROMPATCH_START) is user data, [ROMPATCH_START, END) is rom patch */
#define USER_REGION_ROMPATCH_START_ADDR	0x6c0
#define SEC_REGION_START_ADDR		USER_REGION_END_ADDR
#define SEC_REGION_END_ADDR		0x1c00
#define CAL_REGION_START_ADDR		SEC_REGION_END_ADDR
#define CAL_REGION_END_ADDR		0x1f80
#define SW_PUF_REGION_START_ADDR	CAL_REGION_END_ADDR
#define SW_PUF_REGION_END_ADDR		0x1fa0
#define HW_PUF_REGION_START_ADDR	SW_PUF_REGION_END_ADDR
#define HW_PUF_REGION_END_ADDR		0x2000

#define OTP_MEM_ADDR_MAX		HW_PUF_REGION_START_ADDR
#define OTP_ROM_REGION_SIZE		(ROM_REGION_END_ADDR - ROM_REGION_START_ADDR)
#define OTP_RBP_REGION_SIZE		(RBP_REGION_END_ADDR - RBP_REGION_START_ADDR)
#define OTP_CONF_REGION_SIZE		(CONF_REGION_END_ADDR - CONF_REGION_START_ADDR)
#define OTP_STRAP_REGION_SIZE		(STRAP_REGION_END_ADDR - STRAP_REGION_START_ADDR - 4)
#define OTP_STRAP_EXT_REGION_SIZE	(STRAPEXT_REGION_END_ADDR - STRAPEXT_REGION_START_ADDR)
#define OTP_USER_REGION_SIZE		(USER_REGION_END_ADDR - USER_REGION_START_ADDR)
#define OTP_SEC_REGION_SIZE		(SEC_REGION_END_ADDR - SEC_REGION_START_ADDR)
#define OTP_CAL_REGION_SIZE		(CAL_REGION_END_ADDR - CAL_REGION_START_ADDR)
#define OTP_PUF_REGION_SIZE		(HW_PUF_REGION_END_ADDR - SW_PUF_REGION_START_ADDR)
#define OTP_SWPUF_REGION_SIZE		(SW_PUF_REGION_END_ADDR - SW_PUF_REGION_START_ADDR)

/*
 * Dynamic region-protect registers (see GET_REGION_PROTECT): each field of
 * struct otp_region_protect is LOCK(bit31)/WEN(bits 15:8, one per
 * master)/REN(bits 7:0), except .puf which has its own 3-bit lock-only
 * layout. The underlying OTPMISCREG offsets are the driver's own business -
 * this layer only ever sees the named fields.
 */
#define OTP_PROT_LOCK_BIT		BIT(31)
#define OTP_PROT_WEN_MASK		0xff00
#define OTP_PROT_REN_MASK		0xff

/* secure/usr/caliptra *_range fields: bits31:16=size, bits15:0=start offset (OTP words) */
#define OTP_PROT_RANGE_SIZE(range)	(((range) >> 16) & 0xffff)
#define OTP_PROT_RANGE_START(range)	((range) & 0xffff)

/*
 * rom_patch/otpcfg/otpstrap/strap_ext have no *_RANGE register - unlike
 * secure/usr/caliptra, their address window is fixed in hardware, not
 * runtime-configurable. Synthesizes a range value in the same encoding so
 * otp_print_protect_row() can print them the same way.
 */
static inline u32 otp_prot_fixed_range(u32 start, u32 end)
{
	return ((end - start) << 16) | start;
}

/*
 * RBP has no *_RANGE register like secure/usr/caliptra - these are its own
 * fixed per-field word sub-ranges instead, used only for otp_prot_fixed_range()
 * in otp_print_protect_info().
 */
#define RBP_SOC_KEYRETIRE_START		RBP_REGION_START_ADDR
#define RBP_SOC_KEYRETIRE_END		(RBP_REGION_START_ADDR + 2)
#define RBP_CALIP_KEYRETIRE_START	(RBP_REGION_START_ADDR + 3)
#define RBP_CALIP_KEYRETIRE_END	(RBP_REGION_START_ADDR + 4)
#define RBP_SOC_SVN_START		(RBP_REGION_START_ADDR + 4)
#define RBP_SOC_SVN_END			(RBP_REGION_START_ADDR + 8)
#define RBP_CALIP_SVN_START		(RBP_REGION_START_ADDR + 8)
#define RBP_CALIP_SVN_END		(RBP_REGION_START_ADDR + 0x12)

#define OTP_PROT_SW_PUF_RLOCK_BIT	BIT(8)
#define OTP_PROT_HW_PUF_RLOCK_BIT	BIT(4)
#define OTP_PROT_HW_PUF_WLOCK_BIT	BIT(1)
#define OTP_PROT_SW_PUF_WLOCK_BIT	BIT(0)

/* OTPRBP */
#define OTPRBP0_ADDR			OTPRBP_START_ADDR
#define OTPRBP1_ADDR			0x1
#define OTPRBP2_ADDR			0x2
#define OTPRBP3_ADDR			0x3
#define OTPRBP4_ADDR			0x4
#define OTPRBP8_ADDR			0x8
#define OTPRBP10_ADDR			0xa
#define OTPRBP18_ADDR			0x12

#define SOC_ECC_KEY_RETIRE		OTPRBP0_ADDR
#define SOC_LMS_KEY_RETIRE		OTPRBP1_ADDR
#define CAL_OWN_KEY_RETURE		OTPRBP3_ADDR
#define SOC_HW_SVN_ADDR			OTPRBP4_ADDR
#define CAL_FMC_HW_SVN_ADDR		OTPRBP8_ADDR
#define CAL_RT_HW_SVN_ADDR		OTPRBP10_ADDR
#define CAL_MANU_ECC_KEY_MASK		OTPRBP18_ADDR

/*
 * OTPSTRAP shadow (backup) words, in the RBP region - added by ROM patches
 * newer than v9, see patch_otpstrap_init() in bootmcu_a2's
 * rom_patch_3_payload.c. At boot, the ROM patch halts if
 * OTPSTRAP_WR_PROT_LSB/MSB (STRAP words 0/1, OTP 0x420/0x421) don't exactly
 * match their backup here, so the two must always be burned to the same
 * value together. The value backup is a snapshot of the XOR'd effective
 * OTPSTRAP value (see otp_strap_status()), OR'd into
 * SCU0_HWSTRAP/SCU1_HWSTRAP1 at boot as a strap recovery path.
 */
#define OTPRBP_STRAP_WR_PROT_LSB_BK	0x19
#define OTPRBP_STRAP_WR_PROT_MSB_BK	0x1a
#define OTPRBP_STRAP_LSB_BK		0x1b
#define OTPRBP_STRAP_MSB_BK		0x1c

#define OTP_DEVICE_NAME_0		"otp@14c07000"
#define OTP_DEVICE_NAME_1		"otp@30c07000"

#define OTP_MAGIC			"SOCOTP"
#define CHECKSUM_LEN			48
#define OTP_INC_ROM			BIT(31)
#define OTP_INC_RBP			BIT(30)
#define OTP_INC_CONFIG			BIT(29)
#define OTP_INC_STRAP			BIT(28)
#define OTP_INC_STRAP_EXT		BIT(27)
#define OTP_INC_SECURE			BIT(26)
#define OTP_INC_CALIPTRA		BIT(25)
#define OTP_INC_USER			BIT(24)
#define OTP_REGION_SIZE(info)		(((info) >> 16) & 0xffff)
#define OTP_REGION_OFFSET(info)		((info) & 0xffff)
#define OTP_IMAGE_SIZE(info)		((info) & 0xffff)

/* OTP key header format */
#define OTP_KH_NUM			80
#define OTP_KH_KEY_ID(kh)		((kh) & 0xf)
#define OTP_KH_KEY_TYPE(kh)		(((kh) >> 4) & 0x3f)	/* bits 4~9: SOC types 1~6, OEM types 0x08~0x38 */
#define OTP_KH_LAST(kh)			(((kh) >> 15) & 0x1)
#define OTP_KH_OFFSET(kh)		(((kh) >> 16) & 0xfff)

struct otp_header {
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

struct otpstrap_status {
	int value;
	int option_value[6];
	int remain_times;
	int writeable_option;
	int protected;
};

union otp_pro_sts {
	u32 value;
	struct {
		char r_prot_strap_ext : 1;
		char r_prot_rom : 1;
		char r_prot_conf : 1;
		char r_prot_strap : 1;
		char w_prot_strap_ext : 1;
		char w_prot_rom : 1;
		char w_prot_conf : 1;
		char w_prot_strap : 1;
		char retire_option : 1;
		char en_sec_boot : 1;
		char w_prot_rbp : 1;
		char r_prot_cal : 1;
		char w_prot_cal : 1;
		char dis_otp_bist : 1;
		char w_prot_puf : 1;
		char mem_lock : 1;
	} fields;
};

struct otp_info_cb {
	int version;
	char ver_name[3];
	const struct otprbp_info *rbp_info;
	int rbp_info_len;
	const struct otpconf_info *conf_info;
	int conf_info_len;
	const struct otpstrap_info *strap_info;
	int strap_info_len;
	const struct otpstrap_ext_info *strap_ext_info;
	int strap_ext_info_len;
	const struct otpcal_info *cal_info;
	int cal_info_len;
	const struct otpkey_type *key_info;
	int key_info_len;
	union otp_pro_sts pro_sts;
};

static struct otp_info_cb info_cb;

struct otp_image_layout {
	int rom_length;
	int rbp_length;
	int conf_length;
	int strap_length;
	int strap_ext_length;
	int secure_length;
	int cptra_length;
	int user_length;
	u8 *rom;
	u8 *rbp;
	u8 *conf;
	u8 *strap;
	u8 *strap_ext;
	u8 *secure;
	u8 *cptra;
	u8 *user;
};

struct udevice *otp_dev;

static u32 chip_version(void)
{
	u32 revid0, revid1;

	revid0 = readl((u8 *)ASPEED_CPU_REVISION_ID);
	revid1 = readl((u8 *)ASPEED_IO_REVISION_ID);

	if (revid0 == ID0_AST2700A0 && revid1 == ID1_AST2700A0) {
		/* AST2700-A0 */
		return OTP_AST2700_A0;
	} else if ((revid0 == ID0_AST2700A1 && revid1 == ID1_AST2700A1) ||
		   (revid0 == ID0_AST2750A1 && revid1 == ID1_AST2750A1) ||
		   (revid0 == ID0_AST2720A1 && revid1 == ID1_AST2720A1)) {
		/* AST2700-A1 */
		return OTP_AST2700_A1;
	} else if ((revid0 == ID0_AST2700A2 || revid1 == ID1_AST2700A2) ||
		   (revid0 == ID0_AST2750A2 || revid1 == ID1_AST2750A2) ||
		   (revid0 == ID0_AST2720A2 || revid1 == ID1_AST2720A2)) {
		/* AST2700-A2 */
		return OTP_AST2700_A2;
	}

	return OTP_FAILURE;
}

static void buf_print(u8 *buf, int len)
{
	int i;

	printf("      00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F\n");
	for (i = 0; i < len; i++) {
		if (i % 16 == 0)
			printf("%04X: ", i);
		printf("%02X ", buf[i]);
		if ((i + 1) % 16 == 0)
			printf("\n");
	}
	printf("\n");
}

/*
 * Native OTP controller access takes priority; this only ever returns true
 * when CONFIG_ASPEED_OTP_IPC is enabled AND do_driver_init() already tried
 * and failed to bind the local OTP device (otp_dev left NULL), e.g. because
 * OTP ownership is locked to the BootMCU (master protection).
 */
static bool otp_use_ipc(void)
{
	return IS_ENABLED(CONFIG_ASPEED_OTP_IPC) && !otp_dev;
}

static int otp_read(u32 offset, u16 *data)
{
	if (otp_use_ipc())
		return otp_ipc_read(offset, 1, data);

	return misc_read(otp_dev, offset, data, 1);
}

static int otp_prog(u32 offset, u16 data)
{
	if (otp_use_ipc())
		return otp_ipc_program(offset, 1, &data);

	return misc_write(otp_dev, offset, &data, 1);
}

static int otp_prog_multi(u32 offset, u16 *data, int num)
{
	if (otp_use_ipc())
		return otp_ipc_program(offset, num, data);

	return misc_write(otp_dev, offset, data, num);
}

static int otp_read_rom(u32 offset, u16 *data)
{
	return otp_read(offset + ROM_REGION_START_ADDR, data);
}

static int otp_read_rbp(u32 offset, u16 *data)
{
	return otp_read(offset + RBP_REGION_START_ADDR, data);
}

static int otp_read_conf(u32 offset, u16 *data)
{
	return otp_read(offset + CONF_REGION_START_ADDR, data);
}

static int otp_read_strap(u32 offset, u16 *data)
{
	return otp_read(offset + STRAP_REGION_START_ADDR, data);
}

static int otp_read_strap_ext(u32 offset, u16 *data)
{
	return otp_read(offset + STRAPEXT_REGION_START_ADDR, data);
}

static int otp_read_strap_ext_vld(u32 offset, u16 *data)
{
	return otp_read(offset + STRAPEXT_REGION_START_ADDR + 0x8, data);
}

static int otp_read_data(u32 offset, u16 *data)
{
	return otp_read(offset + USER_REGION_START_ADDR, data);
}

static int otp_read_secure(u32 offset, u16 *data)
{
	return otp_read(offset + SEC_REGION_START_ADDR, data);
}

/*
 * Bulk read starting at absolute OTP address addr. Native access has no
 * per-call size limit; the IPC mailbox message does, so chunk at
 * OTP_IPC_READ_MAX_WORDS there to keep round-trips to a minimum.
 */
int otp_read_multi(u32 addr, u16 *data, int num)
{
	int chunk;
	int ret;

	if (!otp_use_ipc())
		return misc_read(otp_dev, addr, data, num);

	while (num > 0) {
		chunk = num > OTP_IPC_READ_MAX_WORDS ? OTP_IPC_READ_MAX_WORDS : num;

		ret = otp_ipc_read(addr, chunk, data);
		if (ret)
			return ret;

		addr += chunk;
		data += chunk;
		num -= chunk;
	}

	return 0;
}

static int otp_read_secure_multi(u32 offset, u16 *data, int num)
{
	return otp_read_multi(offset + SEC_REGION_START_ADDR, data, num);
}

static int otp_read_cptra(u32 offset, u16 *data)
{
	return otp_read(offset + CAL_REGION_START_ADDR, data);
}

static int otp_print_rom(u32 offset, int w_count)
{
	int range = OTP_ROM_REGION_SIZE;
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	printf("ROM_REGION: 0x%x~0x%x\n", offset, offset + w_count);
	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(ROM_REGION_START_ADDR + i, &ret[0]);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		if (i % 8 == 0)
			printf("\n%03X: %04X ", i * 2, ret[0]);
		else
			printf("%04X ", ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_rbp(u32 offset, int w_count)
{
	int range = OTP_RBP_REGION_SIZE;
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(RBP_REGION_START_ADDR + i, ret);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		printf("OTPRBP0x%X: 0x%04X\n", i, ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_conf(u32 offset, int w_count)
{
	int range = OTP_CONF_REGION_SIZE;
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(CONF_REGION_START_ADDR + i, ret);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		printf("OTPCFG0x%X: 0x%04X\n", i, ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_strap(u32 offset, int w_count)
{
	int range = 12;	/* 32-bit * 6 / 16 (per word) */
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(STRAP_REGION_START_ADDR + 2 + i, ret);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		printf("OTPSTRAP0x%X: 0x%04X\n", i, ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_strap_pro(u32 offset, int w_count)
{
	int range = 2;	/* 32-bit / 16 (per word) */
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(STRAP_REGION_START_ADDR + i, ret);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		printf("OTPSTRAP_PRO0x%X: 0x%04X\n", i, ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_strap_ext(u32 offset, int w_count)
{
	int range = (OTP_STRAP_EXT_REGION_SIZE) / 2;
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(STRAPEXT_REGION_START_ADDR + i, ret);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		printf("OTPSTRAPEXT0x%X: 0x%04X\n", i, ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_strap_ext_valid(u32 offset, int w_count)
{
	int range = (OTP_STRAP_EXT_REGION_SIZE) / 2;
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(STRAPEXT_REGION_START_ADDR + 0x8 + i, ret);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		printf("OTPSTRAPEXT_VLD0x%X: 0x%04X\n", i, ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_user_data(u32 offset, int w_count)
{
	int range = OTP_USER_REGION_SIZE;
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	printf("User Region: 0x%x~0x%x\n", offset, offset + w_count);
	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(USER_REGION_START_ADDR + i, &ret[0]);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		if (i % 8 == 0)
			printf("\n%03X: %04X ", i * 2, ret[0]);
		else
			printf("%04X ", ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_sec_data(u32 offset, int w_count)
{
	int range = OTP_SEC_REGION_SIZE;
	u16 ret;
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	printf("Secure Region: 0x%x~0x%x\n", offset, offset + w_count);
	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(SEC_REGION_START_ADDR + i, &ret);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		if (i % 8 == 0)
			printf("\n%03X: %04X ", i * 2, ret);
		else
			printf("%04X ", ret);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_cptra(u32 offset, int w_count)
{
	int range = OTP_CAL_REGION_SIZE;
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	printf("Caliptra Region: 0x%x~0x%x\n", offset, offset + w_count);
	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(CAL_REGION_START_ADDR + i, &ret[0]);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		if (i % 8 == 0)
			printf("\n%03X: %04X ", i * 2, ret[0]);
		else
			printf("%04X ", ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

static int otp_print_puf(u32 offset, int w_count)
{
	int range = OTP_PUF_REGION_SIZE;
	u16 ret[1];
	int rc;

	if (w_count < 0)
		w_count = range - offset;

	if (offset + w_count > range) {
		otp_err("offset+count 0x%x exceeds region size 0x%x", offset + w_count, range);
		return OTP_USAGE;
	}

	printf("PUF: 0x%x~0x%x\n", offset, offset + w_count);
	for (int i = offset; i < offset + w_count; i++) {
		rc = otp_read(SW_PUF_REGION_START_ADDR + i, &ret[0]);
		if (rc) {
			printf(ANSI_COLOR_RED "OTP read failed at word offset 0x%x, ret=%d"
			       ANSI_COLOR_RESET "\n", i, rc);
			return rc;
		}

		if (i % 8 == 0)
			printf("\n%03X: %04X ", i * 2, ret[0]);
		else
			printf("%04X ", ret[0]);
	}
	printf("\n");

	return OTP_SUCCESS;
}

/*
 * Region boundaries for otp_print_all()'s dump, in address order. All start
 * addresses happen to be 16-byte (8-word) aligned, matching its row size, so
 * a region change always lands exactly on a row boundary.
 */
static const struct {
	const char *name;
	u32 start;
} otp_all_region_tbl[] = {
	{ "ROM",      ROM_REGION_START_ADDR },
	{ "RBP",      RBP_REGION_START_ADDR },
	{ "CONF",     CONF_REGION_START_ADDR },
	{ "STRAP",    STRAP_REGION_START_ADDR },
	{ "STRAPEXT", STRAPEXT_REGION_START_ADDR },
	{ "USER",     USER_REGION_START_ADDR },
	{ "SECURE",   SEC_REGION_START_ADDR },
	{ "CALIPTRA", CAL_REGION_START_ADDR },
	{ "SW_PUF",   SW_PUF_REGION_START_ADDR },
};

/*
 * Raw sequential dump of every OTP word except HW PUF (SOCOTP's one-way
 * cell-unique secret, not meant to ever be printed). All other regions are
 * laid out back-to-back from ROM_REGION_START_ADDR up to
 * HW_PUF_REGION_START_ADDR (== SW_PUF_REGION_END_ADDR), so a single flat
 * read covers ROM/RBP/CONF/STRAP/STRAPEXT/USER/SECURE/CALIPTRA/SW_PUF
 * without needing per-region dispatch.
 */
static int otp_print_all(void)
{
	u16 buf[8];
	u32 addr;
	int remaining, chunk;
	int rc;

	addr = ROM_REGION_START_ADDR;
	remaining = HW_PUF_REGION_START_ADDR - ROM_REGION_START_ADDR;

	printf("WordAddr  ByteAddr  Data\n");
	while (remaining > 0) {
		chunk = remaining > ARRAY_SIZE(buf) ? ARRAY_SIZE(buf) : remaining;

		for (int i = 0; i < ARRAY_SIZE(otp_all_region_tbl); i++) {
			if (addr == otp_all_region_tbl[i].start) {
				printf("-- %s --\n", otp_all_region_tbl[i].name);
				break;
			}
		}

		rc = otp_read_multi(addr, buf, chunk);
		if (rc) {
			printf("OTP read failed at word addr 0x%x\n", addr);
			return OTP_FAILURE;
		}

		printf("0x%04x    0x%04x   ", addr, addr * 2);
		for (int i = 0; i < chunk; i++)
			printf(" %04x", buf[i]);
		printf("\n");

		addr += chunk;
		remaining -= chunk;
	}

	return OTP_SUCCESS;
}

static int otp_prog_data(int mode, int otp_w_offset, int bit_offset,
			 int value, int nconfirm, bool debug)
{
	bool prog_multi = false;
	u32 prog_address;
	u16 data[8];
	u16 read[1];
	int ret = 0;
	int w_count;

	memset(data, 0, sizeof(data));

	switch (mode) {
	case OTP_REGION_ROM:
		otp_read_rom(otp_w_offset, read);
		prog_address = ROM_REGION_START_ADDR + otp_w_offset;
		if (debug)
			printf("Program OTPROM%d[0x%X] = 0x%x...\n", otp_w_offset,
			       bit_offset, value);
		break;
	case OTP_REGION_RBP:
		otp_read_rbp(otp_w_offset, read);

		if (otp_w_offset >= SOC_HW_SVN_ADDR && otp_w_offset < CAL_FMC_HW_SVN_ADDR) {
			prog_multi = true;
			w_count = 4;
			prog_address = RBP_REGION_START_ADDR + SOC_HW_SVN_ADDR;
			data[otp_w_offset - SOC_HW_SVN_ADDR] = value << bit_offset;

		} else if (otp_w_offset >= CAL_FMC_HW_SVN_ADDR && otp_w_offset < CAL_RT_HW_SVN_ADDR) {
			prog_multi = true;
			w_count = 2;
			prog_address = RBP_REGION_START_ADDR + CAL_FMC_HW_SVN_ADDR;
			data[otp_w_offset - CAL_FMC_HW_SVN_ADDR] = value << bit_offset;

		} else if (otp_w_offset >= CAL_RT_HW_SVN_ADDR && otp_w_offset < CAL_MANU_ECC_KEY_MASK) {
			prog_multi = true;
			w_count = 8;
			prog_address = RBP_REGION_START_ADDR + CAL_RT_HW_SVN_ADDR;
			data[otp_w_offset - CAL_RT_HW_SVN_ADDR] = value << bit_offset;

		} else {
			prog_address = RBP_REGION_START_ADDR + otp_w_offset;
		}

		if (debug)
			printf("Program OTPRBP%d[0x%X] = 0x%x...\n", otp_w_offset,
			       bit_offset, value);

		if (prog_multi && debug) {
			printf("Program OTPRBP%d = ", prog_address - RBP_REGION_START_ADDR);
			for (int i = 0; i < w_count; i++)
				printf("0x%04x ", data[i]);
			printf("\n");
		}

		break;
	case OTP_REGION_CONF:
		otp_read_conf(otp_w_offset, read);
		prog_address = CONF_REGION_START_ADDR + otp_w_offset;
		if (debug)
			printf("Program OTPCFG%d[0x%X] = 0x%x...\n", otp_w_offset,
			       bit_offset, value);
		break;
	case OTP_REGION_STRAP:
		otp_read_strap(otp_w_offset, read);
		prog_address = STRAP_REGION_START_ADDR + otp_w_offset;
		if (debug)
			printf("Program OTPSTRAP%d[0x%X] = 0x%x...\n", otp_w_offset,
			       bit_offset, value);
		break;
	case OTP_REGION_STRAP_EXT:
		otp_read_strap_ext(otp_w_offset, read);
		prog_address = STRAPEXT_REGION_START_ADDR + otp_w_offset;
		if (debug)
			printf("Program OTPSTRAPEXT%d[0x%X] = 0x%x...\n", otp_w_offset,
			       bit_offset, value);
		break;
	case OTP_REGION_STRAP_EXT_VLD:
		otp_read_strap_ext_vld(otp_w_offset, read);
		prog_address = STRAPEXT_REGION_START_ADDR + 0x8 + otp_w_offset;
		if (debug)
			printf("Program OTPSTRAPEXT_VLD%d[0x%X] = 0x%x...\n", otp_w_offset,
			       bit_offset, value);
		break;
	case OTP_REGION_USER:
		otp_read_data(otp_w_offset, read);
		prog_address = USER_REGION_START_ADDR + otp_w_offset;
		if (debug)
			printf("Program OTPDATA%d[0x%X] = 0x%x...\n", otp_w_offset,
			       bit_offset, value);
		break;
	case OTP_REGION_SECURE:
		otp_read_secure(otp_w_offset, read);
		prog_address = SEC_REGION_START_ADDR + otp_w_offset;
		if (debug)
			printf("Program OTPSEC%d[0x%X] = 0x%x...\n", otp_w_offset,
			       bit_offset, value);
		break;
	case OTP_REGION_CALIPTRA:
		otp_read_cptra(otp_w_offset, read);
		prog_address = CAL_REGION_START_ADDR + otp_w_offset;
		if (debug)
			printf("Program OTPCAL%d[0x%X] = 0x%x...\n", otp_w_offset,
			       bit_offset, value);
		break;
	default:
		printf("mode 0x%x is not supported\n", mode);
		return OTP_FAILURE;
	}

	if (!nconfirm) {
		printf("type \"YES\" (no quotes) to continue:\n");
		if (!confirm_yesno()) {
			printf(" Aborting\n");
			return OTP_FAILURE;
		}
	}

	if (prog_multi) {
		ret = otp_prog_multi(prog_address, data, w_count);
	} else {
		value = value << bit_offset;
		ret = otp_prog(prog_address, value);
	}

	if (ret) {
		printf("OTP cannot be programmed\n");
		printf("FAILURE\n");
		return OTP_FAILURE;
	}

	if (debug)
		printf("SUCCESS\n");

	return OTP_SUCCESS;
}

static void otp_strap_status(struct otpstrap_status *otpstrap)
{
	int strap_start, strap_end;
	u16 data[2];
	int ret;

	/* Initial otpstrap */
	for (int i = 0; i < 32; i++) {
		otpstrap[i].value = 0;
		otpstrap[i].remain_times = 6;
		otpstrap[i].writeable_option = -1;
		otpstrap[i].protected = 0;
	}

	/* Check OTP strap value */
	strap_start = 2;
	strap_end = 2 + 12;

	for (int i = strap_start; i < strap_end; i += 2) {
		int option = (i - strap_start) / 2;

		otp_read_strap(i, &data[0]);
		otp_read_strap(i + 1, &data[1]);

		for (int j = 0; j < 16; j++) {
			char bit_value = ((data[0] >> j) & 0x1);

			if (bit_value == 0 && otpstrap[j].writeable_option == -1)
				otpstrap[j].writeable_option = option;
			if (bit_value == 1)
				otpstrap[j].remain_times--;
			otpstrap[j].value ^= bit_value;
			otpstrap[j].option_value[option] = bit_value;
		}

		for (int j = 16; j < 32; j++) {
			char bit_value = ((data[1] >> (j - 16)) & 0x1);

			if (bit_value == 0 && otpstrap[j].writeable_option == -1)
				otpstrap[j].writeable_option = option;
			if (bit_value == 1)
				otpstrap[j].remain_times--;
			otpstrap[j].value ^= bit_value;
			otpstrap[j].option_value[option] = bit_value;
		}
	}

	/* Check OTP strap write protect */
	ret = otp_read_strap(0, &data[0]);
	ret += otp_read_strap(1, &data[1]);
	if (ret)
		printf("OTP read strap failed, ret=0x%x\n", ret);

	for (int j = 0; j < 16; j++) {
		if (((data[0] >> j) & 0x1) == 1)
			otpstrap[j].protected = 1;
	}

	for (int j = 16; j < 32; j++) {
		if (((data[1] >> (j - 16)) & 0x1) == 1)
			otpstrap[j].protected = 1;
	}

#ifdef DEBUG
	for (int i = 0; i < 32; i++) {
		printf("otpstrap[%d]: value:%d, remain_times:%d, writeable_option:%d, protected:%d\n",
		       i, otpstrap[i].value, otpstrap[i].remain_times,
		       otpstrap[i].writeable_option, otpstrap[i].protected);

		printf("option_value: ");
		for (int j = 0; j < 6; j++)
			printf("%d ", otpstrap[i].option_value[j]);
		printf("\n");
	}
#endif
}

/*
 * Caliptra RBP fields with an aging-resilience backup elsewhere in the RBP
 * region (ROM patches newer than v9) - see OTPBRP_CPTRA_*_BK in bootmcu_a2's
 * otp_mem.h. Unlike OTPSTRAP's wr_prot shadow, these are plain 1->0
 * bit-flip recovery copies (OR'd with the primary on read) - no
 * consistency requirement, so there's nothing to compare, just a value to
 * show alongside the primary field's.
 */
static const struct {
	signed char primary_w_offset;
	signed char backup_w_offset;
} a2_rbp_shadow_map[] = {
	{ 3,  0x15 },	/* Caliptra Owner public key hash retire */
	{ 18, 0x16 },	/* Caliptra Manufacture ECC key mask */
	{ 19, 0x17 },	/* Caliptra Manufacture LMS key mask */
};

static int otp_rbp_shadow_offset(int primary_w_offset)
{
	for (int i = 0; i < ARRAY_SIZE(a2_rbp_shadow_map); i++) {
		if (a2_rbp_shadow_map[i].primary_w_offset == primary_w_offset)
			return a2_rbp_shadow_map[i].backup_w_offset;
	}

	return -1;
}

/* Defined later, alongside the rest of the ROM patch version helpers */
static bool otp_rom_patch_has_strap_shadow(void);

/*
 * Caliptra's currently selected manufacturing key index, computed by
 * hardware/firmware from the ECC/LMS key mask fuses above - always
 * readable regardless of ROM patch version, unlike the OTPSTRAP shadow.
 */
#define CAL_SELECTED_ECC_KEY_ADDR	0x100000858UL
#define CAL_SELECTED_LMS_KEY_ADDR	0x10000085cUL

/*
 * GET_RBP_INFO/struct otp_rbp_info's one field today (native ioctl or its
 * IPC equivalent) - more fields will join it later as struct otp_rbp_info
 * grows, same pattern as every other dual-path OTP getter in this file.
 */
static int otp_get_rbp_misc_info(u32 *caliptra_owner_key_id)
{
	struct otp_rbp_info info;
	int ret;

	if (otp_use_ipc())
		return otp_ipc_get_rbp_info(caliptra_owner_key_id);

	ret = misc_ioctl(otp_dev, GET_RBP_INFO, &info);
	if (!ret)
		*caliptra_owner_key_id = info.caliptra_owner_key_id;

	return ret;
}

static int otp_print_rbp_info(void)
{
	const struct otprbp_info *rbp_info = info_cb.rbp_info;
	u16 OTPRBP[OTP_RBP_REGION_SIZE];
	u32 w_offset;
	u32 length;
	u32 owner_key_id;
	int ret;
	bool shadow_feature;

	for (int i = 0; i < OTP_RBP_REGION_SIZE; i++) {
		ret = otp_read_rbp(i, &OTPRBP[i]);
		if (ret) {
			printf("OTP read rbp failed, ret=%d\n", ret);
			return ret;
		}
	}

	/* Same ROM-patch-version gate as OTPSTRAP's shadow - not strap-specific. */
	shadow_feature = otp_rom_patch_has_strap_shadow();

	printf("W     bit-length Description                               Value\n");
	printf("__________________________________________________________________________\n");
	for (int i = 0; i < info_cb.rbp_info_len; i++) {
		int backup_w_offset = -1;

		w_offset = rbp_info[i].w_offset;
		length = rbp_info[i].length;

		printf("0x%-4X", w_offset);
		printf("0x%-9X", length);
		printf("%-40s: ", rbp_info[i].information);

		for (int j = 0; j < (length + 15) / 16; j++)
			printf("0x%04x ", OTPRBP[w_offset + j]);
		printf("\n");

		if (shadow_feature)
			backup_w_offset = otp_rbp_shadow_offset(w_offset);
		if (backup_w_offset >= 0) {
			/*
			 * Same 3 printf() calls as the primary row above, just
			 * with the backup's own offset and a "(shadow)" label,
			 * so the value column lines up exactly either way.
			 */
			printf("0x%-4X", backup_w_offset);
			printf("0x%-9X", length);
			printf("%-40s: ", "  (shadow)");
			for (int j = 0; j < (length + 15) / 16; j++)
				printf("0x%04x ", OTPRBP[backup_w_offset + j]);
			printf("\n");
		}
	}

	printf("\nCaliptra selected manufacturing key:\n");
	printf("  ECC: 0x%x\n", readl((u8 *)CAL_SELECTED_ECC_KEY_ADDR));
	printf("  LMS: 0x%x\n", readl((u8 *)CAL_SELECTED_LMS_KEY_ADDR));

	ret = otp_get_rbp_misc_info(&owner_key_id);
	if (ret)
		otp_err("Failed to read Caliptra owner key id");
	else
		printf("Caliptra owner key id: 0x%x\n", owner_key_id);

	return OTP_SUCCESS;
}

/* Forward declarations: defined later, alongside the rest of the ECC-over-IPC plumbing */
int otp_ecc_get_status(int *status);
static int otp_get_ecc_policy(u32 region, u32 *ecc_en, u32 *ecc_supported);

static int otp_print_conf_info(void)
{
	const struct otpconf_info *conf_info = info_cb.conf_info;
	u16 OTPCFG[32];
	u32 mask;
	u32 w_offset;
	u32 bit_offset;
	u32 otp_value;
	int ret;
	int global_status;
	u32 region_ecc_en = 0, region_ecc_supported = 0;
	bool conf_ecc_active;

	for (int i = 0; i < 32; i++) {
		ret = otp_read_conf(i, &OTPCFG[i]);
		if (ret) {
			printf("OTP read conf failed, ret=%d\n", ret);
			return ret;
		}
	}

	/*
	 * OTPCFG's ECC enable is a single per-region switch (not per-word);
	 * once it's active, re-programming a word that already has any bit
	 * set risks corrupting its ECC parity, so flag that case per word
	 * below instead of waiting for a program attempt to fail.
	 */
	ret = otp_ecc_get_status(&global_status);
	if (ret) {
		printf("Failed to get global ECC status, ret=%d\n", ret);
		return ret;
	}

	ret = otp_get_ecc_policy(OTP_REGION_ID_CFG, &region_ecc_en, &region_ecc_supported);
	if (ret) {
		printf("Failed to get OTPCFG ECC policy, ret=%d\n", ret);
		return ret;
	}

	conf_ecc_active = region_ecc_supported &&
			   (global_status != OTP_ECC_GLOBAL_DISABLED || region_ecc_en);

	printf("OTPCFG ECC: %s%s" ANSI_COLOR_RESET "\n",
	       conf_ecc_active ? ANSI_COLOR_CYAN : ANSI_COLOR_GREEN,
	       conf_ecc_active ? "active" : "inactive");
	printf("W     BIT        Value       Description                                                              Program Status\n");
	printf("______________________________________________________________________________________________________________________________\n");
	for (int i = 0; i < info_cb.conf_info_len; i++) {
		char desc[80];
		bool must_not_prog;

		w_offset = conf_info[i].w_offset;
		bit_offset = conf_info[i].bit_offset;
		mask = BIT(conf_info[i].length) - 1;
		otp_value = (OTPCFG[w_offset] >> bit_offset) & mask;
		must_not_prog = conf_ecc_active && OTPCFG[w_offset] != 0;

		if (otp_value != conf_info[i].value &&
		    conf_info[i].value != OTP_REG_RESERVED &&
		    conf_info[i].value != OTP_REG_VALUE)
			continue;
		printf("0x%-4X", w_offset);

		if (conf_info[i].length == 1) {
			printf("0x%-9X", conf_info[i].bit_offset);
		} else {
			printf("0x%-2X:0x%-4X",
			       conf_info[i].bit_offset + conf_info[i].length - 1,
			       conf_info[i].bit_offset);
		}
		if (otp_value)
			printf(ANSI_COLOR_BOLD "0x%-10x" ANSI_COLOR_RESET, otp_value);
		else
			printf("0x%-10x", otp_value);

		if (conf_info[i].value == OTP_REG_RESERVED)
			snprintf(desc, sizeof(desc), "Reserved");
		else if (conf_info[i].value == OTP_REG_VALUE)
			snprintf(desc, sizeof(desc), conf_info[i].information, otp_value);
		else
			snprintf(desc, sizeof(desc), "%s", conf_info[i].information);
		printf("%-73s", desc);

		if (must_not_prog)
			printf(ANSI_COLOR_RED "DO NOT PROGRAM" ANSI_COLOR_RESET "\n");
		else
			printf(ANSI_COLOR_GREEN "OK" ANSI_COLOR_RESET "\n");
	}

	return OTP_SUCCESS;
}

/*
 * Reads OTPSTRAP's live write-protect words and its RBP shadow
 * (OTPRBP_STRAP_*_BK, ROM patches newer than v9). Returns false (all
 * outputs left at 0) if any of the four words fails to read.
 */
static bool otp_read_strap_shadow_status(u16 *wp_lsb, u16 *wp_msb,
					 u16 *bk_wp_lsb, u16 *bk_wp_msb,
					 u16 *bk_val_lsb, u16 *bk_val_msb)
{
	*wp_lsb = *wp_msb = *bk_wp_lsb = *bk_wp_msb = *bk_val_lsb = *bk_val_msb = 0;

	return !otp_read_strap(0, wp_lsb) && !otp_read_strap(1, wp_msb) &&
	       !otp_read_rbp(OTPRBP_STRAP_WR_PROT_LSB_BK, bk_wp_lsb) &&
	       !otp_read_rbp(OTPRBP_STRAP_WR_PROT_MSB_BK, bk_wp_msb) &&
	       !otp_read_rbp(OTPRBP_STRAP_LSB_BK, bk_val_lsb) &&
	       !otp_read_rbp(OTPRBP_STRAP_MSB_BK, bk_val_msb);
}

static void otp_print_strap_info(void)
{
	const struct otpstrap_info *strap_info = info_cb.strap_info;
	struct otpstrap_status strap_status[32];
	u16 wp_lsb = 0, wp_msb = 0, bk_wp_lsb = 0, bk_wp_msb = 0, bk_val_lsb = 0, bk_val_msb = 0;
	bool shadow_feature;
	bool shadow_ok = false;
	u32 bit_offset;
	u32 length;
	u32 otp_value;
	u32 otp_protect;

	otp_strap_status(strap_status);

	/*
	 * The shadow only exists on ROM patches newer than v9 - on a
	 * v9-or-earlier/no patch chip, RBP 0x3f9~0x3fc are unrelated to
	 * OTPSTRAP (whatever else lives there, or unused), so don't print
	 * anything shadow-related at all rather than show misleading
	 * "no"/"not burned".
	 */
	shadow_feature = otp_rom_patch_has_strap_shadow();
	if (shadow_feature)
		shadow_ok = otp_read_strap_shadow_status(&wp_lsb, &wp_msb, &bk_wp_lsb, &bk_wp_msb,
							 &bk_val_lsb, &bk_val_msb);

	if (shadow_feature)
		printf("BIT(hex) Value  Remains  Protect  ShdVal  ShdProt Description\n");
	else
		printf("BIT(hex) Value  Remains  Protect  Description\n");
	printf("___________________________________________________________________________________________________\n");

	for (int i = 0; i < info_cb.strap_info_len; i++) {
		otp_value = 0;
		otp_protect = 0;
		bit_offset = strap_info[i].bit_offset;
		length = strap_info[i].length;
		for (int j = 0; j < length; j++) {
			otp_value |= strap_status[bit_offset + j].value << j;
			otp_protect |= strap_status[bit_offset + j].protected << j;
		}

		if (otp_value != strap_info[i].value &&
		    strap_info[i].value != OTP_REG_RESERVED)
			continue;

		for (int j = 0; j < length; j++) {
			u32 bit_value = strap_status[bit_offset + j].value;
			u32 bit_protected = strap_status[bit_offset + j].protected;
			int bit_remain = strap_status[bit_offset + j].remain_times;
			int abs_bit = bit_offset + j;
			int shadow_bit = abs_bit % 16;
			u16 wp_word = abs_bit < 16 ? bk_wp_lsb : bk_wp_msb;
			u16 val_word = abs_bit < 16 ? bk_val_lsb : bk_val_msb;
			bool bit_shadowed_prot = shadow_ok && ((wp_word >> shadow_bit) & 0x1);
			bool bit_shadowed_val = shadow_ok && ((val_word >> shadow_bit) & 0x1);

			printf("0x%-7X", strap_info[i].bit_offset + j);
			if (bit_value)
				printf(ANSI_COLOR_BOLD "0x%-5X" ANSI_COLOR_RESET, bit_value);
			else
				printf("0x%-5X", bit_value);
			if (bit_remain != 6)
				printf(ANSI_COLOR_BOLD "%-9d" ANSI_COLOR_RESET, bit_remain);
			else
				printf("%-9d", bit_remain);
			if (bit_protected)
				printf(ANSI_COLOR_BOLD "0x%-7X" ANSI_COLOR_RESET, bit_protected);
			else
				printf("0x%-7X", bit_protected);
			if (shadow_feature) {
				if (bit_shadowed_val)
					printf(ANSI_COLOR_BOLD "%-8s" ANSI_COLOR_RESET, "yes");
				else
					printf("%-8s", "no");
				if (bit_shadowed_prot)
					printf(ANSI_COLOR_BOLD "%-8s" ANSI_COLOR_RESET, "yes");
				else
					printf("%-8s", "no");
			}
			if (strap_info[i].value == OTP_REG_RESERVED) {
				printf(" Reserved\n");
				continue;
			}

			if (length == 1) {
				printf(" %s\n", strap_info[i].information);
				continue;
			}

			if (j == 0)
				printf("/%s\n", strap_info[i].information);
			else if (j == length - 1)
				printf("\\ \"\n");
			else
				printf("| \"\n");
		}
	}

	if (!shadow_feature)
		return;

	printf("\nOTPSTRAP shadow (RBP 0x%x~0x%x, ROM patch newer than v9):\n",
	       RBP_REGION_START_ADDR + OTPRBP_STRAP_WR_PROT_LSB_BK,
	       RBP_REGION_START_ADDR + OTPRBP_STRAP_MSB_BK);
	if (!shadow_ok) {
		printf("  OTP read failed - cannot determine shadow status\n");
	} else if (bk_wp_lsb == 0 && bk_wp_msb == 0) {
		printf("  Not burned yet (wr_prot shadow is all-zero)\n");
	} else if (bk_wp_lsb != wp_lsb || bk_wp_msb != wp_msb) {
		printf(ANSI_COLOR_RED
		       "  MISMATCH: wr_prot primary 0x%04x%04x != shadow 0x%04x%04x\n",
		       wp_msb, wp_lsb, bk_wp_msb, bk_wp_lsb);
		printf("  - next boot's ROM patch will halt" ANSI_COLOR_RESET "\n");
	} else {
		printf("  OK: wr_prot primary 0x%04x%04x matches shadow\n", wp_msb, wp_lsb);
	}
	if (shadow_ok)
		printf("  value shadow snapshot: 0x%04x%04x\n", bk_val_msb, bk_val_lsb);
}

static int otp_strap_bit_confirm(struct otpstrap_status *otpstrap, int offset, int value, int pbit)
{
	int prog_flag = 0;

	printf("OTPSTRAP[0x%X]:\n", offset);

	if (value == otpstrap->value) {
		if (!pbit) {
			printf("\tValue already matches.\n");
			return OTP_PROG_SKIP;
		}
		printf("\tThe value is same as before.\n");

	} else {
		prog_flag = 1;
	}

	if (otpstrap->protected == 1 && prog_flag) {
		printf("\tThis bit is protected and is not writable (current=0x%X, requested=0x%X)\n",
		       otpstrap->value, value);
		return OTP_FAILURE;
	}

	if (otpstrap->remain_times == 0 && prog_flag) {
		printf("\tThis bit has no remaining chance to write (current=0x%X, requested=0x%X)\n",
		       otpstrap->value, value);
		return OTP_FAILURE;
	}

	if (pbit == 1)
		printf("\tThis bit will be protected and become non-writable.\n");

	if (prog_flag)
		printf("\tWrite 1 to OTPSTRAP[0x%X] OPTION[0x%X], that value becomes from 0x%X to 0x%X.\n",
		       offset, otpstrap->writeable_option, otpstrap->value, otpstrap->value ^ 1);

	return OTP_SUCCESS;
}

static void otp_print_strap_ext_info(void)
{
	const struct otpstrap_ext_info *strap_ext_info = info_cb.strap_ext_info;
	u32 bit_offset;
	u32 otp_value, otp_vld;
	u32 length;
	u16 data[8];
	u16 vld[8];
	int ret;
	int global_status;
	u32 region_ecc_en = 0, region_ecc_supported = 0;
	bool strapext_ecc_active;

	/* Read Flash strap */
	for (int i = 0; i < 8; i++)
		otp_read_strap_ext(i, &data[i]);

	/* Read Flash strap valid */
	for (int i = 0; i < 8; i++)
		otp_read_strap_ext_vld(i, &vld[i]);

	/*
	 * OTPSTRAP_EXT's ECC enable is a single per-region switch (not
	 * per-word); once it's active, re-programming a word that already
	 * has any bit set risks corrupting its ECC parity, so flag that
	 * case per word below instead of waiting for a program attempt to
	 * fail.
	 */
	ret = otp_ecc_get_status(&global_status);
	if (ret) {
		printf("Failed to get global ECC status, ret=%d\n", ret);
		return;
	}

	ret = otp_get_ecc_policy(OTP_REGION_ID_STRAPEXT, &region_ecc_en, &region_ecc_supported);
	if (ret) {
		printf("Failed to get OTPSTRAP_EXT ECC policy, ret=%d\n", ret);
		return;
	}

	strapext_ecc_active = region_ecc_supported &&
			       (global_status != OTP_ECC_GLOBAL_DISABLED || region_ecc_en);

	printf("OTPSTRAP_EXT ECC: %s%s" ANSI_COLOR_RESET "\n",
	       strapext_ecc_active ? ANSI_COLOR_CYAN : ANSI_COLOR_GREEN,
	       strapext_ecc_active ? "active" : "inactive");
	printf("BIT(hex) Value  Valid  Description                                                        Value Status    Valid Status\n");
	printf("____________________________________________________________________________________________________________________________\n");

	for (int i = 0; i < info_cb.strap_ext_info_len; i++) {
		bool must_not_prog_value;
		bool must_not_prog_vld;

		otp_value = 0;
		otp_vld = 0;
		bit_offset = strap_ext_info[i].bit_offset;
		length = strap_ext_info[i].length;

		int w_offset = bit_offset / 16;
		int b_offset = bit_offset % 16;

		otp_value = (data[w_offset] >> b_offset) &
			    GENMASK(length - 1, 0);
		otp_vld = (vld[w_offset] >> b_offset) &
			  GENMASK(length - 1, 0);

		if (otp_value != strap_ext_info[i].value)
			continue;

		/*
		 * Value and Valid are recorded in separate OTP words, so each
		 * carries its own independent ECC-parity programming risk.
		 */
		must_not_prog_value = strapext_ecc_active && data[w_offset] != 0;
		must_not_prog_vld = strapext_ecc_active && vld[w_offset] != 0;

		for (int j = 0; j < length; j++) {
			char desc[80];
			unsigned long bit_value = (otp_value & BIT(j)) >> j;
			unsigned long bit_vld = (otp_vld & BIT(j)) >> j;

			printf("0x%-7X", strap_ext_info[i].bit_offset + j);
			if (bit_value)
				printf(ANSI_COLOR_BOLD "0x%-5lX" ANSI_COLOR_RESET, bit_value);
			else
				printf("0x%-5lX", bit_value);
			if (bit_vld)
				printf(ANSI_COLOR_BOLD "0x%-5lX" ANSI_COLOR_RESET, bit_vld);
			else
				printf("0x%-5lX", bit_vld);

			if (length == 1)
				snprintf(desc, sizeof(desc), " %s", strap_ext_info[i].information);
			else if (j == 0)
				snprintf(desc, sizeof(desc), "/%s", strap_ext_info[i].information);
			else if (j == length - 1)
				snprintf(desc, sizeof(desc), "\\ \"");
			else
				snprintf(desc, sizeof(desc), "| \"");
			printf("%-67s", desc);

			if (must_not_prog_value)
				printf(ANSI_COLOR_RED "%-16s" ANSI_COLOR_RESET, "DO NOT PROGRAM");
			else
				printf(ANSI_COLOR_GREEN "%-16s" ANSI_COLOR_RESET, "OK");

			if (must_not_prog_vld)
				printf(ANSI_COLOR_RED "%s" ANSI_COLOR_RESET "\n", "DO NOT PROGRAM");
			else
				printf(ANSI_COLOR_GREEN "%s" ANSI_COLOR_RESET "\n", "OK");
		}
	}
}

static int otp_patch_prog(u64 addr, u32 offset, u32 size)
{
	int ret = 0;
	u32 val;

	printf("%s: addr:0x%llx, offset:0x%x, size:0x%x\n", __func__,
	       addr, offset, size);

	for (int i = 0; i < size / 2; i++) {
		val = readl((uintptr_t)addr + i * 4);
		printf("read 0x%llx = 0x%x..., prog into OTP addr 0x%x\n",
		       addr + i * 4, val, offset + i * 2);
		ret += otp_prog(offset + i * 2, val & GENMASK(15, 0));
		ret += otp_prog(offset + i * 2 + 1, (val >> 16) & GENMASK(15, 0));
	}

	return ret;
}

static int otp_patch_enable_pre(u16 offset, size_t size)
{
	int ret;

	/* Set location - OTPCFG4[10:1] */
	ret = otp_prog_data(OTP_REGION_CONF, 4, 1, offset, 1, true);
	if (ret) {
		printf("%s: Prog location Failed, ret:0x%x\n", __func__, ret);
		return ret;
	}

	/* Set Size - OTPCFG5[9:0] */
	ret = otp_prog_data(OTP_REGION_CONF, 5, 0, size, 1, true);
	if (ret) {
		printf("%s: Prog size Failed, ret:0x%x\n", __func__, ret);
		return ret;
	}

	/* enable pre_otp_patch_vld - OTPCFG4[0] */
	ret = otp_prog_data(OTP_REGION_CONF, 4, 0, 1, 1, true);
	if (ret) {
		printf("%s: Enable pre_otp_patch_vld Failed, ret:0x%x\n", __func__, ret);
		return ret;
	}

	return 0;
}

static int otp_patch_enable_post(u16 offset, size_t size)
{
	int ret;

	/* Set location - OTPCFG6[10:1] */
	ret = otp_prog_data(OTP_REGION_CONF, 6, 1, offset, 1, true);
	if (ret) {
		printf("%s: Prog location Failed, ret:0x%x\n", __func__, ret);
		return ret;
	}

	/* Set Size - OTPCFG7[9:0] */
	ret = otp_prog_data(OTP_REGION_CONF, 7, 0, size, 1, true);
	if (ret) {
		printf("%s: Prog size Failed, ret:0x%x\n", __func__, ret);
		return ret;
	}

	/* enable pre_otp_patch_vld - OTPCFG6[0] */
	ret = otp_prog_data(OTP_REGION_CONF, 6, 0, 1, 1, true);
	if (ret) {
		printf("%s: Enable post_otp_patch_vld Failed, ret:0x%x\n", __func__, ret);
		return ret;
	}

	return 0;
}

static void do_hash(const void *data, int data_len, const char *algo_name, uint8_t *value)
{
	struct hash_algo *algo;

	if (hash_lookup_algo(algo_name, &algo)) {
		printf("Unsupported hash algorithm\n");
		return;
	}

	algo->hash_func_ws(data, data_len, value, algo->chunk_size);
}

static int otp_verify_image(u8 *src_buf, u32 length, u8 *digest_buf)
{
	u8 digest_ret[48];
	int digest_len;

	do_hash(src_buf, length, "sha384", digest_ret);
	digest_len = 48;

	if (!memcmp(digest_buf, digest_ret, digest_len))
		return OTP_SUCCESS;

	printf("%s: digest should be:\n", __func__);
	buf_print(digest_ret, 48);
	return OTP_FAILURE;
}

static int otp_check_strap_image(struct otp_image_layout *image_layout,
				 struct otpstrap_status *otpstrap)
{
	int bit, pbit, ret;
	int fail = 0;
	u16 *strap;

	strap = (u16 *)image_layout->strap;

	for (int i = 0; i < 32; i++) {
		if (i < 16) {
			bit = (strap[0] >> i) & 0x1;
			pbit = (strap[2] >> i) & 0x1;
		} else {
			bit = (strap[1] >> (i - 16)) & 0x1;
			pbit = (strap[3] >> (i - 16)) & 0x1;
		}

		ret = otp_strap_bit_confirm(&otpstrap[i], i, bit, pbit);

		if (ret == OTP_FAILURE)
			fail = 1;
	}

	if (fail == 1) {
		printf("Input image can't program into OTP, please check.\n");
		return OTP_FAILURE;
	}

	return OTP_SUCCESS;
}

static int otp_print_rom_image(struct otp_image_layout *image_layout)
{
	u32 *buf;
	int size;

	buf = (u32 *)image_layout->rom;
	size = image_layout->rom_length;

	for (int i = 0; i < size / 4; i++) {
		if (i % 4 == 0)
			printf("\n%04x:", i * 4);
		printf(" %08x", buf[i]);
	}
	printf("\n");

	return 0;
}

static int _otp_print_key(u32 header, u32 offset, u8 *data)
{
	const struct otpkey_type *key_info_array = info_cb.key_info;
	struct otpkey_type key_info = { .value = -1 };
	int key_id, key_w_offset, key_offset, key_type;
	int last;
	int i;

	if (!header)
		return -1;

	key_id = OTP_KH_KEY_ID(header);
	key_w_offset = OTP_KH_OFFSET(header);
	key_offset = key_w_offset * 2;
	key_type = OTP_KH_KEY_TYPE(header);
	last = OTP_KH_LAST(header);

	printf("\nKey[%d]:\n", offset);
	printf("Header: %x\n", header);

	for (i = 0; i < info_cb.key_info_len; i++) {
		if (key_type == key_info_array[i].value) {
			key_info = key_info_array[i];
			break;
		}
	}

	if (i == info_cb.key_info_len) {
		printf("Error: Cannot find the key type\n");
		return -1;
	}

	printf("Key Type: ");
	printf("%s\n", key_info.information);
	printf("Key Number ID: %d\n", key_id);
	printf("Key Word Offset: 0x%x\n", key_w_offset);
	if (last)
		printf("This is the last key\n");

	if (!data)
		return -1;

	printf("Key Value:\n");
	if (key_info.key_type == SOC_ECDSA_PUB) {
		printf("Q.x:\n");
		buf_print(&data[key_offset], 0x30);
		printf("Q.y:\n");
		buf_print(&data[key_offset + 0x30], 0x30);

	} else if (key_info.key_type == SOC_LMS_PUB) {
		printf("tree_type:\n");
		buf_print(&data[key_offset], 0x4);
		printf("otstype:\n");
		buf_print(&data[key_offset + 0x4], 0x4);
		printf("id:\n");
		buf_print(&data[key_offset + 0x8], 0x10);
		printf("digest:\n");
		buf_print(&data[key_offset + 0x18], 0x18);

	} else if (key_info.key_type == CAL_MANU_PUB_HASH) {
		buf_print(&data[key_offset], 0x30);
		printf("Manufacture ECC Key Mask: 0x%x\n", data[key_offset + 0x30]);
		printf("Manufacture LMS Key Mask: 0x%x\n", data[key_offset + 0x34]);

	} else if (key_info.key_type == CAL_OWN_PUB_HASH) {
		buf_print(&data[key_offset], 0x30);

	} else if (key_info.key_type == SOC_VAULT || key_info.key_type == SOC_VAULT_SEED) {
		buf_print(&data[key_offset], 0x20);
	} else if (key_info.key_type == OEM_DATA) {
		buf_print(&data[key_offset], 0x30);
	}

	return 0;
}

static void otp_print_key(u32 *data)
{
	u8 *byte_buf;
	int empty;
	int ret;

	byte_buf = (u8 *)data;
	empty = 1;

	for (int i = 0; i < OTP_KH_NUM; i++) {
		if (data[i] != 0)
			empty = 0;
	}

	if (empty) {
		printf("OTP data header is empty\n");
		return;
	}

	for (int i = 0; i < OTP_KH_NUM; i++)
		ret = _otp_print_key(data[i], i, byte_buf);
}

static void otp_print_key_info(void)
{
	u16 buf[OTP_SEC_REGION_SIZE];
	int ret;

	ret = otp_read_secure_multi(0, buf, OTP_SEC_REGION_SIZE);
	if (ret) {
		printf("OTP read secure failed, ret=%d\n", ret);
		return;
	}

	otp_print_key((u32 *)buf);
}

static int otp_print_secure_image(struct otp_image_layout *image_layout)
{
	u32 *buf;

	buf = (u32 *)image_layout->secure;
	otp_print_key(buf);

	return OTP_SUCCESS;
}

static int otp_print_rbp_image(struct otp_image_layout *image_layout)
{
	const struct otprbp_info *rbp_info = info_cb.rbp_info;
	u16 *OTPRBP = (u16 *)image_layout->rbp;
	u32 w_offset;
	u32 length;

	printf("W     bit-length Description                               Value\n");
	printf("__________________________________________________________________________\n");
	for (int i = 0; i < info_cb.rbp_info_len; i++) {
		w_offset = rbp_info[i].w_offset;
		length = rbp_info[i].length;

		printf("0x%-4X", w_offset);
		printf("0x%-9X", length);
		printf("%-40s: ", rbp_info[i].information);

		for (int j = 0; j < (length + 15) / 16; j++)
			printf("0x%04x ", OTPRBP[w_offset + j]);
		printf("\n");
	}

	return OTP_SUCCESS;
}

static int otp_print_conf_image(struct otp_image_layout *image_layout)
{
	const struct otpconf_info *conf_info = info_cb.conf_info;
	u16 *OTPCFG = (u16 *)image_layout->conf;
	u32 w_offset;
	u32 bit_offset;
	u32 otp_value;
	u32 mask;

	printf("Word    Bit        Value       Description\n");
	printf("__________________________________________________________________________\n");
	for (int i = 0; i < info_cb.conf_info_len; i++) {
		w_offset = conf_info[i].w_offset;
		bit_offset = conf_info[i].bit_offset;
		mask = BIT(conf_info[i].length) - 1;
		otp_value = (OTPCFG[w_offset] >> bit_offset) & mask;

		if (!otp_value)
			continue;

		if (conf_info[i].value != OTP_REG_VALUE && otp_value != conf_info[i].value)
			continue;

		printf("0x%-4X", w_offset);

		if (conf_info[i].length == 1) {
			printf("0x%-9X", conf_info[i].bit_offset);
		} else {
			printf("0x%-2X:0x%-4X",
			       conf_info[i].bit_offset + conf_info[i].length - 1,
			       conf_info[i].bit_offset);
		}
		printf("0x%-10x", otp_value);

		if (conf_info[i].value == OTP_REG_RESERVED) {
			printf("Reserved\n");

		} else if (conf_info[i].value == OTP_REG_VALUE) {
			printf(conf_info[i].information, otp_value);
			printf("\n");

		} else {
			printf("%s\n", conf_info[i].information);
		}
	}

	return OTP_SUCCESS;
}

static int otp_print_strap_image(struct otp_image_layout *image_layout)
{
	const struct otpstrap_info *strap_info = info_cb.strap_info;
	u16 *OTPSTRAP;
	u16 *OTPSTRAP_PRO;
	u32 w_offset;
	u32 bit_offset;
	u32 otp_value;
	u32 otp_protect;
	u32 mask;

	OTPSTRAP = (u16 *)image_layout->strap;
	OTPSTRAP_PRO = OTPSTRAP + 2;

	printf("Bit(hex)   Value       Protect     Description\n");
	printf("__________________________________________________________________________________________\n");

	for (int i = 0; i < info_cb.strap_info_len; i++) {
		if (strap_info[i].bit_offset > 15) {
			w_offset = 1;
			bit_offset = strap_info[i].bit_offset - 16;
		} else {
			w_offset = 0;
			bit_offset = strap_info[i].bit_offset;
		}

		mask = BIT(strap_info[i].length) - 1;
		otp_value = (OTPSTRAP[w_offset] >> bit_offset) & mask;
		otp_protect = (OTPSTRAP_PRO[w_offset] >> bit_offset) & mask;

		if (otp_value != strap_info[i].value)
			continue;

		if (strap_info[i].length == 1) {
			printf("0x%-9X", strap_info[i].bit_offset);
		} else {
			printf("0x%-2X:0x%-4X",
			       strap_info[i].bit_offset + strap_info[i].length - 1,
			       strap_info[i].bit_offset);
		}
		printf("0x%-10x", otp_value);
		printf("0x%-10x", otp_protect);
		printf("%s\n", strap_info[i].information);
	}

	return OTP_SUCCESS;
}

static int otp_print_strap_ext_image(struct otp_image_layout *image_layout)
{
	const struct otpstrap_ext_info *strap_ext_info = info_cb.strap_ext_info;
	u16 *OTPSTRAP_EXT;
	u16 *OTPSTRAP_EXT_VLD;
	u32 w_offset;
	u32 bit_offset;
	u32 otp_value;
	u32 otp_valid;
	u32 mask;

	OTPSTRAP_EXT = (u16 *)image_layout->strap_ext;
	OTPSTRAP_EXT_VLD = OTPSTRAP_EXT + 8;

	printf("Bit(hex)   Value       Valid     Description\n");
	printf("__________________________________________________________________________________________\n");

	for (int i = 0; i < info_cb.strap_ext_info_len; i++) {
		w_offset = strap_ext_info[i].bit_offset / 16;
		bit_offset = strap_ext_info[i].bit_offset % 16;

		mask = BIT(strap_ext_info[i].length) - 1;
		otp_value = (OTPSTRAP_EXT[w_offset] >> bit_offset) & mask;
		otp_valid = (OTPSTRAP_EXT_VLD[w_offset] >> bit_offset) & mask;

		if (!otp_value && !otp_valid)
			continue;

		if (otp_value != strap_ext_info[i].value)
			continue;

		if (strap_ext_info[i].length == 1) {
			printf("0x%-9X", strap_ext_info[i].bit_offset);
		} else {
			printf("0x%-2X:0x%-4X",
			       strap_ext_info[i].bit_offset + strap_ext_info[i].length - 1,
			       strap_ext_info[i].bit_offset);
		}
		printf("0x%-10x", otp_value);
		printf("0x%-10x", otp_valid);
		printf("%s\n", strap_ext_info[i].information);
	}

	return OTP_SUCCESS;
}

static int otp_print_cptra_image(struct otp_image_layout *image_layout)
{
	const struct otpcal_info *cal_info = info_cb.cal_info;
	u16 *OTPCAL = (u16 *)image_layout->cptra;
	u32 w_offset;
	u32 otp_value;
	u32 bit_len;

	printf("Word    Bit-length      Value       Description\n");
	printf("__________________________________________________________________________\n");
	for (int i = 0; i < info_cb.cal_info_len; i++) {
		w_offset = cal_info[i].w_offset;
		bit_len = cal_info[i].length;

		if (bit_len <= 32)
			otp_value = OTPCAL[w_offset] & (BIT(bit_len) - 1);
		else
			otp_value = OTPCAL[w_offset];

		if (cal_info[i].value != OTP_REG_VALUE && otp_value != cal_info[i].value)
			continue;

		printf("0x%-6X0x%-14X0x%-10x", w_offset, bit_len, otp_value);

		if (cal_info[i].value == OTP_REG_RESERVED) {
			printf("Reserved\n");

		} else if (cal_info[i].value == OTP_REG_VALUE) {
			printf(cal_info[i].information, otp_value);
			for (int i = 0; i < bit_len / 16; i++) {
				if (!otp_value)
					break;
				if (i % 8 == 0)
					printf("\n\t\t\t\t%02x: 0x%04x ", i, OTPCAL[w_offset + i]);
				else
					printf("0x%04x ", OTPCAL[w_offset + i]);
			}
			printf("\n");

		} else {
			printf("%s\n", cal_info[i].information);
		}
	}

	return OTP_SUCCESS;
}

static int otp_print_user_image(struct otp_image_layout *image_layout)
{
	u32 *buf;
	int size;

	buf = (u32 *)image_layout->user;
	size = image_layout->user_length;

	for (int i = 0; i < size / 4; i++) {
		if (i % 4 == 0)
			printf("\n%04x:", i * 4);
		printf(" %08x", buf[i]);
	}
	printf("\n");

	return 0;
}

/* Defined later, alongside the rest of the pb ECC-safety helpers */
static int otp_prog_region_ecc_id(int mode, u32 *id);

/* Whether this region's ECC is currently active (global force or its own policy). */
static int otp_region_ecc_active(int mode, bool *active)
{
	u32 region_id;
	int global_status;
	u32 ecc_en = 0, ecc_supported = 0;

	*active = false;

	if (otp_prog_region_ecc_id(mode, &region_id) ||
	    otp_ecc_get_status(&global_status) ||
	    otp_get_ecc_policy(region_id, &ecc_en, &ecc_supported))
		return -1;

	*active = ecc_supported && (global_status != OTP_ECC_GLOBAL_DISABLED || ecc_en);

	return 0;
}

static int otp_prog_image_region(struct otp_image_layout *image_layout, enum otp_region region_type,
				 bool force, bool reprog)
{
	int (*otp_read_func)(u32 offset, u16 *data);
	u16 otp_value;
	u16 *buf;
	int size, w_region_size;
	int ret;
	bool ecc_active;
	int n_blank = 0, n_matched = 0, n_programmed = 0, n_reprogrammed = 0;

	otp_region_ecc_active(region_type, &ecc_active);

	switch (region_type) {
	case OTP_REGION_ROM:
		buf = (u16 *)image_layout->rom;
		size = image_layout->rom_length;
		w_region_size = OTP_ROM_REGION_SIZE;
		otp_read_func = otp_read_rom;
		break;
	case OTP_REGION_RBP:
		buf = (u16 *)image_layout->rbp;
		size = image_layout->rbp_length;
		w_region_size = OTP_RBP_REGION_SIZE;
		otp_read_func = otp_read_rbp;
		break;
	case OTP_REGION_CONF:
		buf = (u16 *)image_layout->conf;
		size = image_layout->conf_length;
		w_region_size = OTP_CONF_REGION_SIZE;
		otp_read_func = otp_read_conf;
		break;
	case OTP_REGION_SECURE:
		buf = (u16 *)image_layout->secure;
		size = image_layout->secure_length;
		w_region_size = OTP_SEC_REGION_SIZE;
		otp_read_func = otp_read_secure;
		break;
	case OTP_REGION_CALIPTRA:
		buf = (u16 *)image_layout->cptra;
		size = image_layout->cptra_length;
		w_region_size = OTP_CAL_REGION_SIZE;
		otp_read_func = otp_read_cptra;
		break;
	case OTP_REGION_USER:
		buf = (u16 *)image_layout->user;
		size = image_layout->user_length;
		w_region_size = OTP_USER_REGION_SIZE;
		otp_read_func = otp_read_data;
		break;
	default:
		printf("%s: region type 0x%x is not supported\n", __func__, region_type);
		return OTP_FAILURE;
	}

	if (size != w_region_size * 2) {
		printf("image size is mismatch, size:0x%x, should be:0x%x\n",
		       size, w_region_size * 2);
		return OTP_FAILURE;
	}

	printf("Start Programing...\n");
	for (int i = 0; i < size / 2; i++) {
		bool already_matches = false;

		if (buf[i] == 0) {
			n_blank++;
			continue;
		}

		if (otp_read_func(i, &otp_value)) {
			if (!force) {
				printf("ERROR: OTP region w_offset [0x%x] read failed - refusing to program it\n",
				       i);
				printf("blind. Pass \"force\" to force programming anyway.\n");
				return OTP_FAILURE;
			}
			/* Unknown prior value - treat as blank so it still gets programmed below. */
			otp_value = 0;
		} else if (otp_value == buf[i]) {
			/* Already set to the target value - not a conflict. Normally
			 * nothing left to do; with "reprog" re-assert the same value
			 * anyway (e.g. to confirm/soak an already-good burn).
			 */
			if (!reprog) {
				n_matched++;
				continue;
			}
			already_matches = true;
		}

		/*
		 * Skipped when re-asserting an unchanged value (already_matches):
		 * that's not an overwrite, so it can't corrupt ECC parity the way
		 * writing a genuinely different value on top of it could.
		 */
		if (otp_value && !already_matches) {
			if (ecc_active && !force) {
				printf("ERROR: OTP region w_offset [0x%x]=0x%x already programmed and this\n",
				       i, otp_value);
				printf("region's ECC is active - programming 0x%x on top of it would corrupt\n",
				       buf[i]);
				printf("its ECC parity. Pass \"force\" to force programming anyway.\n");
				return OTP_FAILURE;
			}
			printf("Warning: OTP region w_offset [0x%x]=0x%x prog to 0x%x\n",
			       i, otp_value, buf[i]);
			printf("continue to program it.\n");
		}

		ret = otp_prog_data(region_type, i, 0, buf[i], 1, false);
		if (ret) {
			printf("%s: Prog Failed, ret:0x%x\n", __func__, ret);
			return ret;
		}

		if (already_matches)
			n_reprogrammed++;
		else
			n_programmed++;
	}
	printf("Done: %d already matched, %d programmed, %d reprogrammed, %d blank in image (of %d words)\n",
	       n_matched, n_programmed, n_reprogrammed, n_blank, w_region_size);

	return OTP_SUCCESS;
}

/* AUTO follows the running ROM patch version; ON/OFF force either path. */
static bool otp_strap_shadow_resolve(enum otp_strap_shadow_opt opt)
{
	switch (opt) {
	case OTP_STRAP_SHADOW_ON:
		return true;
	case OTP_STRAP_SHADOW_OFF:
		return false;
	default:
		return otp_rom_patch_has_strap_shadow();
	}
}

static int otp_prog_strap_image(struct otp_image_layout *image_layout,
				struct otpstrap_status *otpstrap, bool reprog)
{
	u32 *strap;
	u32 *strap_pro;
	u32 w_offset;
	int bit, pbit, offset;
	int fail = 0;
	int prog_flag = 0;
	int bit_offset;
	int ret;
	int n_matched = 0, n_programmed = 0, n_failed = 0, n_value_reprogrammed = 0;
	int n_pbit_matched = 0, n_pbit_programmed = 0, n_pbit_reprogrammed = 0;

	strap = (u32 *)image_layout->strap;
	strap_pro = strap + 1;

	printf("Start Programing...\n");
	for (int i = 0; i < 32; i++) {
		offset = i;
		bit = (strap[0] >> offset) & 0x1;
		bit_offset = i % 16;
		pbit = (strap_pro[0] >> offset) & 0x1;
		if (i < 16)
			w_offset = otpstrap[i].writeable_option * 2 + 2;
		else
			w_offset = otpstrap[i].writeable_option * 2 + 3;

		if (bit == otpstrap[i].value)
			prog_flag = 0;
		else
			prog_flag = 1;

		if (otpstrap[i].protected == 1 && prog_flag) {
			fail = 1;
			n_failed++;
			printf("Warning: OTPSTRAP[0x%x] is protected, cannot be programmed\n", i);
			continue;
		}
		if (otpstrap[i].remain_times == 0 && prog_flag) {
			fail = 1;
			n_failed++;
			printf("Warning: OTPSTRAP[0x%x] no remain times\n", i);
			continue;
		}

		if (prog_flag) {
			ret = otp_prog_data(OTP_REGION_STRAP, w_offset, bit_offset, bit, 1, false);
			if (ret)
				return OTP_FAILURE;
			n_programmed++;
		} else {
			n_matched++;

			/*
			 * writeable_option-1 is normally the slot holding the
			 * 1 behind value==1 - writing writeable_option itself
			 * would flip the value instead. Not guaranteed, so
			 * verify against option_value[] rather than assume it:
			 * a wrong guess could wrap into the STRAP write-protect
			 * words instead. Skipped (with a warning) otherwise.
			 */
			if (reprog && bit == 1 && !otpstrap[i].protected) {
				int prev_option = otpstrap[i].writeable_option - 1;

				if (prev_option < 0 || otpstrap[i].option_value[prev_option] != 1) {
					printf("Warning: OTPSTRAP[0x%x] value==1 but no burned option slot found behind it - skipping reinforcement\n",
					       i);
				} else {
					u32 prev_w_offset = i < 16 ? prev_option * 2 + 2 :
								      prev_option * 2 + 3;

					ret = otp_prog_data(OTP_REGION_STRAP, prev_w_offset,
							    bit_offset, 1, 1, false);
					if (ret)
						return OTP_FAILURE;
					n_value_reprogrammed++;
				}
			}
		}

		/*
		 * The protect bit, unlike the value bit above, lives at one
		 * fixed word/bit location rather than a new slot per flip, so
		 * re-burning it when already set is directly the same safe
		 * no-op as RBP/CONF/etc's reprog - no "previous slot" needed.
		 */
		if (pbit && (!otpstrap[i].protected || reprog)) {
			if (i < 16)
				w_offset = 0;
			else
				w_offset = 1;

			ret = otp_prog_data(OTP_REGION_STRAP, w_offset, bit_offset, pbit, 1, false);
			if (ret)
				return OTP_FAILURE;

			if (otpstrap[i].protected)
				n_pbit_reprogrammed++;
			else
				n_pbit_programmed++;
		} else if (pbit) {
			n_pbit_matched++;
		}
	}

	/*
	 * Printed before the fail check below (unlike the other prog_*
	 * functions' "Done:") since this is a summary of what happened, not
	 * a declaration of success - fail may still force OTP_FAILURE below.
	 */
	printf("Summary: %d already matched (%d reprogrammed), %d programmed, %d failed (of %d bits); protect bits: %d already protected, %d newly protected, %d reprogrammed\n",
	       n_matched, n_value_reprogrammed, n_programmed, n_failed, 32, n_pbit_matched,
	       n_pbit_programmed, n_pbit_reprogrammed);

	if (fail == 1)
		return OTP_FAILURE;

	return OTP_SUCCESS;
}

static int otp_prog_strap_ext_image(struct otp_image_layout *image_layout, bool force)
{
	u16 *strap_ext;
	u16 *strap_ext_vld;
	u16 current;
	bool ecc_active;
	int ret;
	int n_blank = 0, n_matched = 0, n_programmed = 0;

	strap_ext = (u16 *)image_layout->strap_ext;
	strap_ext_vld = strap_ext + 8;

	otp_region_ecc_active(OTP_REGION_STRAP_EXT, &ecc_active);

	/*
	 * One otp_prog_data() call per word, not per bit: STRAP_EXT supports
	 * ECC, and issuing several program calls against the same word would
	 * corrupt its parity the moment ECC is active for this region.
	 */
	printf("Start Programing...\n");
	for (int w_offset = 0; w_offset < 8; w_offset++) {
		bool skip = false;

		if (strap_ext[w_offset]) {
			if (otp_read_strap_ext(w_offset, &current)) {
				if (!force) {
					printf("ERROR: could not read OTPSTRAPEXT word 0x%x to check for an ECC\n",
					       w_offset);
					printf("conflict - refusing to program it blind. Pass \"force\" to force anyway.\n");
					return OTP_FAILURE;
				}
			} else if (current == strap_ext[w_offset]) {
				n_matched++;
				skip = true;
			} else if (current && ecc_active && !force) {
				printf("ERROR: OTPSTRAPEXT word 0x%x=0x%x already programmed and ECC is active -\n",
				       w_offset, current);
				printf("programming 0x%x on top of it would corrupt its ECC parity.\n",
				       strap_ext[w_offset]);
				printf("Pass \"force\" to force programming anyway.\n");
				return OTP_FAILURE;
			}

			if (!skip) {
				ret = otp_prog_data(OTP_REGION_STRAP_EXT, w_offset, 0,
						    strap_ext[w_offset], 1, false);
				if (ret)
					return OTP_FAILURE;
				n_programmed++;
			}
		} else {
			n_blank++;
		}

		skip = false;
		if (strap_ext_vld[w_offset]) {
			if (otp_read_strap_ext_vld(w_offset, &current)) {
				if (!force) {
					printf("ERROR: could not read OTPSTRAPEXT_VLD word 0x%x to check for an ECC\n",
					       w_offset);
					printf("conflict - refusing to program it blind. Pass \"force\" to force anyway.\n");
					return OTP_FAILURE;
				}
			} else if (current == strap_ext_vld[w_offset]) {
				n_matched++;
				skip = true;
			} else if (current && ecc_active && !force) {
				printf("ERROR: OTPSTRAPEXT_VLD word 0x%x=0x%x already programmed and ECC is\n",
				       w_offset, current);
				printf("active - programming 0x%x on top of it would corrupt its ECC parity.\n",
				       strap_ext_vld[w_offset]);
				printf("Pass \"force\" to force programming anyway.\n");
				return OTP_FAILURE;
			}

			if (!skip) {
				ret = otp_prog_data(OTP_REGION_STRAP_EXT_VLD, w_offset, 0,
						    strap_ext_vld[w_offset], 1, false);
				if (ret)
					return OTP_FAILURE;
				n_programmed++;
			}
		} else {
			n_blank++;
		}
	}

	printf("Done: %d already matched, %d programmed, %d blank in image (of %d words)\n",
	       n_matched, n_programmed, n_blank, 16);
	return OTP_SUCCESS;
}

/*
 * Reports a region's static write-protect fuse status. With skip_wp unset,
 * this is fatal (otp_err() + *ret = -1, caller aborts); with skip_wp set,
 * the caller proceeds anyway, so this downgrades to a yellow heads-up
 * instead of a red error, and *wp_bypassed is set so the caller can flag
 * that whatever gets written to this region afterward is never read back
 * and confirmed - the static fuse might make the hardware silently drop
 * the write instead of erroring, which otp_prog_data()'s return code
 * alone cannot distinguish from a real write.
 */
static void otp_prog_check_wp(const char *region_name, bool protected, bool skip_wp, int *ret,
			      bool *wp_bypassed)
{
	if (!protected)
		return;

	if (skip_wp) {
		printf(ANSI_COLOR_YELLOW "OTP %s region is write protected - continuing (skip-wp)"
		       ANSI_COLOR_RESET "\n", region_name);
		*wp_bypassed = true;
	} else {
		otp_err("OTP %s region is write protected", region_name);
		*ret = -1;
	}
}

static int otp_prog_image(phys_addr_t addr, int nconfirm, bool force, bool skip_wp,
			  u32 region_filter, bool reprog)
{
	struct otp_image_layout image_layout;
	struct otpstrap_status otpstrap[32];
	struct otp_header *otp_header;
	int image_soc_ver = 0;
	int image_size;
	int ret;
	u8 *checksum;
	u8 *buf;
	bool wp_bypassed = false;
	/*
	 * Which OTP_INC_* bits to act on: the image's own set by default, or
	 * just region_filter (one bit) when the caller asked to program only
	 * that region out of a multi-region image.
	 */
	u32 regions;

	otp_header = map_physmem(addr, sizeof(struct otp_header), MAP_WRBACK);
	if (!otp_header) {
		otp_err("OTP prog: failed to map physical memory");
		return OTP_FAILURE;
	}

	image_size = OTP_IMAGE_SIZE(otp_header->image_info);
	// printf("image_size: 0x%x\n", image_size);
	unmap_physmem(otp_header, MAP_WRBACK);

	buf = map_physmem(addr, image_size + CHECKSUM_LEN, MAP_WRBACK);

	if (!buf) {
		otp_err("OTP prog: failed to map physical memory");
		return OTP_FAILURE;
	}
	otp_header = (struct otp_header *)buf;
	checksum = buf + otp_header->checksum_offset;

	/* Check Image Magic */
	if (strcmp(OTP_MAGIC, (char *)otp_header->otp_magic) != 0) {
		otp_err("OTP prog: image is invalid");
		return OTP_FAILURE;
	}

	regions = otp_header->image_info;
	if (region_filter) {
		if (!(regions & region_filter)) {
			otp_err("OTP prog: image does not include the requested region");
			return OTP_FAILURE;
		}
		regions = region_filter;
	}

	image_layout.rom_length = OTP_REGION_SIZE(otp_header->rom_info);
	image_layout.rom = buf + OTP_REGION_OFFSET(otp_header->rom_info);

	image_layout.rbp_length = OTP_REGION_SIZE(otp_header->rbp_info);
	image_layout.rbp = buf + OTP_REGION_OFFSET(otp_header->rbp_info);

	image_layout.conf_length = OTP_REGION_SIZE(otp_header->config_info);
	image_layout.conf = buf + OTP_REGION_OFFSET(otp_header->config_info);

	image_layout.strap_length = OTP_REGION_SIZE(otp_header->strap_info);
	image_layout.strap = buf + OTP_REGION_OFFSET(otp_header->strap_info);

	image_layout.strap_ext_length = OTP_REGION_SIZE(otp_header->strap_ext_info);
	image_layout.strap_ext = buf + OTP_REGION_OFFSET(otp_header->strap_ext_info);

	image_layout.secure_length = OTP_REGION_SIZE(otp_header->secure_info);
	image_layout.secure = buf + OTP_REGION_OFFSET(otp_header->secure_info);

	image_layout.cptra_length = OTP_REGION_SIZE(otp_header->cptra_info);
	image_layout.cptra = buf + OTP_REGION_OFFSET(otp_header->cptra_info);

	image_layout.user_length = OTP_REGION_SIZE(otp_header->user_info);
	image_layout.user = buf + OTP_REGION_OFFSET(otp_header->user_info);

	if (otp_header->soc_ver == SOC_AST2700A0) {
		image_soc_ver = OTP_AST2700_A0;
	} else if (otp_header->soc_ver == SOC_AST2700A1) {
		image_soc_ver = OTP_AST2700_A1;
	} else if (otp_header->soc_ver == SOC_AST2700A2) {
		image_soc_ver = OTP_AST2700_A2;
	} else {
		otp_err("OTP prog: image SOC version is not supported");
		return OTP_FAILURE;
	}

	if (image_soc_ver != info_cb.version) {
		otp_err("OTP prog: image SOC version does not match HW SOC version");
		return OTP_FAILURE;
	}

	// printf("buf addr:0x%llx, checksum addr: 0x%llx\n", buf, checksum);
	ret = otp_verify_image(buf, image_size, checksum);
	if (ret) {
		otp_err("OTP prog: checksum is invalid");
		return OTP_FAILURE;
	}

	if (info_cb.pro_sts.fields.mem_lock) {
		otp_err("OTP prog: OTP memory is locked");
		return OTP_FAILURE;
	}

	ret = 0;
	if (regions & OTP_INC_ROM)
		otp_prog_check_wp("rom", info_cb.pro_sts.fields.w_prot_rom, skip_wp, &ret,
				  &wp_bypassed);

	if (regions & OTP_INC_CONFIG)
		otp_prog_check_wp("config", info_cb.pro_sts.fields.w_prot_conf, skip_wp, &ret,
				  &wp_bypassed);

	if (regions & OTP_INC_STRAP) {
		otp_prog_check_wp("strap", info_cb.pro_sts.fields.w_prot_strap, skip_wp, &ret,
				  &wp_bypassed);

		printf("Read OTP Strap Region:\n");
		otp_strap_status(otpstrap);

		printf("Check writable...\n");
		if (otp_check_strap_image(&image_layout, otpstrap) == OTP_FAILURE)
			ret = -1;
	}

	if (regions & OTP_INC_STRAP_EXT)
		otp_prog_check_wp("strap extension", info_cb.pro_sts.fields.w_prot_strap_ext,
				  skip_wp, &ret, &wp_bypassed);

	if (regions & OTP_INC_CALIPTRA)
		otp_prog_check_wp("caliptra", info_cb.pro_sts.fields.w_prot_cal, skip_wp, &ret,
				  &wp_bypassed);

	/*
	 * This confirms which gate actually aborted the command: all the
	 * region write-protect/writability checks above only set ret, they
	 * don't return immediately, so this is the first point proving
	 * "ret == -1" is why prog is refusing to continue.
	 */
	if (ret == -1) {
		otp_err("OTP prog: aborting - one or more regions are write protected or unwritable");
		return OTP_FAILURE;
	}

	if (!nconfirm) {
		if (regions & OTP_INC_ROM) {
			printf("\nOTP ROM region :\n");
			if (otp_print_rom_image(&image_layout) < 0) {
				otp_err("OTP prog: print rom error, please check");
				return OTP_FAILURE;
			}
		}
		if (regions & OTP_INC_RBP) {
			printf("\nOTP RBP region :\n");
			if (otp_print_rbp_image(&image_layout) < 0) {
				otp_err("OTP prog: print rbp error, please check");
				return OTP_FAILURE;
			}
		}
		if (regions & OTP_INC_SECURE) {
			printf("\nOTP secure region :\n");
			if (otp_print_secure_image(&image_layout) < 0) {
				otp_err("OTP prog: print secure error, please check");
				return OTP_FAILURE;
			}
		}
		if (regions & OTP_INC_CONFIG) {
			printf("\nOTP configuration region :\n");
			if (otp_print_conf_image(&image_layout) < 0) {
				otp_err("OTP prog: print config error, please check");
				return OTP_FAILURE;
			}
		}
		if (regions & OTP_INC_STRAP) {
			printf("\nOTP strap region :\n");
			if (otp_print_strap_image(&image_layout) < 0) {
				otp_err("OTP prog: print strap error, please check");
				return OTP_FAILURE;
			}
		}
		if (regions & OTP_INC_STRAP_EXT) {
			printf("\nOTP strap extension region :\n");
			if (otp_print_strap_ext_image(&image_layout) < 0) {
				otp_err("OTP prog: print strap_ext error, please check");
				return OTP_FAILURE;
			}
		}
		if (regions & OTP_INC_CALIPTRA) {
			printf("\nOTP caliptra region :\n");
			if (otp_print_cptra_image(&image_layout) < 0) {
				otp_err("OTP prog: print caliptra error, please check");
				return OTP_FAILURE;
			}
		}
		if (regions & OTP_INC_USER) {
			printf("\nOTP user region :\n");
			if (otp_print_user_image(&image_layout) < 0) {
				otp_err("OTP prog: print user error, please check");
				return OTP_FAILURE;
			}
		}

		printf("type \"YES\" (no quotes) to continue:\n");
		if (!confirm_yesno()) {
			printf(" Aborting\n");
			return OTP_FAILURE;
		}
	}

	if (regions & OTP_INC_ROM) {
		printf("programing rom region ...\n");
		ret = otp_prog_image_region(&image_layout, OTP_REGION_ROM, force, reprog);
		if (ret) {
			otp_err("OTP prog: rom region programming failed");
			return ret;
		}
		// printf("Done\n");
	}
	if (regions & OTP_INC_RBP) {
		printf("programing rbp region ...\n");
		ret = otp_prog_image_region(&image_layout, OTP_REGION_RBP, force, reprog);
		if (ret) {
			otp_err("OTP prog: rbp region programming failed");
			return ret;
		}
		// printf("Done\n");
	}
	if (regions & OTP_INC_SECURE) {
		printf("programing secure region ...\n");
		ret = otp_prog_image_region(&image_layout, OTP_REGION_SECURE, force, reprog);
		if (ret) {
			otp_err("OTP prog: secure region programming failed");
			return ret;
		}
		//printf("Done\n");
	}
	if (regions & OTP_INC_CONFIG) {
		printf("programing configuration region ...\n");
		ret = otp_prog_image_region(&image_layout, OTP_REGION_CONF, force, reprog);
		if (ret != 0) {
			otp_err("OTP prog: config region programming failed");
			return ret;
		}
		//printf("Done\n");
	}
	if (regions & OTP_INC_STRAP) {
		printf("programing strap region ...\n");
		ret = otp_prog_strap_image(&image_layout, otpstrap, reprog);
		if (ret != 0) {
			otp_err("OTP prog: strap region programming failed");
			return ret;
		}
		//printf("Done\n");
	}
	if (regions & OTP_INC_STRAP_EXT) {
		printf("programing strap extension region ...\n");
		ret = otp_prog_strap_ext_image(&image_layout, force);
		if (ret != 0) {
			otp_err("OTP prog: strap_ext region programming failed");
			return ret;
		}
		//printf("Done\n");
	}
	if (regions & OTP_INC_CALIPTRA) {
		printf("programing caliptra region ...\n");
		ret = otp_prog_image_region(&image_layout, OTP_REGION_CALIPTRA, force, reprog);
		if (ret != 0) {
			otp_err("OTP prog: caliptra region programming failed");
			return ret;
		}
		//printf("Done\n");
	}
	if (regions & OTP_INC_USER) {
		printf("programing user region ...\n");
		ret = otp_prog_image_region(&image_layout, OTP_REGION_USER, force, reprog);
		if (ret != 0) {
			otp_err("OTP prog: user region programming failed");
			return ret;
		}
	}

	/*
	 * otp_prog_data() only reports whether the write call itself failed,
	 * never reads anything back - if a write-protected region's hardware
	 * silently drops writes instead of erroring, this can't tell a real
	 * write from a no-op, so say so instead of claiming a clean "OK".
	 */
	if (wp_bypassed)
		printf(ANSI_COLOR_YELLOW
		       "OTP prog: program done - skip-wp bypassed write-protect on some region(s);"
		       " their writes were not read back and cannot be confirmed"
		       ANSI_COLOR_RESET "\n");
	else
		printf(ANSI_COLOR_GREEN "OTP prog: program OK" ANSI_COLOR_RESET "\n");

	return OTP_SUCCESS;
}

/*
 * SHA384 over OTPROM~OTPSEC (all regions except OTPCAL and OTPPUF).
 * Computed from otp-ast2700-cptra-prov-step1.bin (ROM patch v9), with
 * OTPSTRAP words 0xe/0xf (see OTPSTRAP_ECCBRP_W_OFFSET/
 * OTPSTRAP_MT_STAGE_W_OFFSET below) masked to 0 - those two carry the
 * ECC/BRP enable fuse and manufacturing test stage records, which vary
 * independently of the provisioned image, so they're excluded from the
 * hash rather than pinned to one golden value.
 */
static unsigned char otp_rompatch_v9_hash[] =
	"\x99\xa1\x35\x09\x86\x1b\x01\xaa\x2f\x41\x5e\xf5\xd2\xdd\xac\x98"
	"\xca\xcb\xb5\x19\x46\xfe\x91\x80\xe8\x31\x8a\xa4\xec\x2f\x92\x5b"
	"\x28\x90\xec\x15\x31\x43\xca\x5c\x20\x64\xe1\x27\xc0\x9f\x4a\xda";

/*
 * OTP ROM region alone (0x0~0x3e0), independent of the combined
 * OTPROM~OTPSEC hash above - lets "otp test prov" pinpoint whether a
 * mismatch is isolated to ROM itself. Captured from the same provisioned
 * chip/run as otp_rompatch_v9_hash.
 */
static unsigned char otp_rom_hash[] =
	"\x4b\xce\x29\xaa\xa7\x1d\x15\x7d\x28\x95\xf2\xc2\x1a\x47\x61\xd0"
	"\xa0\x7b\x30\x35\xff\x3e\xa5\x48\xea\xbf\x14\x04\x0c\x16\x42\x3a"
	"\xea\x84\xdf\x13\xb1\x8d\x8d\xc2\xf7\xa6\x62\xe1\xee\x66\xf5\x0d";

/*
 * USR2/USR3 ranges, captured from the same provisioned chip/run as
 * otp_rompatch_v9_hash. Their address window is runtime-configurable (see
 * struct otp_region_protect's comment) rather than a fixed offset, so
 * otp_test_provision() reads start/size from the region-protect registers
 * before hashing.
 */
static unsigned char otp_usr2_hash[] =
	"\xfe\xfe\xaa\x4d\xb2\xa2\xb0\x91\xbe\x00\x46\xac\x1d\x7f\x84\x85"
	"\xf3\xd4\xb0\xf2\xfc\xf1\x58\x18\xa7\xe0\xa8\x0d\xf1\xf8\x45\x2e"
	"\x9a\x6d\x25\xa2\x81\x14\xfd\x9a\x3b\x29\x03\xbc\x03\x72\x8e\x1b";

static unsigned char otp_usr3_hash[] =
	"\x66\xd1\x07\x7d\x31\xda\x67\x52\x07\x39\x15\x84\xa0\xe4\x2c\x88"
	"\xb1\x6c\x04\x0e\x46\x83\xea\xce\x64\x4c\x27\xf8\xbc\x84\xd7\xc1"
	"\x2f\xab\xd6\x74\xa2\xc1\x5c\xb6\x64\xf6\xcf\xb7\x68\x5d\xf4\x0b";

#define OTP_ROM_PATCH_VERSION_ADDR	0x14c02180
#define OTP_ROM_PATCH_V9		0x3976

/* A1's ROM patch version register is one of these exact values, unlike A2's ASCII-ish encoding */
#define A1_OTP_ROM_PATCH_NONE		0x0
#define A1_OTP_ROM_PATCH_V1		0x3
#define A1_OTP_ROM_PATCH_V2		0x3276
#define A1_OTP_ROM_PATCH_V3		0x3376

/*
 * OTPSTRAP word 0xe: bit0 eccbrp_en (enable ecc/brp, except otpstrap/
 * otprbp), bit1 eccbrp_en_BK (redundant bank copy of bit0) - see
 * otp_ecc_hw_enable(), which burns both bits together.
 */
#define OTPSTRAP_ECCBRP_W_OFFSET	0xe
#define OTPSTRAP_ECCBRP_EN_BIT		BIT(0)
#define OTPSTRAP_ECCBRP_EN_BK_BIT	BIT(1)
#define OTPSTRAP_ECCBRP_BURN_VALUE	(OTPSTRAP_ECCBRP_EN_BIT | OTPSTRAP_ECCBRP_EN_BK_BIT)

/*
 * OTPSTRAP word 0xf: six 2-bit manufacturing test stage records, stage 1
 * at bits[1:0] through stage 6 at bits[11:10]; bits[15:12] reserved.
 */
#define OTPSTRAP_MT_STAGE_W_OFFSET	0xf
#define OTPSTRAP_MT_STAGE_COUNT		6
#define OTPSTRAP_MT_STAGE_FIELD(val, stage)	(((val) >> ((stage) * 2)) & 0x3)

static void otp_print_strap_eccbrp(u16 eccbrp)
{
	printf("OTPSTRAP eccbrp_en (word 0x%x): eccbrp_en=%s  eccbrp_en_BK=%s\n",
	       OTPSTRAP_ECCBRP_W_OFFSET,
	       (eccbrp & OTPSTRAP_ECCBRP_EN_BIT) ? "yes" : "no",
	       (eccbrp & OTPSTRAP_ECCBRP_EN_BK_BIT) ? "yes" : "no");
}

static void otp_print_strap_mt_stage(u16 mt_stage)
{
	printf("OTPSTRAP MT stage records (word 0x%x):\n", OTPSTRAP_MT_STAGE_W_OFFSET);
	for (int stage = 0; stage < OTPSTRAP_MT_STAGE_COUNT; stage++)
		printf("stage%-3d", stage + 1);
	printf("\n");
	for (int stage = 0; stage < OTPSTRAP_MT_STAGE_COUNT; stage++)
		printf("--------");
	printf("\n");
	for (int stage = 0; stage < OTPSTRAP_MT_STAGE_COUNT; stage++)
		printf("0x%-6x", OTPSTRAP_MT_STAGE_FIELD(mt_stage, stage));
	printf("\n");
}

/*
 * Raw, undecoded SCU1 ROM patch version register: native readl() or, when
 * OTP/SCU ownership is locked to BootMCU, the IPC equivalent - decoding
 * differs between A1 and A2 (see otp_print_rom_patch_version()), so this
 * just hands back whichever backend answered.
 */
int otp_get_rom_patch_version(u32 *version)
{
	if (otp_use_ipc())
		return otp_ipc_get_rom_patch_version(version);

	*version = readl(OTP_ROM_PATCH_VERSION_ADDR);

	return 0;
}

/*
 * Highest ROM patch version using the pre-shadow OTPSTRAP layout (no RBP
 * backup words, see OTP_ROM_PATCH_V9 above) - anything newer adds the
 * OTPSTRAP shadow in the RBP region (OTPRBP_STRAP_*_BK, see
 * patch_otpstrap_init() in bootmcu_a2's rom_patch_3_payload.c).
 */
#define OTP_ROM_PATCH_LEGACY_VER_MAX	9

/*
 * False for any version at or below OTP_ROM_PATCH_LEGACY_VER_MAX, true for
 * anything newer. A2 packs the version as ASCII ("v9" = 0x3976, two-digit
 * versions like "v11" = 0x313176, ...) little-endian into the register, so
 * this parses the digits after 'v' instead of hardcoding one constant per
 * version. Anything else - no patch, a read failure, A1's non-ASCII
 * encoding, or an unrecognized pattern - is treated as being at or below
 * OTP_ROM_PATCH_LEGACY_VER_MAX (no shadow).
 */
static bool otp_rom_patch_has_strap_shadow(void)
{
	char ver_str[5] = { 0 };
	u32 ver;
	int ver_num;

	if (info_cb.version != OTP_AST2700_A2)
		return false;

	if (otp_get_rom_patch_version(&ver) || ver == 0 || (ver & 0xff) != 'v')
		return false;

	memcpy(ver_str, &ver, sizeof(ver));
	ver_num = simple_strtoul(ver_str + 1, NULL, 10);

	return !(ver_num <= OTP_ROM_PATCH_LEGACY_VER_MAX);
}

static void otp_print_rom_patch_version(void)
{
	u32 ver;
	const char *str;

	if (otp_get_rom_patch_version(&ver)) {
		otp_err("Failed to read ROM patch version");
		return;
	}

	if (info_cb.version == OTP_AST2700_A2) {
		if (ver == 0x0)
			printf("ROM patch: None\n");
		else if ((ver & 0xff) == 'v')
			printf("ROM patch: %.4s\n", (char *)&ver);
		else
			printf("ROM patch: Unknown (0x%x)\n", ver);
		return;
	}

	switch (ver) {
	case A1_OTP_ROM_PATCH_NONE:
		str = "None";
		break;
	case A1_OTP_ROM_PATCH_V1:
		str = "v1";
		break;
	case A1_OTP_ROM_PATCH_V2:
		str = "v2";
		break;
	case A1_OTP_ROM_PATCH_V3:
		str = "v3";
		break;
	default:
		str = "Unknown";
		break;
	}
	printf("ROM patch: %s\n", str);
}

/* Reads OTPSTRAP's MT stage word directly, for "otp info mt-stage" */
static int otp_print_mt_stage_info(void)
{
	u16 mt_stage;
	int ret;

	ret = otp_read_strap(OTPSTRAP_MT_STAGE_W_OFFSET, &mt_stage);
	if (ret) {
		otp_err("Failed to read OTPSTRAP MT stage word");
		return OTP_FAILURE;
	}

	otp_print_strap_mt_stage(mt_stage);

	return OTP_SUCCESS;
}

/*
 * OTPCAL word 0x12: start of the 48-byte (24-word) vendor key hash. Its
 * first two words identify which HSM solution signed the provisioning
 * image.
 */
#define CAL_VENDOR_KEY_HASH_OFFSET	0x12
#define CAL_VENDOR_KEY_HASH_DUAL_HSM	0xddd4b37b
#define CAL_VENDOR_KEY_HASH_SINGLE_HSM	0x428d18b0

int otp_print_hsm_info(void)
{
	u16 hash[2];
	u32 hash_prefix;
	const char *hsm_solution;
	int ret;

	ret = otp_read_multi(CAL_REGION_START_ADDR + CAL_VENDOR_KEY_HASH_OFFSET, hash,
			     ARRAY_SIZE(hash));
	if (ret) {
		otp_err("Failed to read vendor key hash");
		return OTP_FAILURE;
	}

	hash_prefix = ((u32)be16_to_cpu(hash[0]) << 16) | be16_to_cpu(hash[1]);

	if (hash_prefix == CAL_VENDOR_KEY_HASH_DUAL_HSM)
		hsm_solution = "Dual-HSM";
	else if (hash_prefix == CAL_VENDOR_KEY_HASH_SINGLE_HSM)
		hsm_solution = "Single-HSM";
	else
		hsm_solution = "unknown";

	printf("Vendor key hash: %04x%04x... (%s)\n",
	       be16_to_cpu(hash[0]), be16_to_cpu(hash[1]), hsm_solution);

	return OTP_SUCCESS;
}

/*
 * Reads every OTPMISCREG region-protect register. Natively, GET_REGION_PROTECT
 * fetches the whole struct in one ioctl. Over IPC, struct otp_region_protect's
 * 33 fields don't fit in one 8-word mailbox message, so it's fetched as 9
 * smaller group calls instead (see enum otp_region_protect_group) and
 * reassembled here, field order matching each group's declaration comment.
 */
static int otp_get_region_protect(struct otp_region_protect *prot)
{
	u32 v[4];

	if (otp_use_ipc()) {
		if (otp_ipc_get_region_protect(OTP_PROT_GROUP_FIXED, v, 4))
			return OTP_FAILURE;
		prot->rom_patch = v[0];
		prot->otpcfg = v[1];
		prot->otpstrap = v[2];
		prot->strap_ext = v[3];

		if (otp_ipc_get_region_protect(OTP_PROT_GROUP_RBP, v, 4))
			return OTP_FAILURE;
		prot->rbp_soc_svn = v[0];
		prot->rbp_soc_keyretire = v[1];
		prot->rbp_calip_svn = v[2];
		prot->rbp_calip_keyretire = v[3];

		if (otp_ipc_get_region_protect(OTP_PROT_GROUP_SECURE_VAL, v, 4))
			return OTP_FAILURE;
		prot->secure0 = v[0];
		prot->secure1 = v[1];
		prot->secure2 = v[2];
		prot->secure3 = v[3];

		if (otp_ipc_get_region_protect(OTP_PROT_GROUP_SECURE_RANGE, v, 4))
			return OTP_FAILURE;
		prot->secure0_range = v[0];
		prot->secure1_range = v[1];
		prot->secure2_range = v[2];
		prot->secure3_range = v[3];

		if (otp_ipc_get_region_protect(OTP_PROT_GROUP_USR_VAL, v, 4))
			return OTP_FAILURE;
		prot->usr0 = v[0];
		prot->usr1 = v[1];
		prot->usr2 = v[2];
		prot->usr3 = v[3];

		if (otp_ipc_get_region_protect(OTP_PROT_GROUP_USR_RANGE, v, 4))
			return OTP_FAILURE;
		prot->usr0_range = v[0];
		prot->usr1_range = v[1];
		prot->usr2_range = v[2];
		prot->usr3_range = v[3];

		if (otp_ipc_get_region_protect(OTP_PROT_GROUP_CALIPTRA_VAL, v, 4))
			return OTP_FAILURE;
		prot->caliptra0 = v[0];
		prot->caliptra1 = v[1];
		prot->caliptra2 = v[2];
		prot->caliptra3 = v[3];

		if (otp_ipc_get_region_protect(OTP_PROT_GROUP_CALIPTRA_RANGE, v, 4))
			return OTP_FAILURE;
		prot->caliptra0_range = v[0];
		prot->caliptra1_range = v[1];
		prot->caliptra2_range = v[2];
		prot->caliptra3_range = v[3];

		if (otp_ipc_get_region_protect(OTP_PROT_GROUP_PUF, v, 1))
			return OTP_FAILURE;
		prot->puf = v[0];

		return OTP_SUCCESS;
	}

	if (misc_ioctl(otp_dev, GET_REGION_PROTECT, prot))
		return OTP_FAILURE;

	return OTP_SUCCESS;
}

/* Underline separating a table's header row from its data rows. */
static void otp_print_protect_sep(int len)
{
	printf("  ");
	while (len-- > 0)
		printf("_");
	printf("\n");
}

/*
 * Region column widened to 20 and a blank filler after Write, matching the
 * Lock/WEN/REN and RLock/WLock tables' layout, so all three tables' Start/
 * End columns land in the same place.
 */
static void otp_print_static_row(const char *name, int has_read, int read_prot, int write_prot,
				 u32 start, u32 end)
{
	if (has_read)
		printf("  %-20s %-8d%-8d%-6s0x%04x    0x%04x\n", name, read_prot, write_prot,
		       "", start, end);
	else
		printf("  %-20s %-8s%-8d%-6s0x%04x    0x%04x\n", name, "-", write_prot,
		       "", start, end);
}

/*
 * secure/usr/caliptra's START_OFFSET field is relative to that group's own
 * fixed base (e.g. USER_REGION_START_ADDR for usr0-3) rather than OTP
 * address 0, so base is added in to show the same global OTP word offset
 * "otp read"/"otp pb" use. ROM_PATCH/OTPCFG/OTPSTRAP/STRAP_EXT/RBP_* have
 * no hardware range register at all - range is a base-0
 * otp_prot_fixed_range() instead (see its own comment), so base there is
 * always 0. end is exclusive (start + size), matching this file's
 * existing START_ADDR/END_ADDR region-boundary convention.
 */
static void otp_print_protect_row(const char *name, u32 value, u32 range, u32 base)
{
	u32 start = base + OTP_PROT_RANGE_START(range);

	printf("  %-20s 0x%02x    0x%02x    %-6d0x%04x    0x%04x\n", name,
	       value & OTP_PROT_REN_MASK,
	       (value & OTP_PROT_WEN_MASK) >> 8,
	       !!(value & OTP_PROT_LOCK_BIT),
	       start, start + OTP_PROT_RANGE_SIZE(range));
}

/*
 * PUF has no combined region-wide LOCK bit and no per-master WEN/REN mask -
 * sw_puf/hw_puf each just get their own single read-lock and write-lock
 * bit, so this gets its own header (RLock/WLock) rather than reusing the
 * Lock/WEN/REN table's columns, which mean "enabled" rather than "locked".
 * The trailing "" is an unlabeled filler, just wide enough to make up for
 * having one fewer value column than the Lock/WEN/REN table, so Start/End
 * land in the same place in both.
 */
static void otp_print_puf_row(const char *name, int rlock, int wlock, u32 start, u32 end)
{
	printf("  %-20s %-8d%-8d%-6s0x%04x    0x%04x\n", name, rlock, wlock, "", start, end);
}

/*
 * "otp info prot": static protect is OTPCFG word 0 (fuse, permanent) - read
 * fresh here rather than reusing info_cb.pro_sts, so this command is
 * self-contained and doesn't depend on do_ast_otp()'s dispatch-time
 * refresh of that global. Dynamic protect is the OTPMISCREG lock/wen/ren
 * registers (SoC-side, settable at runtime until their own LOCK bit is
 * set) - native ioctl or IPC/BootMCU, whichever otp_get_region_protect()
 * picks.
 */
static int otp_print_protect_info(void)
{
	union otp_pro_sts s;
	struct otp_region_protect prot;
	u16 otp_conf0 = 0;
	u32 range;
	int ret;

	ret = otp_read_conf(0, &otp_conf0);
	if (ret) {
		otp_err("Failed to read OTPCFG word 0 for static protect status");
		return OTP_FAILURE;
	}
	s.value = otp_conf0;

	printf("Static protect (OTPCFG word 0, fuse - permanent):\n");
	printf("  %-20s %-8s%-8s%-6s%-10s%s\n", "Region", "RLock", "WLock", "", "Start", "End");
	otp_print_protect_sep(59);
	/* Rows below are in offset order; mem_lock covers the whole OTP (ties
	 * rom's start at 0x0) so it's listed first as the broadest of the two.
	 */
	otp_print_static_row("mem_lock", 0, 0, s.fields.mem_lock,
			     ROM_REGION_START_ADDR, HW_PUF_REGION_END_ADDR);
	otp_print_static_row("rom", 1, s.fields.r_prot_rom, s.fields.w_prot_rom,
			     ROM_REGION_START_ADDR, ROM_REGION_END_ADDR);
	otp_print_static_row("rbp", 0, 0, s.fields.w_prot_rbp,
			     RBP_REGION_START_ADDR, RBP_REGION_END_ADDR);
	otp_print_static_row("conf", 1, s.fields.r_prot_conf, s.fields.w_prot_conf,
			     CONF_REGION_START_ADDR, CONF_REGION_END_ADDR);
	otp_print_static_row("strap", 1, s.fields.r_prot_strap, s.fields.w_prot_strap,
			     STRAP_REGION_START_ADDR, STRAP_REGION_END_ADDR);
	otp_print_static_row("strap_ext", 1, s.fields.r_prot_strap_ext, s.fields.w_prot_strap_ext,
			     STRAPEXT_REGION_START_ADDR, STRAPEXT_REGION_END_ADDR);
	otp_print_static_row("cptra", 1, s.fields.r_prot_cal, s.fields.w_prot_cal,
			     CAL_REGION_START_ADDR, CAL_REGION_END_ADDR);
	otp_print_static_row("puf", 0, 0, s.fields.w_prot_puf,
			     SW_PUF_REGION_START_ADDR, HW_PUF_REGION_END_ADDR);

	printf("\nDynamic protect (OTP control registers, per-boot - settable until locked):\n");
	if (otp_get_region_protect(&prot)) {
		otp_err("Failed to read OTP region-protect registers");
		return OTP_FAILURE;
	}

	printf("  %-20s %-8s%-8s%-6s%-10s%s\n", "Region", "REN", "WEN", "Lock", "Start", "End");
	otp_print_protect_sep(59);
	/*
	 * Offset order. RBP_* have no *_RANGE register (unlike secure/usr/
	 * caliptra - see struct otp_region_protect's comment); their fixed
	 * word sub-ranges within the RBP region are hardcoded here instead.
	 */
	range = otp_prot_fixed_range(ROM_REGION_START_ADDR, ROM_REGION_END_ADDR);
	otp_print_protect_row("ROM_PATCH", prot.rom_patch, range, 0);
	range = otp_prot_fixed_range(RBP_SOC_KEYRETIRE_START, RBP_SOC_KEYRETIRE_END);
	otp_print_protect_row("RBP_SOC_KEYRETIRE", prot.rbp_soc_keyretire, range, 0);
	range = otp_prot_fixed_range(RBP_CALIP_KEYRETIRE_START, RBP_CALIP_KEYRETIRE_END);
	otp_print_protect_row("RBP_CALIP_KEYRETIRE", prot.rbp_calip_keyretire, range, 0);
	range = otp_prot_fixed_range(RBP_SOC_SVN_START, RBP_SOC_SVN_END);
	otp_print_protect_row("RBP_SOC_SVN", prot.rbp_soc_svn, range, 0);
	range = otp_prot_fixed_range(RBP_CALIP_SVN_START, RBP_CALIP_SVN_END);
	otp_print_protect_row("RBP_CALIP_SVN", prot.rbp_calip_svn, range, 0);
	range = otp_prot_fixed_range(CONF_REGION_START_ADDR, CONF_REGION_END_ADDR);
	otp_print_protect_row("OTPCFG", prot.otpcfg, range, 0);
	range = otp_prot_fixed_range(STRAP_REGION_START_ADDR, STRAP_REGION_END_ADDR);
	otp_print_protect_row("OTPSTRAP", prot.otpstrap, range, 0);
	range = otp_prot_fixed_range(STRAPEXT_REGION_START_ADDR, STRAPEXT_REGION_END_ADDR);
	otp_print_protect_row("STRAP_EXT", prot.strap_ext, range, 0);
	otp_print_protect_row("USR0", prot.usr0, prot.usr0_range, USER_REGION_START_ADDR);
	otp_print_protect_row("USR1", prot.usr1, prot.usr1_range, USER_REGION_START_ADDR);
	otp_print_protect_row("USR2", prot.usr2, prot.usr2_range, USER_REGION_START_ADDR);
	otp_print_protect_row("USR3", prot.usr3, prot.usr3_range, USER_REGION_START_ADDR);
	otp_print_protect_row("SECURE0", prot.secure0, prot.secure0_range, SEC_REGION_START_ADDR);
	otp_print_protect_row("SECURE1", prot.secure1, prot.secure1_range, SEC_REGION_START_ADDR);
	otp_print_protect_row("SECURE2", prot.secure2, prot.secure2_range, SEC_REGION_START_ADDR);
	otp_print_protect_row("SECURE3", prot.secure3, prot.secure3_range, SEC_REGION_START_ADDR);
	otp_print_protect_row("CALIPTRA0", prot.caliptra0, prot.caliptra0_range,
			      CAL_REGION_START_ADDR);
	otp_print_protect_row("CALIPTRA1", prot.caliptra1, prot.caliptra1_range,
			      CAL_REGION_START_ADDR);
	otp_print_protect_row("CALIPTRA2", prot.caliptra2, prot.caliptra2_range,
			      CAL_REGION_START_ADDR);
	otp_print_protect_row("CALIPTRA3", prot.caliptra3, prot.caliptra3_range,
			      CAL_REGION_START_ADDR);

	printf("\n  %-20s %-8s%-8s%-6s%-10s%s\n", "Region", "RLock", "WLock", "", "Start", "End");
	otp_print_protect_sep(59);
	otp_print_puf_row("SW_PUF", !!(prot.puf & OTP_PROT_SW_PUF_RLOCK_BIT),
			  !!(prot.puf & OTP_PROT_SW_PUF_WLOCK_BIT),
			  SW_PUF_REGION_START_ADDR, SW_PUF_REGION_END_ADDR);
	otp_print_puf_row("HW_PUF", !!(prot.puf & OTP_PROT_HW_PUF_RLOCK_BIT),
			  !!(prot.puf & OTP_PROT_HW_PUF_WLOCK_BIT),
			  HW_PUF_REGION_START_ADDR, HW_PUF_REGION_END_ADDR);

	return OTP_SUCCESS;
}

/* Streams [addr, addr + count) through SHA384 in OTP_IPC_READ_MAX_WORDS
 * chunks, same read pattern as otp_test_provision()'s OTPROM~OTPSEC hash.
 */
static int otp_hash_range(u32 addr, u32 count, u8 *digest)
{
	sha512_context ctx;
	u16 buf[OTP_IPC_READ_MAX_WORDS];
	int remaining, chunk;

	sha384_starts(&ctx);
	remaining = count;
	while (remaining > 0) {
		chunk = remaining > ARRAY_SIZE(buf) ? ARRAY_SIZE(buf) : remaining;
		if (otp_read_multi(addr, buf, chunk) != OTP_SUCCESS) {
			printf("OTP read failed at offset 0x%x\n", addr);
			return OTP_FAILURE;
		}

		sha384_update(&ctx, (uint8_t *)buf, chunk * sizeof(buf[0]));
		addr += chunk;
		remaining -= chunk;
	}
	sha384_finish(&ctx, digest);

	return OTP_SUCCESS;
}

static int otp_test_provision(void)
{
	sha512_context ctx;
	struct otp_region_protect prot;
	uint8_t digest[SHA384_SUM_LEN];
	u16 buf[OTP_IPC_READ_MAX_WORDS];
	u16 strap_eccbrp = 0, strap_mt_stage = 0;
	u32 eccbrp_addr, mt_stage_addr;
	u32 usr2_start, usr2_size, usr3_start, usr3_size;
	int remaining, chunk;
	int i, j;
	int rom_patch_ver;
	bool rom_patch_ok, hash_ok, rom_hash_ok, usr2_hash_ok, usr3_hash_ok;
	bool otpcal_ok, otppuf_ok, read_failed;
	struct {
		const char *name;
		bool ok;
	} tests[7];
	bool all_ok;

	/* Check ROM patch version */
	rom_patch_ver = readl(OTP_ROM_PATCH_VERSION_ADDR);
	rom_patch_ok = (rom_patch_ver == OTP_ROM_PATCH_V9);
	if (rom_patch_ok)
		printf("ROM patch version v9 detected\n");
	else
		printf("ROM patch version mismatch: 0x%x, expected v9 (0x%x)\n",
		       rom_patch_ver, OTP_ROM_PATCH_V9);

	eccbrp_addr = STRAP_REGION_START_ADDR + OTPSTRAP_ECCBRP_W_OFFSET;
	mt_stage_addr = STRAP_REGION_START_ADDR + OTPSTRAP_MT_STAGE_W_OFFSET;

	/* SHA384 over OTPROM~OTPSEC (all regions except OTPCAL and OTPPUF) */
	read_failed = false;
	sha384_starts(&ctx);
	i = ROM_REGION_START_ADDR;
	remaining = SEC_REGION_END_ADDR - ROM_REGION_START_ADDR;
	while (remaining > 0) {
		chunk = remaining > ARRAY_SIZE(buf) ? ARRAY_SIZE(buf) : remaining;
		if (otp_read_multi(i, buf, chunk) != OTP_SUCCESS) {
			printf("OTP read failed at offset 0x%x\n", i);
			read_failed = true;
			break;
		}

		/* Capture, then mask out before hashing - see comment above
		 * otp_rompatch_v9_hash.
		 */
		if (eccbrp_addr >= (u32)i && eccbrp_addr < (u32)(i + chunk)) {
			strap_eccbrp = buf[eccbrp_addr - i];
			buf[eccbrp_addr - i] = 0;
		}
		if (mt_stage_addr >= (u32)i && mt_stage_addr < (u32)(i + chunk)) {
			strap_mt_stage = buf[mt_stage_addr - i];
			buf[mt_stage_addr - i] = 0;
		}

		sha384_update(&ctx, (uint8_t *)buf, chunk * sizeof(buf[0]));
		i += chunk;
		remaining -= chunk;
	}

	if (read_failed) {
		hash_ok = false;
	} else {
		sha384_finish(&ctx, digest);

		hash_ok = (memcmp(otp_rompatch_v9_hash, digest, SHA384_SUM_LEN) == 0);
		if (hash_ok) {
			printf("OTPROM~OTPSEC hash check passed\n");
			otp_print_strap_eccbrp(strap_eccbrp);
			otp_print_strap_mt_stage(strap_mt_stage);
		} else {
			printf("OTP hash mismatch (OTPROM~OTPSEC)\n");
			printf("expected digest:\n");
			buf_print((u8 *)otp_rompatch_v9_hash, SHA384_SUM_LEN);
			printf("computed digest:\n");
			buf_print(digest, SHA384_SUM_LEN);
		}
	}

	/* OTP ROM region alone - see otp_rom_hash's own comment */
	rom_hash_ok = (otp_hash_range(ROM_REGION_START_ADDR, OTP_ROM_REGION_SIZE, digest) ==
		       OTP_SUCCESS) &&
		      (memcmp(otp_rom_hash, digest, SHA384_SUM_LEN) == 0);
	if (rom_hash_ok) {
		printf("ROM hash check passed\n");
	} else {
		printf("OTP hash mismatch (ROM)\n");
		printf("expected digest:\n");
		buf_print((u8 *)otp_rom_hash, SHA384_SUM_LEN);
		printf("computed digest:\n");
		buf_print(digest, SHA384_SUM_LEN);
	}

	/*
	 * USR2/USR3 hashes - see otp_usr2_hash's own comment. Address window
	 * comes from the region-protect registers, not a fixed offset.
	 */
	if (otp_get_region_protect(&prot)) {
		otp_err("Failed to read OTP region-protect registers");
		usr2_hash_ok = false;
		usr3_hash_ok = false;
	} else {
		usr2_start = USER_REGION_START_ADDR + OTP_PROT_RANGE_START(prot.usr2_range);
		usr2_size = OTP_PROT_RANGE_SIZE(prot.usr2_range);
		usr3_start = USER_REGION_START_ADDR + OTP_PROT_RANGE_START(prot.usr3_range);
		usr3_size = OTP_PROT_RANGE_SIZE(prot.usr3_range);

		usr2_hash_ok = usr2_size &&
			       otp_hash_range(usr2_start, usr2_size, digest) == OTP_SUCCESS &&
			       memcmp(otp_usr2_hash, digest, SHA384_SUM_LEN) == 0;
		if (usr2_hash_ok)
			printf("USR2 hash check passed\n");
		else
			printf("OTP hash mismatch (USR2)\n");

		usr3_hash_ok = usr3_size &&
			       otp_hash_range(usr3_start, usr3_size, digest) == OTP_SUCCESS &&
			       memcmp(otp_usr3_hash, digest, SHA384_SUM_LEN) == 0;
		if (usr3_hash_ok)
			printf("USR3 hash check passed\n");
		else
			printf("OTP hash mismatch (USR3)\n");
	}

	/* OTPCAL per-field validation */
	otpcal_ok = true;
	i = 0;
	remaining = 0x292;
	while (remaining > 0 && otpcal_ok) {
		chunk = remaining > ARRAY_SIZE(buf) ? ARRAY_SIZE(buf) : remaining;
		if (otp_read_multi(CAL_REGION_START_ADDR + i, buf, chunk) != OTP_SUCCESS) {
			printf("OTPCAL read failed at offset 0x%x\n", i);
			otpcal_ok = false;
			break;
		}

		for (j = 0; j < chunk; j++, i++) {
			if (i < 0x12) {
				if (buf[j] != 0) {
					printf("OTPCAL[0x%03x] should be zero but is 0x%04x\n",
					       i, buf[j]);
					otpcal_ok = false;
					break;
				}
			} else if ((i >= 0x12 && i <= 0x2a) ||
				   i == 0x36 ||
				   (i >= 0x38 && i <= 0x3f) ||
				   i == 0x62 ||
				   (i >= 0x262 && i <= 0x291)) {
				if (buf[j] == 0) {
					printf("OTPCAL[0x%03x] should be non-zero but is 0\n", i);
					otpcal_ok = false;
					break;
				}
			}
		}

		remaining -= chunk;
	}
	if (otpcal_ok)
		printf("OTPCAL region is valid\n");

	/* OTPPUF: each 4-byte chunk must be non-zero */
	otppuf_ok = true;
	i = 0;
	remaining = OTP_SWPUF_REGION_SIZE;
	while (remaining > 0 && otppuf_ok) {
		chunk = remaining > ARRAY_SIZE(buf) ? ARRAY_SIZE(buf) : remaining;
		if (otp_read_multi(SW_PUF_REGION_START_ADDR + i, buf, chunk) != OTP_SUCCESS) {
			printf("OTPPUF read failed at offset 0x%x\n", i);
			otppuf_ok = false;
			break;
		}

		for (j = 0; j + 1 < chunk; j += 2) {
			if (buf[j] == 0 && buf[j + 1] == 0) {
				printf("OTPPUF has zero 4-byte chunk at offset 0x%x\n", i + j);
				otppuf_ok = false;
				break;
			}
		}

		i += chunk;
		remaining -= chunk;
	}
	if (otppuf_ok)
		printf("OTPPUF region is valid\n");

	tests[0].name = "ROM patch version";
	tests[0].ok = rom_patch_ok;
	tests[1].name = "OTPROM~OTPSEC hash";
	tests[1].ok = hash_ok;
	tests[2].name = "ROM hash";
	tests[2].ok = rom_hash_ok;
	tests[3].name = "USR2 hash";
	tests[3].ok = usr2_hash_ok;
	tests[4].name = "USR3 hash";
	tests[4].ok = usr3_hash_ok;
	tests[5].name = "OTPCAL region";
	tests[5].ok = otpcal_ok;
	tests[6].name = "OTPPUF region";
	tests[6].ok = otppuf_ok;

	all_ok = true;
	printf("\n=== OTP Provision Test Summary ===\n");
	for (i = 0; i < ARRAY_SIZE(tests); i++) {
		printf("  %-24s %s\n", tests[i].name, tests[i].ok ? "PASS" : "FAIL");
		all_ok = all_ok && tests[i].ok;
	}

	if (!all_ok)
		return OTP_FAILURE;

	printf("This chip is provisioned successfully !!!\n");

	return OTP_SUCCESS;
}

static int do_otpinfo(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	if (argc != 2 && argc != 3) {
		otp_err("otp info: bad argc %d", argc);
		return CMD_RET_USAGE;
	}

	if (!strcmp(argv[1], "rbp")) {
		otp_print_rbp_info();
	} else if (!strcmp(argv[1], "conf")) {
		otp_print_conf_info();
	} else if (!strcmp(argv[1], "strap")) {
		otp_print_strap_info();
	} else if (!strcmp(argv[1], "strap-ext")) {
		otp_print_strap_ext_info();
	} else if (!strcmp(argv[1], "key")) {
		otp_print_key_info();
	} else if (!strcmp(argv[1], "rompatch")) {
		otp_print_rom_patch_version();
	} else if (!strcmp(argv[1], "mt-stage")) {
		otp_print_mt_stage_info();
	} else if (!strcmp(argv[1], "hsm")) {
		otp_print_hsm_info();
	} else if (!strcmp(argv[1], "prot")) {
		return otp_print_protect_info() == OTP_SUCCESS ? CMD_RET_SUCCESS : CMD_RET_FAILURE;
	} else {
		otp_err("otp info: unknown region '%s'", argv[1]);
		return CMD_RET_USAGE;
	}

	return CMD_RET_SUCCESS;
}

static int do_otpread(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	u32 offset;
	int count;
	int ret;

	if (argc == 2 && !strcmp(argv[1], "all")) {
		ret = otp_print_all();
		return ret == OTP_SUCCESS ? CMD_RET_SUCCESS : CMD_RET_FAILURE;
	}

	if (argc == 4) {
		offset = simple_strtoul(argv[2], NULL, 16);
		count = simple_strtoul(argv[3], NULL, 16);
	} else if (argc == 3) {
		offset = simple_strtoul(argv[2], NULL, 16);
		count = 1;
	} else if (argc == 2) {
		/* region name only: dump the whole region from offset 0 */
		offset = 0;
		count = -1;
	} else {
		otp_err("otp read: bad argc %d", argc);
		return CMD_RET_USAGE;
	}

	if (!strcmp(argv[1], "rom")) {
		ret = otp_print_rom(offset, count);
	} else if (!strcmp(argv[1], "rbp")) {
		ret = otp_print_rbp(offset, count);
	} else if (!strcmp(argv[1], "conf")) {
		ret = otp_print_conf(offset, count);
	} else if (!strcmp(argv[1], "strap")) {
		ret = otp_print_strap(offset, count);
	} else if (!strcmp(argv[1], "strap-pro")) {
		ret = otp_print_strap_pro(offset, count);
	} else if (!strcmp(argv[1], "strap-ext")) {
		ret = otp_print_strap_ext(offset, count);
	} else if (!strcmp(argv[1], "strap-ext-vld")) {
		ret = otp_print_strap_ext_valid(offset, count);
	} else if (!strcmp(argv[1], "u-data")) {
		ret = otp_print_user_data(offset, count);
	} else if (!strcmp(argv[1], "s-data")) {
		ret = otp_print_sec_data(offset, count);
	} else if (!strcmp(argv[1], "cptra")) {
		ret = otp_print_cptra(offset, count);
	} else if (!strcmp(argv[1], "puf")) {
		ret = otp_print_puf(offset, count);
	} else {
		otp_err("otp read: unknown region '%s'", argv[1]);
		return CMD_RET_USAGE;
	}

	if (ret == OTP_SUCCESS)
		return CMD_RET_SUCCESS;
	return CMD_RET_USAGE;
}

static int do_otppatch(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	phys_addr_t addr;
	u32 offset;
	size_t size;
	int ret;

	if (argc != 5)
		return CMD_RET_USAGE;

	/* Drop the cmd */
	argc--;
	argv++;

	if (!strcmp(argv[0], "prog")) {
		addr = simple_strtoul(argv[1], NULL, 16);
		offset = simple_strtoul(argv[2], NULL, 16);
		size = simple_strtoul(argv[3], NULL, 16);

		ret = otp_patch_prog((u64)addr, offset, (u32)size);

	} else if (!strcmp(argv[0], "enable")) {
		offset = simple_strtoul(argv[2], NULL, 16);
		size = simple_strtoul(argv[3], NULL, 16);

		if (!strcmp(argv[1], "pre"))
			ret = otp_patch_enable_pre(offset, size);

		else if (!strcmp(argv[1], "post"))
			ret = otp_patch_enable_post(offset, size);

		else
			return CMD_RET_USAGE;
	}

	if (ret == OTP_SUCCESS)
		return CMD_RET_SUCCESS;
	else if (ret == OTP_FAILURE)
		return CMD_RET_FAILURE;
	else
		return CMD_RET_USAGE;
}

static int do_otpprog(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	phys_addr_t addr;
	int ret;
	int nconfirm = 0;
	bool force = false;
	bool skip_wp = false;
	/* re-assert a word already equal to the image's value instead of skipping it */
	bool reprog = false;
	/* <region>: program only this one OTP_INC_* region out of the image instead of all of it */
	u32 region_filter = 0;
	int next = 1;

	while (argc > next) {
		if (!strcmp(argv[next], "o"))
			nconfirm = 1;
		else if (!strcmp(argv[next], "force"))
			force = true;
		else if (!strcmp(argv[next], "skip-wp"))
			skip_wp = true;
		else if (!strcmp(argv[next], "reprog"))
			reprog = true;
		else if (!strcmp(argv[next], "rom"))
			region_filter = OTP_INC_ROM;
		else if (!strcmp(argv[next], "rbp"))
			region_filter = OTP_INC_RBP;
		else if (!strcmp(argv[next], "conf"))
			region_filter = OTP_INC_CONFIG;
		else if (!strcmp(argv[next], "strap"))
			region_filter = OTP_INC_STRAP;
		else if (!strcmp(argv[next], "strap-ext"))
			region_filter = OTP_INC_STRAP_EXT;
		else if (!strcmp(argv[next], "s-data"))
			region_filter = OTP_INC_SECURE;
		else if (!strcmp(argv[next], "cptra"))
			region_filter = OTP_INC_CALIPTRA;
		else if (!strcmp(argv[next], "u-data"))
			region_filter = OTP_INC_USER;
		else
			break;
		next++;
	}

	if (argc != next + 1) {
		otp_err("otp prog: bad argc %d", argc);
		return CMD_RET_USAGE;
	}

	addr = simple_strtoul(argv[next], NULL, 16);
	ret = otp_prog_image(addr, nconfirm, force, skip_wp, region_filter, reprog);

	if (ret == OTP_SUCCESS)
		return CMD_RET_SUCCESS;
	else if (ret == OTP_FAILURE)
		return CMD_RET_FAILURE;
	else
		return CMD_RET_USAGE;
}

/* Maps otp_prog_data()'s otp_region to its ECC-policy region ID. */
static int otp_prog_region_ecc_id(int mode, u32 *id)
{
	switch (mode) {
	case OTP_REGION_ROM:
		*id = OTP_REGION_ID_ROM;
		break;
	case OTP_REGION_RBP:
		*id = OTP_REGION_ID_RBP;
		break;
	case OTP_REGION_CONF:
		*id = OTP_REGION_ID_CFG;
		break;
	case OTP_REGION_STRAP:
		*id = OTP_REGION_ID_STRAP;
		break;
	case OTP_REGION_STRAP_EXT:
	case OTP_REGION_STRAP_EXT_VLD:
		*id = OTP_REGION_ID_STRAPEXT;
		break;
	case OTP_REGION_USER:
		*id = OTP_REGION_ID_USR;
		break;
	case OTP_REGION_SECURE:
		*id = OTP_REGION_ID_SEC;
		break;
	case OTP_REGION_CALIPTRA:
		*id = OTP_REGION_ID_CAL;
		break;
	default:
		return -1;
	}

	return 0;
}

/* Reads otp_w_offset's current value for whichever region otp_region selects. */
static int otp_prog_read_current(int mode, int otp_w_offset, u16 *value)
{
	switch (mode) {
	case OTP_REGION_ROM:
		return otp_read_rom(otp_w_offset, value);
	case OTP_REGION_RBP:
		return otp_read_rbp(otp_w_offset, value);
	case OTP_REGION_CONF:
		return otp_read_conf(otp_w_offset, value);
	case OTP_REGION_STRAP:
		return otp_read_strap(otp_w_offset, value);
	case OTP_REGION_STRAP_EXT:
		return otp_read_strap_ext(otp_w_offset, value);
	case OTP_REGION_STRAP_EXT_VLD:
		return otp_read_strap_ext_vld(otp_w_offset, value);
	case OTP_REGION_USER:
		return otp_read_data(otp_w_offset, value);
	case OTP_REGION_SECURE:
		return otp_read_secure(otp_w_offset, value);
	case OTP_REGION_CALIPTRA:
		return otp_read_cptra(otp_w_offset, value);
	default:
		return -1;
	}
}

/*
 * otp pb's safety net against incremental-program ECC corruption: if this
 * word already has data and this region's ECC is active, programming it
 * again would corrupt the parity locked in by whichever write set those
 * bits, with no indication beyond a later ECC read error. Refuse unless the
 * caller passed "force" to force it anyway. A failed readback (e.g. an
 * uncorrectable dual-bit ECC error) is treated the same as "already set" on
 * an ECC-active region - a read failure there usually means the word holds
 * conflicting data, not that it's empty, so it must not be waved through as
 * a clean slate. Also prints an upfront heads-up whenever this region's ECC
 * is active, even on a first write (no existing data, or "force" given),
 * since the word can never be safely reprogrammed with a different value
 * afterwards.
 */
static int otp_pb_check_repeat(int mode, int otp_w_offset, bool force)
{
	u16 current = 0;
	bool ecc_active = false;
	int read_ret;

	otp_region_ecc_active(mode, &ecc_active);
	if (ecc_active)
		printf(ANSI_COLOR_YELLOW
		       "Note: word 0x%x's region has ECC active - programmable once, no rewrites."
		       ANSI_COLOR_RESET "\n", otp_w_offset);

	if (force)
		return OTP_SUCCESS;

	read_ret = otp_prog_read_current(mode, otp_w_offset, &current);
	if (!read_ret && !current)
		return OTP_SUCCESS;

	if (!ecc_active)
		return OTP_SUCCESS;

	if (read_ret) {
		printf(ANSI_COLOR_RED
		       "Warning: word 0x%x failed to read back (likely an uncorrectable ECC error from existing data), ECC active - rewrite would corrupt it. Use \"force\" to override."
		       ANSI_COLOR_RESET "\n", otp_w_offset);
		return OTP_FAILURE;
	}

	printf(ANSI_COLOR_RED
	       "Warning: word 0x%x=0x%x already set, ECC active - rewrite would corrupt it. Use \"force\" to override."
	       ANSI_COLOR_RESET "\n", otp_w_offset, current);

	return OTP_FAILURE;
}

/*
 * Mirrors OTPSTRAP's write-protect words (0x420/0x421) into their RBP
 * shadow (OTPRBP_STRAP_WR_PROT_LSB/MSB_BK) - the ROM patch halts the next
 * boot if primary and shadow ever disagree, so the two must always match.
 * Only called at strap-pro time (see caller).
 *
 * No ECC check: RBP's ecc_supported is hardcoded false, so it's always a
 * no-op here.
 */
static int otp_prog_strap_wrprot_shadow(int nconfirm, bool debug)
{
	u16 wp_lsb, wp_msb;
	int ret;

	if (otp_read_strap(0, &wp_lsb) || otp_read_strap(1, &wp_msb)) {
		otp_err("OTP strap shadow: failed to read OTPSTRAP write-protect words");
		return OTP_FAILURE;
	}

	printf("The following RBP shadow words will be programmed:\n");
	printf("  OTPRBP0x%x (wr_prot lsb) = 0x%04x\n", OTPRBP_STRAP_WR_PROT_LSB_BK, wp_lsb);
	printf("  OTPRBP0x%x (wr_prot msb) = 0x%04x\n", OTPRBP_STRAP_WR_PROT_MSB_BK, wp_msb);

	/*
	 * Confirm once for the whole batch - otp_prog_data()'s own per-call
	 * confirm would otherwise prompt a second time right after the
	 * strap-pro write's own prompt, for what is really one operation.
	 */
	if (!nconfirm) {
		printf("type \"YES\" (no quotes) to continue:\n");
		if (!confirm_yesno()) {
			printf(" Aborting\n");
			return OTP_FAILURE;
		}
	}

	ret = otp_prog_data(OTP_REGION_RBP, OTPRBP_STRAP_WR_PROT_LSB_BK, 0, wp_lsb, 1, debug);
	if (!ret)
		ret = otp_prog_data(OTP_REGION_RBP, OTPRBP_STRAP_WR_PROT_MSB_BK, 0, wp_msb, 1,
				    debug);

	return ret;
}

/*
 * Mirrors OTPSTRAP's current XOR'd effective value into the RBP value
 * shadow (OTPRBP_STRAP_LSB/MSB_BK). Called after "otp pb strap" writes a
 * strap value bit, when this chip's ROM patch keeps an RBP shadow.
 *
 * No ECC check: RBP's ecc_supported is hardcoded false, so it's always a
 * no-op here.
 */
static int otp_prog_strap_value_shadow(int nconfirm, bool debug)
{
	struct otpstrap_status otpstrap[32];
	u16 val_lsb = 0, val_msb = 0;
	int ret;

	otp_strap_status(otpstrap);
	for (int i = 0; i < 16; i++)
		val_lsb |= otpstrap[i].value << i;
	for (int i = 16; i < 32; i++)
		val_msb |= otpstrap[i].value << (i - 16);

	printf("The following RBP shadow words will be programmed:\n");
	printf("  OTPRBP0x%x (value lsb) = 0x%04x\n", OTPRBP_STRAP_LSB_BK, val_lsb);
	printf("  OTPRBP0x%x (value msb) = 0x%04x\n", OTPRBP_STRAP_MSB_BK, val_msb);

	/*
	 * Confirm once for the whole batch - otp_prog_data()'s own per-call
	 * confirm would otherwise prompt a second time right after the
	 * strap write's own prompt, for what is really one operation.
	 */
	if (!nconfirm) {
		printf("type \"YES\" (no quotes) to continue:\n");
		if (!confirm_yesno()) {
			printf(" Aborting\n");
			return OTP_FAILURE;
		}
	}

	ret = otp_prog_data(OTP_REGION_RBP, OTPRBP_STRAP_LSB_BK, 0, val_lsb, 1, debug);
	if (!ret)
		ret = otp_prog_data(OTP_REGION_RBP, OTPRBP_STRAP_MSB_BK, 0, val_msb, 1, debug);

	return ret;
}

/*
 * Both STRAP_EXT and STRAP_EXT_VLD support ECC, so programming the same
 * word more than once would corrupt its parity. For a caller who wants to
 * set several bits in the same word but doesn't already know its final
 * value, collect every bit first, then program each word exactly once -
 * see otp_pb_strap_ext_word() for the non-interactive counterpart.
 */
static int otp_pb_strap_ext_interactive(int mode, int nconfirm, bool force)
{
	const char *label = mode == OTP_REGION_STRAP_EXT_VLD ? "OTPSTRAPEXT_VLD" : "OTPSTRAPEXT";
	u16 word_value[8] = {0};
	bool word_dirty[8] = {false};
	bool any = false;
	int ret;

	printf("Enter %s bit offsets (0x0~0x7f) to program, one at a time.\n", label);
	printf("Type \"end\" when done.\n");

	while (1) {
		unsigned long bit_offset;
		char *endp;
		int len;

		len = cli_readline("bit offset: ");
		if (len < 0) {
			printf(" Aborting\n");
			return OTP_FAILURE;
		}

		if (!strcmp(console_buffer, "end"))
			break;

		bit_offset = simple_strtoul(console_buffer, &endp, 16);
		if (endp == console_buffer || *endp != '\0' || bit_offset >= 128) {
			printf("Invalid bit offset, must be a hex number < 0x80\n");
			continue;
		}

		word_value[bit_offset / 16] |= BIT(bit_offset % 16);
		word_dirty[bit_offset / 16] = true;
		any = true;
		printf("Queued bit 0x%lx (word 0x%lx)\n", bit_offset, bit_offset / 16);
	}

	if (!any) {
		printf("Nothing to program.\n");
		return OTP_SUCCESS;
	}

	printf("\nThe following %s words will be programmed:\n", label);
	for (int w = 0; w < 8; w++) {
		if (word_dirty[w])
			printf("  word 0x%x = 0x%04x\n", w, word_value[w]);
	}

	for (int w = 0; w < 8; w++) {
		if (!word_dirty[w])
			continue;

		ret = otp_pb_check_repeat(mode, w, force);
		if (ret)
			return OTP_FAILURE;
	}

	if (!nconfirm) {
		printf("type \"YES\" (no quotes) to continue:\n");
		if (!confirm_yesno()) {
			printf(" Aborting\n");
			return OTP_FAILURE;
		}
	}

	for (int w = 0; w < 8; w++) {
		if (!word_dirty[w])
			continue;

		ret = otp_prog_data(mode, w, 0, word_value[w], 1, false);
		if (ret)
			return OTP_FAILURE;
	}

	printf("\nProgram successful. Current %s values:\n", label);
	for (int w = 0; w < 8; w++) {
		u16 readback;

		if (!word_dirty[w])
			continue;

		if (otp_prog_read_current(mode, w, &readback))
			printf("  word 0x%x: failed to read back\n", w);
		else
			printf("  word 0x%x = 0x%04x\n", w, readback);
	}

	return OTP_SUCCESS;
}

/*
 * Non-interactive counterpart to otp_pb_strap_ext_interactive(): lets a
 * caller who already knows the word's full target value burn it in one
 * shot. Only a word-aligned bit_offset (a multiple of 16) is accepted so
 * the whole word is always programmed in a single otp_prog_data() call.
 */
static int otp_pb_strap_ext_word(int mode, const char *bit_offset_str, const char *value_str,
				 int nconfirm, bool force)
{
	char *endp;
	u32 bit_offset;
	u32 value;
	int ret;

	bit_offset = simple_strtoul(bit_offset_str, &endp, 16);
	if (endp == bit_offset_str || *endp != '\0' || bit_offset >= 128 ||
	    bit_offset % 16 != 0) {
		printf("bit_offset must be a word-aligned (multiple of 16) hex number < 0x80\n");
		return OTP_USAGE;
	}

	ret = otp_pb_check_repeat(mode, bit_offset / 16, force);
	if (ret)
		return ret;

	value = simple_strtoul(value_str, &endp, 16);
	if (endp == value_str || *endp != '\0') {
		otp_err("value must be a valid hex number");
		return OTP_USAGE;
	}

	return otp_prog_data(mode, bit_offset / 16, 0, value, nconfirm, true);
}

static int do_otppb(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	struct otpstrap_status otpstrap[32];
	bool otpstrap_prot = false;
	int mode = 0;
	int nconfirm = 0;
	/*
	 * u32, not int: these come straight from simple_strtoul() (unsigned
	 * long), and every bounds check below (e.g. "bit_offset >= 32") needs
	 * to run as an unsigned comparison so a huge hex input can't wrap
	 * into a negative value and slip past it.
	 */
	u32 otp_addr = 0;
	u32 bit_offset;
	u32 value;
	int ret;
	/* "force": force past otp_pb_check_repeat()'s incremental-program ECC warning */
	bool force = false;
	/* "shadow"/"no-shadow": override auto-detect for "strap"/"strap-pro"'s RBP shadow burn */
	enum otp_strap_shadow_opt shadow_opt = OTP_STRAP_SHADOW_AUTO;
	/*
	 * "final": "otp pb strap" only mirrors the bit into the RBP value
	 * shadow when this is passed - a bit's XOR'd value can still flip
	 * again on a later "otp pb strap" call, and the shadow can't be
	 * un-set once burned, so only commit it once the caller says this
	 * value is done changing.
	 */
	bool final = false;
	/*
	 * Set when "otp pb strap"'s requested value already matches: there is
	 * nothing to burn, but a later "... final" call must still be able to
	 * reach the shadow-burn step below instead of exiting early.
	 */
	bool skip_prog = false;

	if (argc >= 2 && !strcmp(argv[1], "strap-ext")) {
		int next = 2;

		while (argc > next && (!strcmp(argv[next], "o") || !strcmp(argv[next], "force"))) {
			if (!strcmp(argv[next], "o"))
				nconfirm = 1;
			else
				force = true;
			next++;
		}

		if (argc == next) {
			ret = otp_pb_strap_ext_interactive(OTP_REGION_STRAP_EXT, nconfirm, force);
		} else if (argc == next + 2) {
			ret = otp_pb_strap_ext_word(OTP_REGION_STRAP_EXT, argv[next],
						    argv[next + 1], nconfirm, force);
		} else {
			otp_err("otp pb strap-ext: bad argc %d", argc);
			return CMD_RET_USAGE;
		}

		goto end;
	}

	if (argc >= 2 && !strcmp(argv[1], "strap-ext-vld") &&
	    !(argc >= 3 && !strcmp(argv[2], "all"))) {
		int next = 2;

		while (argc > next && (!strcmp(argv[next], "o") || !strcmp(argv[next], "force"))) {
			if (!strcmp(argv[next], "o"))
				nconfirm = 1;
			else
				force = true;
			next++;
		}

		if (argc == next) {
			ret = otp_pb_strap_ext_interactive(OTP_REGION_STRAP_EXT_VLD, nconfirm,
							   force);
		} else if (argc == next + 2) {
			ret = otp_pb_strap_ext_word(OTP_REGION_STRAP_EXT_VLD, argv[next],
						    argv[next + 1], nconfirm, force);
		} else {
			otp_err("otp pb strap-ext-vld: bad argc %d", argc);
			return CMD_RET_USAGE;
		}

		goto end;
	}

	if (argc != 3 && argc != 4 && argc != 5 && argc != 6 && argc != 7 && argc != 8) {
		printf("%s: argc:%d\n", __func__, argc);
		return CMD_RET_USAGE;
	}

	/* Drop the pb cmd */
	argc--;
	argv++;

	if (!strcmp(argv[0], "conf")) {
		mode = OTP_REGION_CONF;
	} else if (!strcmp(argv[0], "rbp")) {
		mode = OTP_REGION_RBP;
	} else if (!strcmp(argv[0], "strap")) {
		mode = OTP_REGION_STRAP;
	} else if (!strcmp(argv[0], "strap-pro")) {
		mode = OTP_REGION_STRAP;
		otpstrap_prot = true;
	} else if (!strcmp(argv[0], "strap-ext-vld")) {
		mode = OTP_REGION_STRAP_EXT_VLD;
	} else if (!strcmp(argv[0], "u-data")) {
		mode = OTP_REGION_USER;
	} else if (!strcmp(argv[0], "s-data")) {
		mode = OTP_REGION_SECURE;
	} else if (!strcmp(argv[0], "cptra")) {
		mode = OTP_REGION_CALIPTRA;
	} else {
		otp_err("otp pb: unknown region '%s'", argv[0]);
		return CMD_RET_USAGE;
	}

	/* Drop the region cmd */
	argc--;
	argv++;

	while (argc > 0 && (!strcmp(argv[0], "o") || !strcmp(argv[0], "force") ||
			    !strcmp(argv[0], "shadow") || !strcmp(argv[0], "no-shadow") ||
			    !strcmp(argv[0], "final"))) {
		if (!strcmp(argv[0], "o"))
			nconfirm = 1;
		else if (!strcmp(argv[0], "force"))
			force = true;
		else if (!strcmp(argv[0], "shadow"))
			shadow_opt = OTP_STRAP_SHADOW_ON;
		else if (!strcmp(argv[0], "no-shadow"))
			shadow_opt = OTP_STRAP_SHADOW_OFF;
		else
			final = true;
		argc--;
		argv++;
	}

	if (mode == OTP_REGION_STRAP) {
		if (argc != 2) {
			otp_err("otp pb strap%s: bad argc %d", otpstrap_prot ? "-pro" : "", argc);
			return CMD_RET_USAGE;
		}

		bit_offset = simple_strtoul(argv[0], NULL, 16);
		value = simple_strtoul(argv[1], NULL, 16);
		if (bit_offset >= 32) {
			otp_err("bit_offset 0x%x must be < 0x20", bit_offset);
			return CMD_RET_USAGE;
		}
		if (value != 0 && value != 1) {
			otp_err("value must be 0 or 1");
			return CMD_RET_USAGE;
		}

	} else if (mode == OTP_REGION_STRAP_EXT_VLD) {
		/* do_otppb()'s top-level interception only lets "all" [o] [force] reach here */
		int next = 1;

		while (argc > next && (!strcmp(argv[next], "o") || !strcmp(argv[next], "force"))) {
			if (!strcmp(argv[next], "o"))
				nconfirm = 1;
			else
				force = true;
			next++;
		}

		if (argc != next) {
			printf(ANSI_COLOR_RED "otp pb strap-ext-vld all: bad argc %d"
			       ANSI_COLOR_RESET "\n", argc);
			return CMD_RET_USAGE;
		}

		for (int i = 0; i < 8; i++) {
			ret = otp_pb_check_repeat(mode, i, force);
			if (ret)
				goto end;
		}

		if (!nconfirm) {
			printf("This will mark every OTPSTRAPEXT_VLD bit as valid.\n");
			printf("type \"YES\" (no quotes) to continue:\n");
			if (!confirm_yesno()) {
				printf(" Aborting\n");
				ret = OTP_FAILURE;
				goto end;
			}
		}

		for (int i = 0; i < 8; i++) {
			ret = otp_prog_data(mode, i, 0, GENMASK(15, 0), 1, true);
			if (ret)
				goto end;
		}

		goto end;

	} else {
		if (argc != 3) {
			otp_err("otp pb: bad argc %d", argc);
			return CMD_RET_USAGE;
		}

		otp_addr = simple_strtoul(argv[0], NULL, 16);
		bit_offset = simple_strtoul(argv[1], NULL, 16);
		value = simple_strtoul(argv[2], NULL, 16);
		if (bit_offset >= 16) {
			otp_err("bit_offset 0x%x must be < 0x10", bit_offset);
			return CMD_RET_USAGE;
		}
		/*
		 * value << bit_offset must still fit in the 16-bit word:
		 * otp_prog_data() silently truncates anything past bit 15,
		 * which would otherwise burn the wrong pattern with no
		 * warning - and OTP can't be unburned.
		 */
		if (value > (0xffffU >> bit_offset)) {
			printf(ANSI_COLOR_RED "value 0x%x too large for bit_offset 0x%x"
			       ANSI_COLOR_RESET "\n", value, bit_offset);
			return CMD_RET_USAGE;
		}
	}

	/* Check param */
	if (mode == OTP_REGION_RBP) {
		if (otp_addr >= OTP_RBP_REGION_SIZE) {
			otp_err("otp_addr 0x%x must be < 0x%x", otp_addr, OTP_RBP_REGION_SIZE);
			return CMD_RET_USAGE;
		}

	} else if (mode == OTP_REGION_CONF) {
		if (otp_addr >= OTP_CONF_REGION_SIZE) {
			otp_err("otp_addr 0x%x must be < 0x%x", otp_addr, OTP_CONF_REGION_SIZE);
			return CMD_RET_USAGE;
		}

	} else if (mode == OTP_REGION_STRAP) {
		if (otpstrap_prot) {
			otp_strap_status(otpstrap);

			/*
			 * On a chip whose ROM patch keeps an RBP shadow, a strap bit
			 * that already reads 1 is already covered by the shadow's
			 * own wr_prot-consistency guarantee - bypass programming
			 * the write-protect bit itself rather than burn it anyway.
			 */
			if (otp_strap_shadow_resolve(shadow_opt) &&
			    otpstrap[bit_offset].value == 1) {
				printf("OTPSTRAP[0x%x] is already 1 and this chip's ROM patch keeps an RBP shadow - bypassing write-protect programming.\n",
				       bit_offset);
				ret = OTP_SUCCESS;
				goto end;
			}

			if (bit_offset < 16) {
				otp_addr = 0;
			} else {
				otp_addr = 1;
				bit_offset -= 16;
			}
		} else {
			// get otpstrap status
			otp_strap_status(otpstrap);

			ret = otp_strap_bit_confirm(&otpstrap[bit_offset], bit_offset, value, 0);
			if (ret == OTP_PROG_SKIP) {
				int prev_option = otpstrap[bit_offset].writeable_option - 1;

				/*
				 * Value already matches - unlike a bulk image
				 * burn, "pb" always reinforces it when safe
				 * (value==1, not protected, and the slot behind
				 * writeable_option-1 actually reads 1 - options
				 * aren't guaranteed to be consumed strictly in
				 * order, so this is checked against the real
				 * option_value[] rather than assumed, to avoid
				 * landing on the STRAP write-protect words
				 * instead). Back writeable_option up to that
				 * slot so the address calc below lands there,
				 * not the next unused one (which would flip the
				 * value).
				 */
				if (value == 1 && !otpstrap[bit_offset].protected &&
				    prev_option >= 0 &&
				    otpstrap[bit_offset].option_value[prev_option] == 1) {
					otpstrap[bit_offset].writeable_option = prev_option;
					printf("\tReinforcing OPTION[0x%X].\n", prev_option);
				} else {
					/*
					 * Nothing to reinforce (value==0,
					 * protected, or no burned slot found
					 * behind it) and nothing to burn, but
					 * "final" must still reach the shadow-burn
					 * step below instead of exiting here.
					 */
					skip_prog = true;
				}
				ret = OTP_SUCCESS;
			} else if (ret != OTP_SUCCESS) {
				return ret;
			}

			if (!skip_prog) {
				// assign writable otp address
				if (bit_offset < 16) {
					otp_addr = 2 + otpstrap[bit_offset].writeable_option * 2;
				} else {
					otp_addr = 3 + otpstrap[bit_offset].writeable_option * 2;
					bit_offset -= 16;
				}

				value = 1;
			}
		}

	} else if (mode == OTP_REGION_USER) {
		if (otp_addr >= OTP_USER_REGION_SIZE) {
			otp_err("otp_addr 0x%x must be < 0x%x", otp_addr, OTP_USER_REGION_SIZE);
			return CMD_RET_USAGE;
		}

	} else if (mode == OTP_REGION_SECURE) {
		if (otp_addr >= OTP_SEC_REGION_SIZE) {
			otp_err("otp_addr 0x%x must be < 0x%x", otp_addr, OTP_SEC_REGION_SIZE);
			return CMD_RET_USAGE;
		}

	} else if (mode == OTP_REGION_CALIPTRA) {
		if (otp_addr >= OTP_CAL_REGION_SIZE) {
			otp_err("otp_addr 0x%x must be < 0x%x", otp_addr, OTP_CAL_REGION_SIZE);
			return CMD_RET_USAGE;
		}
	}

	if (!skip_prog) {
		ret = otp_pb_check_repeat(mode, otp_addr, force);
		if (ret)
			goto end;

		ret = otp_prog_data(mode, otp_addr, bit_offset, value, nconfirm, true);
	}

	if (ret == OTP_SUCCESS && mode == OTP_REGION_STRAP &&
	    otp_strap_shadow_resolve(shadow_opt)) {
		if (otpstrap_prot)
			ret = otp_prog_strap_wrprot_shadow(nconfirm, true);
		else if (final)
			ret = otp_prog_strap_value_shadow(nconfirm, true);
	}

end:
	if (ret == OTP_SUCCESS)
		return CMD_RET_SUCCESS;
	else if (ret == OTP_FAILURE)
		return CMD_RET_FAILURE;
	else
		return CMD_RET_USAGE;
}

static const struct {
	const char *name;
	u32 id;
} otp_ecc_policy_region_tbl[] = {
	{ "rom",       OTP_REGION_ID_ROM      },
	{ "rbp",       OTP_REGION_ID_RBP      },
	{ "conf",      OTP_REGION_ID_CFG      },
	{ "strap",     OTP_REGION_ID_STRAP    },
	{ "strap-ext", OTP_REGION_ID_STRAPEXT },
	{ "u-data",    OTP_REGION_ID_USR      },
	{ "s-data",    OTP_REGION_ID_SEC      },
	{ "cptra",     OTP_REGION_ID_CAL      },
	{ "puf",       OTP_REGION_ID_PUF      },
};

/*
 * Returns enum otp_ecc_global_status, distinguishing ECC being off from the
 * two ways it can be on: temporarily by software, or latched by a hardware
 * strap that can't be turned back off for the life of the session.
 */
int otp_ecc_get_status(int *status)
{
	if (otp_use_ipc())
		return otp_ipc_ecc_get_status(status);

	return misc_ioctl(otp_dev, GET_ECC_STATUS, status);
}

/*
 * Native path (SET_ECC_ENABLE/SET_ECC_DISABLE) only flips aspeed_otp's
 * in-RAM sw_gbl_ecc_en (see aspeed_otp_ecc_init()/aspeed_otp_probe() in
 * drivers/soc/aspeed/aspeed-otp.c) for the current u-boot session - it's
 * never written back to OTP hardware, so it doesn't survive reset and
 * has no effect on whatever OS boots next.
 */
static int otp_ecc_set_enable(int enable)
{
	if (otp_use_ipc())
		return otp_ipc_ecc_set_enable(enable);

	return misc_ioctl(otp_dev, enable ? SET_ECC_ENABLE : SET_ECC_DISABLE, NULL);
}

/* Set once otp_ecc_hw_enable() burns the fuse this session, so "status" can
 * flag that the current in-RAM state is stale until the next power cycle.
 */
static bool ecc_hw_burn_pending;

/*
 * Permanently burns the OTPSTRAP ECC-enable fuse, unlike otp_ecc_set_enable()
 * which only flips a RAM flag for the current session. Once burned, every
 * future boot reads otp_hw_gbl_ecc_effect == 1 and global ECC can never be
 * turned off again. Reads the real hardware strap directly rather than any
 * cached gbl_ecc_en-type state, since this must reflect what's actually
 * fused regardless of what has or hasn't been probed this session.
 */
static int otp_ecc_hw_enable(int nconfirm)
{
	u16 val;
	int ret;

	ret = otp_read_strap(OTPSTRAP_ECCBRP_W_OFFSET, &val);
	if (ret) {
		printf("Failed to read OTP strap ECC enable bit\n");
		return CMD_RET_FAILURE;
	}

	if (val & OTPSTRAP_ECCBRP_EN_BIT) {
		printf("OTP strap ECC enable bit is already programmed\n");
		return CMD_RET_SUCCESS;
	}

	printf("WARNING: this permanently burns the OTP strap ECC-enable fuse.\n");
	printf("Global ECC will be forced on by hardware on every future boot and can never be turned off again.\n");

	if (!nconfirm) {
		printf("type \"YES\" (no quotes) to continue:\n");
		if (!confirm_yesno()) {
			printf("Aborting\n");
			return CMD_RET_FAILURE;
		}
	}

	ret = otp_prog(STRAP_REGION_START_ADDR + OTPSTRAP_ECCBRP_W_OFFSET,
		       OTPSTRAP_ECCBRP_BURN_VALUE);
	if (ret) {
		printf("OTP cannot be programmed\n");
		return CMD_RET_FAILURE;
	}

	ret = otp_read_strap(OTPSTRAP_ECCBRP_W_OFFSET, &val);
	if (ret || (val & OTPSTRAP_ECCBRP_BURN_VALUE) != OTPSTRAP_ECCBRP_BURN_VALUE) {
		printf("OTP strap ECC enable bit readback mismatch, got 0x%x\n", val);
		return CMD_RET_FAILURE;
	}

	ecc_hw_burn_pending = true;
	printf("SUCCESS: OTP strap ECC enable bit burned\n");
	printf("note: hardware-forced global ECC only takes effect after the next power cycle; this session is unaffected\n");

	return CMD_RET_SUCCESS;
}

static int otp_get_ecc_policy(u32 region, u32 *ecc_en, u32 *ecc_supported)
{
	struct otp_ecc_policy policy;
	int ret;

	if (otp_use_ipc())
		return otp_ipc_ecc_get_policy(region, ecc_en, ecc_supported);

	policy.region = region;

	ret = misc_ioctl(otp_dev, GET_ECC_POLICY, &policy);
	if (ret)
		return ret;

	*ecc_en = policy.ecc_en;
	*ecc_supported = policy.ecc_supported;

	return 0;
}

/*
 * Native path (SET_ECC_POLICY) only mutates aspeed_otp's in-RAM
 * region_ecc_tbl[] for the current u-boot session - not written back to
 * OTP hardware, so it doesn't survive reset and has no effect on
 * whatever OS boots next.
 */
static int otp_set_ecc_policy(u32 region, u32 ecc_en)
{
	struct otp_ecc_policy policy;

	if (otp_use_ipc())
		return otp_ipc_ecc_set_policy(region, ecc_en);

	policy.region = region;
	policy.ecc_en = ecc_en;
	policy.ecc_supported = 0;

	return misc_ioctl(otp_dev, SET_ECC_POLICY, &policy);
}

static int otp_ecc_policy_region_id(const char *name, u32 *id)
{
	for (int i = 0; i < ARRAY_SIZE(otp_ecc_policy_region_tbl); i++) {
		if (!strcmp(name, otp_ecc_policy_region_tbl[i].name)) {
			*id = otp_ecc_policy_region_tbl[i].id;
			return 0;
		}
	}

	return -1;
}

/*
 * global_status (enum otp_ecc_global_status) reflects the GET_ECC_STATUS
 * force switch: whenever it's not OTP_ECC_GLOBAL_DISABLED, the driver forces
 * ECC on for every region with ecc_supported, overriding that region's own
 * ecc_en, while ecc_supported=false regions (rbp/strap) always stay off
 * regardless of the global switch.
 */
static int otp_ecc_policy_dump_all(int global_status)
{
	u32 ecc_en, ecc_supported;
	int effective_en;
	int ret;
	int fail = 0;
	bool global_forced = global_status != OTP_ECC_GLOBAL_DISABLED;

	if (global_status == OTP_ECC_GLOBAL_HW_ENABLED)
		printf("note: global ECC switch is enabled (hardware strap), forcing ECC on for every capable region below\n");
	else if (global_status == OTP_ECC_GLOBAL_SW_ENABLED)
		printf("note: global ECC switch is enabled (temporarily, by software), forcing ECC on for every capable region below\n");

	printf("%-14s  %-14s  %s\n", "region", "ecc_supported", "ecc_enabled");
	printf("----------------------------------------\n");

	for (int i = 0; i < ARRAY_SIZE(otp_ecc_policy_region_tbl); i++) {
		ret = otp_get_ecc_policy(otp_ecc_policy_region_tbl[i].id, &ecc_en, &ecc_supported);
		if (ret) {
			printf("%-14s  failed to get ECC policy, ret=%d\n",
			       otp_ecc_policy_region_tbl[i].name, ret);
			fail = 1;
			continue;
		}

		/* global switch forces ECC on for capable regions, no effect otherwise */
		effective_en = ecc_supported && (global_forced || ecc_en);

		printf("%-14s  %-14s  %s%s\n",
		       otp_ecc_policy_region_tbl[i].name,
		       ecc_supported ? "yes" : "no",
		       effective_en ? "on" : "off",
		       (global_forced && ecc_supported) ? " (forced)" : "");
	}

	if (!otp_use_ipc())
		printf("note: native backend - this table reflects in-RAM state for the current u-boot session only\n");

	return fail ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
}

static int do_otpecc_policy(int argc, char *const argv[], int global_status)
{
	u32 region_id;
	u32 ecc_en;
	int ret;

	if (argc < 1) {
		otp_err("otp ecc policy: missing subcommand");
		return CMD_RET_USAGE;
	}

	if (!strcmp(argv[0], "dump")) {
		if (argc != 1) {
			otp_err("otp ecc policy dump: bad argc %d", argc);
			return CMD_RET_USAGE;
		}

		return otp_ecc_policy_dump_all(global_status);

	} else if (!strcmp(argv[0], "set")) {
		if (argc != 3) {
			otp_err("otp ecc policy set: bad argc %d", argc);
			return CMD_RET_USAGE;
		}

		if (global_status == OTP_ECC_GLOBAL_HW_ENABLED) {
			printf("OTP ECC policy cannot be set: hardware strap forces global ECC on for this session\n");
			return CMD_RET_FAILURE;
		}

		if (otp_ecc_policy_region_id(argv[1], &region_id)) {
			printf("Unknown OTP region '%s'\n", argv[1]);
			return CMD_RET_USAGE;
		}

		if (region_id == OTP_REGION_ID_RBP || region_id == OTP_REGION_ID_STRAP) {
			printf("region '%s' does not support ECC, nothing to set\n", argv[1]);
			return CMD_RET_USAGE;
		}

		if (!strcmp(argv[2], "enable")) {
			ecc_en = OTP_ECC_ENABLE;
		} else if (!strcmp(argv[2], "disable")) {
			ecc_en = OTP_ECC_DISABLE;
		} else {
			printf("ECC enable value must be 'enable' or 'disable'\n");
			return CMD_RET_USAGE;
		}

		ret = otp_set_ecc_policy(region_id, ecc_en);
		if (ret) {
			printf("Failed to set ECC policy for region '%s', ret=%d\n",
			       argv[1], ret);
			return CMD_RET_FAILURE;
		}

		printf("region %s ECC policy set to %s\n", argv[1], ecc_en ? "enabled" : "disabled");

		return otp_ecc_policy_dump_all(global_status);
	}

	otp_err("otp ecc policy: unknown subcommand '%s'", argv[0]);
	return CMD_RET_USAGE;
}

static int do_otpecc(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	int ret;
	int global_status = OTP_ECC_GLOBAL_DISABLED;

	/* Get ECC status */
	ret = otp_ecc_get_status(&global_status);
	if (ret)
		return CMD_RET_FAILURE;

	/* Drop the ecc cmd */
	argc--;
	argv++;

	if (argc < 1) {
		otp_err("otp ecc: missing subcommand");
		return CMD_RET_USAGE;
	}

	if (!strcmp(argv[0], "status")) {
		switch (global_status) {
		case OTP_ECC_GLOBAL_HW_ENABLED:
			printf("OTP ECC is " ANSI_COLOR_CYAN
			       "ENABLED (hardware strap, cannot be disabled this session)"
			       ANSI_COLOR_RESET "\n");
			printf("note: this forces ECC on for every region that supports it, overriding that region's own 'ecc policy' setting. Regions that don't support ECC (rbp/strap) are unaffected and stay disabled regardless.\n");
			break;
		case OTP_ECC_GLOBAL_SW_ENABLED:
			printf("OTP ECC is " ANSI_COLOR_YELLOW
			       "ENABLED (temporarily, by software)"
			       ANSI_COLOR_RESET "\n");
			printf("note: this forces ECC on for every region that supports it, overriding that region's own 'ecc policy' setting. Regions that don't support ECC (rbp/strap) are unaffected and stay disabled regardless.\n");
			break;
		default:
			printf("OTP ECC is " ANSI_COLOR_GREEN "DISABLED" ANSI_COLOR_RESET "\n");
			printf("note: each region's ECC now follows its own 'ecc policy' setting instead\n");
			break;
		}
		if (!otp_use_ipc())
			printf("note: native backend - this reflects in-RAM state for the current u-boot session only\n");
		if (ecc_hw_burn_pending)
			printf(ANSI_COLOR_YELLOW
			       "note: the OTP strap ECC-enable fuse was burned this session - it will take effect after the next power cycle"
			       ANSI_COLOR_RESET "\n");

		return CMD_RET_SUCCESS;

	} else if (!strcmp(argv[0], "tmp-enable")) {
		switch (global_status) {
		case OTP_ECC_GLOBAL_HW_ENABLED:
			printf("OTP ECC is already enabled (hardware strap)\n");
			break;
		case OTP_ECC_GLOBAL_SW_ENABLED:
			printf("OTP ECC is already enabled (temporarily, by software)\n");
			break;
		default:
			ret = otp_ecc_set_enable(1);
			if (ret)
				return CMD_RET_FAILURE;

			global_status = OTP_ECC_GLOBAL_SW_ENABLED;
			printf("OTP ECC is enabled (temporarily)\n");
			break;
		}

		return otp_ecc_policy_dump_all(global_status);

	} else if (!strcmp(argv[0], "tmp-disable")) {
		switch (global_status) {
		case OTP_ECC_GLOBAL_HW_ENABLED:
			printf("OTP ECC cannot be disabled: hardware strap forces it on for this session\n");
			return CMD_RET_FAILURE;
		case OTP_ECC_GLOBAL_DISABLED:
			printf("OTP ECC is already disabled\n");
			break;
		default:
			ret = otp_ecc_set_enable(0);
			if (ret)
				return CMD_RET_FAILURE;

			global_status = OTP_ECC_GLOBAL_DISABLED;
			printf("OTP ECC is disabled (temporarily)\n");
			break;
		}

		return otp_ecc_policy_dump_all(global_status);

	} else if (!strcmp(argv[0], "enable")) {
		int nconfirm = (argc == 2 && !strcmp(argv[1], "o"));

		if (argc != 1 && !nconfirm) {
			otp_err("otp ecc enable: bad argc %d", argc);
			return CMD_RET_USAGE;
		}

		return otp_ecc_hw_enable(nconfirm);

	} else if (!strcmp(argv[0], "policy")) {
		/* Drop the policy cmd */
		argc--;
		argv++;

		return do_otpecc_policy(argc, argv, global_status);

	} else {
		otp_err("otp ecc: unknown subcommand '%s'", argv[0]);
		return CMD_RET_USAGE;
	}
}

static int do_otpver(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	printf("OTP tool version: %s\n", OTP_VER);
	printf("OTP info version: %s\n", OTP_INFO_VER);
	printf("OTP backend: %s\n", otp_use_ipc() ? "IPC (BootMCU)" : "native");

	return CMD_RET_SUCCESS;
}

static int do_otptest(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	int ret;

	/* Drop the test cmd */
	argc--;
	argv++;

	if (strcmp(argv[0], "prov")) {
		otp_err("otp test: unknown subcommand '%s'", argv[0]);
		return CMD_RET_USAGE;
	}

	printf("OTP test prov...\n");

	ret = otp_test_provision();
	if (ret == OTP_SUCCESS) {
		printf("\n"
			"______________________________________________\n"
			"___  __ \\__    |_  ___/_  ___/__  ____/__  __ \\\n"
			"__  /_/ /_  /| |____ \\_____ \\__  __/  __  / / /\n"
			"_  ____/_  ___ |___/ /____/ /_  /___  _  /_/ /\n"
			"/_/     /_/  |_/____/ /____/ /_____/  /_____/\n"
			);
		printf("\n"
			" .----------------.  .----------------.\n"
			"| .--------------. || .--------------. |\n"
			"| |     ____     | || |  ___  ____   | |\n"
			"| |   .'    `.   | || | |_  ||_  _|  | |\n"
			"| |  /  .--.  \\  | || |   | |_/ /    | |\n"
			"| |  | |    | |  | || |   |  __'.    | |\n"
			);
		printf("| |  \\  `--'  /  | || |  _| |  \\ \\_  | |\n"
			"| |   `.____.'   | || | |____||____| | |\n"
			"| |              | || |              | |\n"
			"| '--------------' || '--------------' |\n"
			" '----------------'  '----------------'\n"
			"\n");
	} else {
		printf("\n"
			"______________________________________________\n"
			"___  ____/__    |___  _/__  /___  ____/__  __ \\\n"
			"__  /_   __  /| |__  / __  / __  __/  __  / / /\n"
			"_  __/   _  ___ |_/ /  _  /___  /___  _  /_/ /\n"
			"/_/      /_/  |_/___/  /_____/_____/  /_____/\n"
			);
	}

	return CMD_RET_SUCCESS;
}

/* -----------------------------------------------------------------------
 * reprog_ecc: re-program OTP ECC bits for all ECC-capable regions.
 *
 * Usage:
 *   otp <dev> reprog_ecc
 *   otp <dev> reprog_ecc --ref <addr>
 *
 * Without --ref: reads each word raw from OTP and re-programs it with ECC.
 * With --ref:    uses the golden binary at <addr> (full OTP image, u16
 *                array indexed by word address) as the authoritative value;
 *                errors when a word differs from the raw OTP.
 *
 * Whether the cptra region needs ECC reprogramming is detected at runtime:
 * with a raw (non-ECC) read, OTP_DBG01[5:0] (ECC code) is read after probing
 * a keyhash word (OTPCAL12~29). A non-zero code means the region was
 * originally programmed with ECC and is skipped; zero means it was not and
 * is included so ECC can be added.
 *
 * This command only prepares region *data* for ECC; it never touches the
 * OTPSTRAP global-ECC fuse itself - run 'otp <dev> ecc enable'
 * separately afterward to permanently latch global ECC on.
 *
 * Each region is SHA384-hashed from its raw (non-ECC) read before any word
 * is programmed. After all 3 write passes, the region is read back with
 * ECC active and re-hashed; a mismatch means programming changed the
 * region's visible data (as opposed to only adding parity) and is reported
 * as an error, even though the OTP write itself can't be undone.
 * -----------------------------------------------------------------------
 */

#define OTP_REPROG_ECC_PASSES		3
#define OTP_REPROG_ECC_WAIT_MS		3000

/*
 * STRAP reprogram range: skip protection words at STRAP_REGION_START_ADDR+0/+1
 * and stop before OTPSTRAP's eccbrp_en/MT-stage words (0xe/0xf), which are
 * handled separately by 'otp ecc enable'.
 */
#define STRAP_REPROG_START_ADDR		(STRAP_REGION_START_ADDR + 2)
#define STRAP_REPROG_END_ADDR		(STRAP_REPROG_START_ADDR + OTP_STRAP_REGION_SIZE)

static void otp_print_hash_line(const u8 *hash, int len)
{
	for (int i = 0; i < len; i++)
		printf("%02x", hash[i]);
	printf("\n");
}

/* Raw (non-ECC) read of a word's data and hardware ECC code, dispatching to
 * GET_OTP_ECC_CODE natively or its IPC/BootMCU equivalent.
 */
static int otp_read_ecc_code(u32 addr, u16 *data, u32 *ecc_code)
{
	struct otp_read_ecc req;
	u32 raw_data;
	int ret;

	if (otp_use_ipc()) {
		ret = otp_ipc_read_ecc_code(addr, &raw_data, ecc_code);
		if (!ret)
			*data = (u16)raw_data;
		return ret;
	}

	req.offset = addr;
	ret = misc_ioctl(otp_dev, GET_OTP_ECC_CODE, &req);
	if (!ret) {
		*data = (u16)req.data;
		*ecc_code = req.ecc_code;
	}

	return ret;
}

/*
 * Reads [start, end) raw (non-ECC) looking for a word with a non-zero
 * hardware ECC code. That is unambiguous proof the region was burned
 * with ECC parity - a cell's ECC bits can't end up non-zero unless ECC
 * encoding actually wrote them. The converse does not hold: a word's
 * ECC code can legitimately compute to zero even when ECC was used (it
 * depends on the data pattern), so a zero code proves nothing and is
 * not interesting here - only the first non-zero one, wherever it is,
 * settles the question and ends the scan.
 *
 * Returns 1 if ECC was found, 0 if the whole range was scanned without
 * finding any, or -1 if a read failed partway through - a probe
 * failure is not evidence of anything and must not be mistaken for
 * "no ECC found", so it is reported to the caller instead of silently
 * treated as a negative result.
 */
static int otp_region_has_ecc(u32 start, u32 end, const char *name)
{
	u32 addr, ecc_code;
	u16 data;

	for (addr = start; addr < end; addr++) {
		data = 0;
		ecc_code = 0;
		if (otp_read_ecc_code(addr, &data, &ecc_code)) {
			printf("OTP reprog_ecc: %s ECC-code probe failed at 0x%x\n", name, addr);
			return -1;
		}
		if (data && ecc_code) {
			printf("  %-11s 0x%04x   0x%04x   0x%02x\n", name, addr, data, ecc_code);
			return 1;
		}
	}

	printf("  %-11s %-9s%-9sno ECC found\n", name, "-", "-");

	return 0;
}

static const struct {
	u32 start;
	u32 end;
	const char *name;
	bool ecc;		/* true: write with ECC enabled; false: plain prog */
	bool skip_if_ecc;	/* skip this region when already programmed with ECC */
	u32 region_id;		/* enum otp_region_id, for ECC policy save/restore */
} otp_ecc_prog_regions[] = {
	{ ROM_REGION_START_ADDR,           ROM_REGION_END_ADDR,              "rom",        true,  true,  OTP_REGION_ID_ROM },
	{ CONF_REGION_START_ADDR,          CONF_REGION_END_ADDR,             "otpcfg",     true,  true,  OTP_REGION_ID_CFG },
	{ STRAP_REPROG_START_ADDR,         STRAP_REPROG_END_ADDR,            "otpstrap",   false, false, OTP_REGION_ID_STRAP },
	{ STRAPEXT_REGION_START_ADDR,      STRAPEXT_REGION_END_ADDR,         "strapext",   true,  true,  OTP_REGION_ID_STRAPEXT },
	{ USER_REGION_START_ADDR,          USER_REGION_ROMPATCH_START_ADDR,  "u-data",     true,  true,  OTP_REGION_ID_USR },
	{ USER_REGION_ROMPATCH_START_ADDR, USER_REGION_END_ADDR,             "u-rompatch", true,  true,  OTP_REGION_ID_USR },
	{ SEC_REGION_START_ADDR,           SEC_REGION_END_ADDR,              "s-data",     true,  true,  OTP_REGION_ID_SEC },
	{ CAL_REGION_START_ADDR,           CAL_REGION_END_ADDR,              "cptra",      true,  true,  OTP_REGION_ID_CAL },
};

static int do_otpreprog_ecc(struct cmd_tbl *cmdtp, int flag,
			    int argc, char *const argv[])
{
	const u16 *golden = NULL;
	bool region_has_ecc[ARRAY_SIZE(otp_ecc_prog_regions)] = { 0 };
	bool region_mismatch[ARRAY_SIZE(otp_ecc_prog_regions)] = { 0 };
	int global_status;
	int r, pass, ret = 0;
	int nconfirm = 0;
	int next = 1;
	int policy_saved = 0;
	u16 **bufs;
	u32 saved_ecc_en[ARRAY_SIZE(otp_ecc_prog_regions)];
	u8 pre_hash[ARRAY_SIZE(otp_ecc_prog_regions)][SHA384_SUM_LEN];
	u8 post_hash[SHA384_SUM_LEN];

	if (otp_ecc_get_status(&global_status))
		return CMD_RET_FAILURE;

	if (global_status == OTP_ECC_GLOBAL_HW_ENABLED) {
		printf("OTP: global ECC already hardware-enabled, reprog_ecc not needed\n");
		return CMD_RET_SUCCESS;
	}

	if (argc > next && !strcmp(argv[next], "o")) {
		nconfirm = 1;
		next++;
	}

	if (argc == next + 2 && !strcmp(argv[next], "--ref")) {
		golden = (const u16 *)simple_strtoul(argv[next + 1], NULL, 16);
		printf("OTP reprog_ecc: golden binary at 0x%p\n", golden);
	} else if (argc != next) {
		return CMD_RET_USAGE;
	}

	/* Each skip_if_ecc region is probed over its own full [start, end) from the table. */
	printf("OTP reprog_ecc: ECC detection\n");
	printf("  %-11s %-9s%-9s%s\n", "Region", "Addr", "Data", "ECC Code");
	for (r = 0; r < ARRAY_SIZE(otp_ecc_prog_regions); r++) {
		u32 start = otp_ecc_prog_regions[r].start;
		u32 end = otp_ecc_prog_regions[r].end;
		int has_ecc;

		if (!otp_ecc_prog_regions[r].skip_if_ecc)
			continue;

		has_ecc = otp_region_has_ecc(start, end, otp_ecc_prog_regions[r].name);
		if (has_ecc < 0)
			return CMD_RET_FAILURE;

		region_has_ecc[r] = has_ecc;
	}

	printf("WARNING: this reprograms OTP words with ECC parity. OTP writes are permanent and cannot be undone.\n");
	if (!nconfirm) {
		printf("type \"YES\" (no quotes) to continue:\n");
		if (!confirm_yesno()) {
			printf("Aborting\n");
			return CMD_RET_FAILURE;
		}
	}

	bufs = calloc(ARRAY_SIZE(otp_ecc_prog_regions), sizeof(*bufs));
	if (!bufs)
		return CMD_RET_FAILURE;

	/*
	 * A region's own ECC policy can force ecc_active even while the
	 * global switch below is off (see otp_region_ecc_active()), which
	 * would turn Phase 1's "raw read" into a silently ECC-decoded one.
	 * Save each region's policy and force it off for the duration of
	 * this command, restored in cleanup: regardless of outcome.
	 * policy_saved tracks how far this got, so cleanup: only ever
	 * restores entries this loop actually saved - never whatever
	 * garbage happens to be sitting in the rest of saved_ecc_en[].
	 *
	 * Some entries share a region_id (e.g. u-data/u-rompatch are both
	 * OTP_REGION_ID_USR), since one hardware policy register can cover
	 * more than one table row. A duplicate must not be read again here
	 * - the first pass already forced it to 0, so a second read would
	 * save that 0 instead of the real original value and clobber the
	 * correct restore done for the first occurrence. Copy the already
	 * saved value instead and skip touching the hardware again.
	 */
	for (policy_saved = 0; policy_saved < ARRAY_SIZE(otp_ecc_prog_regions); policy_saved++) {
		u32 ecc_supported;
		int dup;

		for (dup = 0; dup < policy_saved; dup++) {
			if (otp_ecc_prog_regions[dup].region_id ==
			    otp_ecc_prog_regions[policy_saved].region_id)
				break;
		}
		if (dup < policy_saved) {
			saved_ecc_en[policy_saved] = saved_ecc_en[dup];
			continue;
		}

		if (otp_get_ecc_policy(otp_ecc_prog_regions[policy_saved].region_id,
				       &saved_ecc_en[policy_saved], &ecc_supported)) {
			printf("OTP reprog_ecc: failed to read %s's ECC policy\n",
			       otp_ecc_prog_regions[policy_saved].name);
			ret = CMD_RET_FAILURE;
			goto cleanup;
		}

		if (otp_set_ecc_policy(otp_ecc_prog_regions[policy_saved].region_id, 0)) {
			printf("OTP reprog_ecc: failed to disable %s's ECC policy\n",
			       otp_ecc_prog_regions[policy_saved].name);
			ret = CMD_RET_FAILURE;
			goto cleanup;
		}
	}

	/* Ensure raw reads: disable ECC for this session */
	otp_ecc_set_enable(0);

	/*
	 * Phase 1: read each region raw (and compare against golden).
	 * cptra holds per-chip-unique key material, so there is no such
	 * thing as a golden binary valid across chips for it - skip the
	 * comparison for cptra and just use its own raw read, same as when
	 * no golden binary is given at all.
	 */
	for (r = 0; r < ARRAY_SIZE(otp_ecc_prog_regions); r++) {
		bool use_golden = golden && otp_ecc_prog_regions[r].region_id != OTP_REGION_ID_CAL;
		u32 size, addr;

		if (region_has_ecc[r])
			continue;

		size = otp_ecc_prog_regions[r].end - otp_ecc_prog_regions[r].start;
		bufs[r] = malloc(size * sizeof(u16));
		if (!bufs[r]) {
			printf("OTP reprog_ecc: malloc failed for %s\n",
			       otp_ecc_prog_regions[r].name);
			ret = CMD_RET_FAILURE;
			goto cleanup;
		}

		for (addr = otp_ecc_prog_regions[r].start;
		     addr < otp_ecc_prog_regions[r].end; addr++) {
			u32 idx = addr - otp_ecc_prog_regions[r].start;
			u16 raw;

			if (otp_read(addr, &raw)) {
				printf("OTP reprog_ecc: read failed at 0x%x\n", addr);
				ret = CMD_RET_FAILURE;
				goto cleanup;
			}

			if (use_golden) {
				u16 gval = golden[addr];

				if (raw == gval) {
					bufs[r][idx] = gval;
				} else if (raw && !gval) {
					printf("OTP WARN: addr 0x%x raw=0x%04x not in golden, using raw\n",
					       addr, raw);
					bufs[r][idx] = raw;
				} else {
					printf("OTP ERR: addr 0x%x raw=0x%04x != golden=0x%04x, aborting\n",
					       addr, raw, gval);
					ret = CMD_RET_FAILURE;
					goto cleanup;
				}
			} else {
				bufs[r][idx] = raw;
			}
		}

		do_hash(bufs[r], size * sizeof(u16), "sha384", pre_hash[r]);
		printf("OTP reprog_ecc: %-8s pre-hash : ", otp_ecc_prog_regions[r].name);
		otp_print_hash_line(pre_hash[r], SHA384_SUM_LEN);
	}

	/* Phase 2: 3 write passes; ECC is toggled per-region */
	for (pass = 0; pass < OTP_REPROG_ECC_PASSES; pass++) {
		if (pass > 0) {
			printf("OTP reprog_ecc: waiting %ds...\n", OTP_REPROG_ECC_WAIT_MS / 1000);
			mdelay(OTP_REPROG_ECC_WAIT_MS);
		}

		printf("OTP reprog_ecc: pass %d/%d\n", pass + 1, OTP_REPROG_ECC_PASSES);

		for (r = 0; r < ARRAY_SIZE(otp_ecc_prog_regions); r++) {
			u32 addr;

			if (!bufs[r])
				continue;

			otp_ecc_set_enable(otp_ecc_prog_regions[r].ecc ? 1 : 0);

			for (addr = otp_ecc_prog_regions[r].start;
			     addr < otp_ecc_prog_regions[r].end; addr++) {
				u16 val = bufs[r][addr - otp_ecc_prog_regions[r].start];

				if (!val)
					continue;

				if (otp_prog(addr, val)) {
					printf("OTP reprog_ecc: prog failed at 0x%x\n", addr);
					ret = CMD_RET_FAILURE;
					goto cleanup;
				}
			}
		}
	}

	/* Phase 3: verify - ECC-read each programmed region back and compare its hash */
	for (r = 0; r < ARRAY_SIZE(otp_ecc_prog_regions); r++) {
		u32 size, addr;

		if (!bufs[r])
			continue;

		size = otp_ecc_prog_regions[r].end - otp_ecc_prog_regions[r].start;

		otp_ecc_set_enable(otp_ecc_prog_regions[r].ecc ? 1 : 0);

		for (addr = otp_ecc_prog_regions[r].start;
		     addr < otp_ecc_prog_regions[r].end; addr++) {
			u32 idx = addr - otp_ecc_prog_regions[r].start;

			if (otp_read(addr, &bufs[r][idx])) {
				printf("OTP reprog_ecc: verify read failed at 0x%x\n", addr);
				ret = CMD_RET_FAILURE;
				goto cleanup;
			}
		}

		do_hash(bufs[r], size * sizeof(u16), "sha384", post_hash);

		if (memcmp(pre_hash[r], post_hash, SHA384_SUM_LEN) != 0) {
			printf("OTP reprog_ecc: %-8s post-hash: ", otp_ecc_prog_regions[r].name);
			otp_print_hash_line(post_hash, SHA384_SUM_LEN);
			otp_err("OTP reprog_ecc: %s hash mismatch after programming - data may be corrupted",
				otp_ecc_prog_regions[r].name);
			region_mismatch[r] = true;
			ret = CMD_RET_FAILURE;
		}
	}

	printf("\nOTP reprog_ecc: summary\n");
	printf("  %-11s %-13s%-10s%s\n", "Region", "Policy(orig)", "Pre-ECC", "Result");
	for (r = 0; r < ARRAY_SIZE(otp_ecc_prog_regions); r++) {
		const char *pre_ecc = "n/a";
		const char *result, *color;

		if (otp_ecc_prog_regions[r].skip_if_ecc)
			pre_ecc = region_has_ecc[r] ? "yes" : "no";

		if (region_has_ecc[r]) {
			result = "skipped";
			color = ANSI_COLOR_CYAN;
		} else if (region_mismatch[r]) {
			result = "MISMATCH";
			color = ANSI_COLOR_RED;
		} else {
			result = "verified OK";
			color = ANSI_COLOR_GREEN;
		}

		printf("  %-11s %-13s%-10s%s%s" ANSI_COLOR_RESET "\n",
		       otp_ecc_prog_regions[r].name,
		       saved_ecc_en[r] ? "enabled" : "disabled", pre_ecc, color, result);
	}

	if (ret == CMD_RET_SUCCESS)
		printf(ANSI_COLOR_GREEN
		       "OTP reprog_ecc: done. Run 'otp <dev> ecc enable' to permanently enable global ECC."
		       ANSI_COLOR_RESET "\n");

cleanup:
	otp_ecc_set_enable(0);
	for (r = 0; r < policy_saved; r++) {
		if (otp_set_ecc_policy(otp_ecc_prog_regions[r].region_id, saved_ecc_en[r]))
			printf("OTP reprog_ecc: failed to restore %s's ECC policy\n",
			       otp_ecc_prog_regions[r].name);
	}
	for (r = 0; r < ARRAY_SIZE(otp_ecc_prog_regions); r++)
		free(bufs[r]);
	free(bufs);

	return ret;
}

static struct cmd_tbl cmd_otp[] = {
	U_BOOT_CMD_MKENT(version, 1, 0, do_otpver, "", ""),
	U_BOOT_CMD_MKENT(read, 4, 0, do_otpread, "", ""),
	U_BOOT_CMD_MKENT(prog, 7, 0, do_otpprog, "", ""),
	U_BOOT_CMD_MKENT(pb, 8, 0, do_otppb, "", ""),
	U_BOOT_CMD_MKENT(patch, 5, 0, do_otppatch, "", ""),
	U_BOOT_CMD_MKENT(ecc, 5, 0, do_otpecc, "", ""),
	U_BOOT_CMD_MKENT(info, 3, 0, do_otpinfo, "", ""),
	U_BOOT_CMD_MKENT(test, 2, 0, do_otptest, "", ""),
	U_BOOT_CMD_MKENT(reprog_ecc, 4, 0, do_otpreprog_ecc, "", ""),
};

int do_driver_init(int argc, char *const argv[])
{
	int index;
	int ret;
	char *name;

	index = simple_strtoul(argv[1], NULL, 10);

	switch (index) {
	case 0:
		name = OTP_DEVICE_NAME_0;
		break;
	case 1:
		name = OTP_DEVICE_NAME_1;
		break;
	default:
		printf("Unknown OTP device index %d\n", index);
		return CMD_RET_USAGE;
	}

	/*
	 * Native OTP controller access takes priority; only fall back to the
	 * BootMCU IPC channel if this core has no direct access to it (e.g.
	 * OTP ownership is locked to BootMCU - see master protection).
	 */
	ret = uclass_get_device_by_name(UCLASS_MISC, name, &otp_dev);
	if (ret) {
		if (!IS_ENABLED(CONFIG_ASPEED_OTP_IPC)) {
			printf("%s: get Aspeed otp driver failed\n", __func__);
			return ret;
		}

		debug("%s: native otp driver unavailable (%d), falling back to IPC\n",
		      __func__, ret);
		otp_dev = NULL;
	}

	return 0;
}

static int do_ast_otp(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	union otp_pro_sts *pro_sts;
	struct cmd_tbl *cp;
	u32 ver;
	int ret;
	u16 otp_conf0;

	if (argc < 2) {
		otp_err("otp: missing <dev>");
		return CMD_RET_USAGE;
	}

	ret = do_driver_init(argc, argv);
	if (ret)
		return ret;

	printf("OTP backend: %s\n", otp_use_ipc() ? "IPC (BootMCU)" : "native");

	/* Drop the otp command */
	argc--;
	argv++;

	cp = find_cmd_tbl(argv[1], cmd_otp, ARRAY_SIZE(cmd_otp));

	/* Drop the otp command */
	argc--;
	argv++;

	if (!cp) {
		otp_err("otp: unknown subcommand '%s'", argv[0]);
		return CMD_RET_USAGE;
	}
	if (argc > cp->maxargs) {
		otp_err("otp %s: too many arguments (%d)", argv[0], argc);
		return CMD_RET_USAGE;
	}
	if (flag == CMD_FLAG_REPEAT && !cmd_is_repeatable(cp))
		return CMD_RET_SUCCESS;

	ver = chip_version();
	switch (ver) {
	case OTP_AST2700_A0:
		printf("Chip: AST2700-A0 is deprecated\n");
		break;
	case OTP_AST2700_A1:
		printf("Chip: AST2700-A1\n");
		info_cb.version = OTP_AST2700_A1;
		info_cb.rbp_info = a1_rbp_info;
		info_cb.rbp_info_len = ARRAY_SIZE(a1_rbp_info);
		info_cb.conf_info = a1_conf_info;
		info_cb.conf_info_len = ARRAY_SIZE(a1_conf_info);
		info_cb.strap_info = a1_strap_info;
		info_cb.strap_info_len = ARRAY_SIZE(a1_strap_info);
		info_cb.strap_ext_info = a1_strap_ext_info;
		info_cb.strap_ext_info_len = ARRAY_SIZE(a1_strap_ext_info);
		info_cb.cal_info = a1_cal_info;
		info_cb.cal_info_len = ARRAY_SIZE(a1_cal_info);
		info_cb.key_info = a1_key_type;
		info_cb.key_info_len = ARRAY_SIZE(a1_key_type);
		break;
	case OTP_AST2700_A2:
		printf("Chip: AST2700-A2\n");
		info_cb.version = OTP_AST2700_A2;
		info_cb.rbp_info = a2_rbp_info;
		info_cb.rbp_info_len = ARRAY_SIZE(a2_rbp_info);
		info_cb.conf_info = a2_conf_info;
		info_cb.conf_info_len = ARRAY_SIZE(a2_conf_info);
		info_cb.strap_info = a2_strap_info;
		info_cb.strap_info_len = ARRAY_SIZE(a2_strap_info);
		info_cb.strap_ext_info = a2_strap_ext_info;
		info_cb.strap_ext_info_len = ARRAY_SIZE(a2_strap_ext_info);
		info_cb.cal_info = a2_cal_info;
		info_cb.cal_info_len = ARRAY_SIZE(a2_cal_info);
		info_cb.key_info = a2_key_type;
		info_cb.key_info_len = ARRAY_SIZE(a2_key_type);
		break;
	default:
		printf("SOC is not supported\n");
		return CMD_RET_FAILURE;
	}

	otp_read_conf(0, &otp_conf0);
	pro_sts = &info_cb.pro_sts;
	pro_sts->value = otp_conf0;

	ret = cp->cmd(cmdtp, flag, argc, argv);

	return ret;
}

U_BOOT_CMD(otp, 9, 0,  do_ast_otp,
	   "ASPEED One-Time-Programmable sub-system",
	   "<dev> version\n"
	   "otp <dev> read rom|rbp|conf|strap|strap-pro|strap-ext|strap-ext-vld|u-data|s-data|cptra|puf [<otp_w_offset> <w_count>]\n"
	   "otp <dev> read <region>: omitting <otp_w_offset>/<w_count> dumps that whole region\n"
	   "otp <dev> read all (dumps every OTP word except HW PUF)\n"
	   "otp <dev> pb rbp|conf|u-data|s-data|cptra [o] [force] <otp_w_offset> <bit_offset> <value>\n"
	   "otp <dev> pb strap [o] [final] [shadow|no-shadow] <bit_offset> <value>\n"
	   "otp <dev> pb strap-pro [o] [shadow|no-shadow] <bit_offset> <value>\n"
	   "otp <dev> pb strap-ext-vld all [o] [force]\n"
	   "otp <dev> pb strap-ext|strap-ext-vld [o] [force] (interactive: enter bit offsets one at a time, \"end\" to finish)\n"
	   "otp <dev> pb strap-ext|strap-ext-vld [o] [force] <word-aligned bit_offset> <full word value>\n"
	   "otp <dev> pb: \"o\" skips \"type YES\"; \"force\" overrides the refusal to rewrite an\n"
	   "    ECC-active word that already has data (rewriting it would corrupt its parity)\n"
	   "otp <dev> pb strap/strap-pro: on a chip whose ROM patch is newer than v9, also mirrors\n"
	   "    OTPSTRAP into its RBP shadow - \"strap-pro\" always mirrors the write-protect words\n"
	   "    (OTPRBP_STRAP_WR_PROT_LSB/MSB_BK); \"strap\" only mirrors the current XOR'd value\n"
	   "    (OTPRBP_STRAP_LSB/MSB_BK) when \"final\" is passed, since the value can still change\n"
	   "    on a later \"strap\" call and the shadow can't be un-set once burned; \"shadow\"/\n"
	   "    \"no-shadow\" force the shadow mirroring on/off instead of auto-detecting (for testing)\n"
	   "otp <dev> prog [o] [force] [skip-wp] [reprog] [rom|rbp|conf|strap|strap-ext|s-data|cptra|u-data] <addr>\n"
	   "otp <dev> prog: \"o\" skips \"type YES\"; \"force\" overrides the refusal to rewrite an\n"
	   "    ECC-active region whose existing data conflicts with the image; \"skip-wp\" continues\n"
	   "    past a region's static write-protect fuse instead of aborting (prints a warning) - it\n"
	   "    does not affect the separate strap writability check (protected/exhausted bits);\n"
	   "    \"reprog\" re-asserts a word already equal to the image's value instead of skipping it;\n"
	   "    naming one region only programs that region out of the image instead of every region\n"
	   "    the image includes (error if the image doesn't include it)\n"
	   "otp <dev> info key|rbp|conf|strap|strap-ext|rompatch|mt-stage|hsm|prot\n"
	   "otp <dev> patch prog <dram_addr> <otp_w_offset> <w_count>\n"
	   "otp <dev> patch enable pre|post <otp_start_w_offset> <w_count>\n"
	   "otp <dev> ecc status|tmp-enable|tmp-disable\n"
	   "otp <dev> ecc enable [o] (permanently burns the OTP strap ECC-enable fuse)\n"
	   "otp <dev> ecc policy dump\n"
	   "otp <dev> ecc policy set rom|conf|strap-ext|u-data|s-data|cptra|puf enable|disable\n"
	   "otp <dev> test prov\n"
	   "otp <dev> reprog_ecc [o] [--ref <addr>] (re-programs ECC-capable regions' data with\n"
	   "    parity, does not touch the global-ECC fuse - follow with 'otp <dev> ecc enable'\n"
	   "    to permanently latch global ECC on)\n"
	   "otp <dev> reprog_ecc: \"o\" skips the \"type YES\" confirm\n"
	  );
