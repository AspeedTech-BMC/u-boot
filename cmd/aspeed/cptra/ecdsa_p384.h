/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Copyright 2026 Aspeed Technology Inc.
 */
#ifndef _CMD_ASPEED_ECDSA_P384_H
#define _CMD_ASPEED_ECDSA_P384_H

#include <linux/types.h>

#define ECDSA_P384_BYTES	48

/**
 * ecdsa_p384_verify() - verify an ECDSA P-384 signature in software
 *
 * All values are big-endian, ECDSA_P384_BYTES long.
 *
 * @qx:		public key x coordinate
 * @qy:		public key y coordinate
 * @hash:	SHA-384 digest of the signed data
 * @r:		signature r
 * @s:		signature s
 * Return: 0 if the signature is valid, -EINVAL if the public key is not a
 * point on the curve, -EBADMSG if the signature does not verify.
 */
int ecdsa_p384_verify(const u8 *qx, const u8 *qy, const u8 *hash,
		      const u8 *r, const u8 *s);

#endif /* _CMD_ASPEED_ECDSA_P384_H */
