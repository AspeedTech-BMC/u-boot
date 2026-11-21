/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Copyright 2026 Aspeed Technology Inc.
 *
 * Helpers implemented in otp_ast2700.c, shared with otp_upgrade_ast2700.c.
 */
#ifndef _CMD_ASPEED_OTP_AST2700_API_H
#define _CMD_ASPEED_OTP_AST2700_API_H

#include <linux/types.h>

/* argv[1] is the OTP device index, as in "otp <dev> ..." */
int do_driver_init(int argc, char *const argv[]);
int otp_read_multi(u32 addr, u16 *data, int num);
int otp_ecc_get_status(int *status);
int otp_get_rom_patch_version(u32 *version);
int otp_print_hsm_info(void);

#endif /* _CMD_ASPEED_OTP_AST2700_API_H */
