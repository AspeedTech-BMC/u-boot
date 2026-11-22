/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Copyright 2026 Aspeed Technology Inc.
 *
 * Minimal X.509 support for Caliptra certificate chains: DER parsing of
 * ecdsa-with-SHA384 / P-384 certificates and chain verification.
 */
#ifndef _CMD_ASPEED_CPTRA_CERT_H
#define _CMD_ASPEED_CPTRA_CERT_H

#include <linux/types.h>
#include "ecdsa_p384.h"

/* Most certificates a chain, or a set of trust anchors, may hold */
#define CPTRA_CERT_MAX		8

struct cptra_cert {
	const u8 *tbs;		/* tbsCertificate TLV: the signed bytes */
	size_t tbs_len;
	const u8 *issuer;	/* issuer Name contents */
	size_t issuer_len;
	const u8 *subject;	/* subject Name contents */
	size_t subject_len;
	u8 qx[ECDSA_P384_BYTES];
	u8 qy[ECDSA_P384_BYTES];
	u8 sig_r[ECDSA_P384_BYTES];
	u8 sig_s[ECDSA_P384_BYTES];
	bool ca;		/* basicConstraints cA */
	int max_pathlen;	/* basicConstraints pathLenConstraint, -1 if none */
	bool has_key_usage;
	bool key_cert_sign;
};

struct cptra_cert_anchor {
	const char *name;
	const u8 *der;
	size_t len;
};

/**
 * cptra_cert_parse() - parse one DER certificate
 *
 * Only ecdsa-with-SHA384 signatures over P-384 public keys are accepted.
 * @crt points into @der, which must stay valid while @crt is used.
 *
 * @crt:	parsed certificate
 * @der:	certificate
 * @len:	exact length of the certificate
 * @why:	set to the reason on failure
 * Return: 0 or -EINVAL
 */
int cptra_cert_parse(struct cptra_cert *crt, const u8 *der, size_t len,
		     const char **why);

/**
 * cptra_cert_check_issuer() - check that @parent issued @child
 *
 * Checks the names, the parent's CA bit, keyCertSign key usage and path
 * length constraint, and then @child's signature with @parent's key.
 *
 * @child:		certificate to check
 * @parent:		candidate issuer
 * @child_depth:	@child's position above the leaf (leaf = 0)
 * @why:		set to the reason on failure
 * Return: 0 or a negative errno
 */
int cptra_cert_check_issuer(const struct cptra_cert *child,
			    const struct cptra_cert *parent, int child_depth,
			    const char **why);

/**
 * cptra_cert_verify_chain() - verify a certificate chain up to a root CA
 *
 * Checks every Sub CA against @root, and then @chain, which is ordered from
 * the certificate closest to the Sub CAs to the leaf (as Caliptra returns
 * it): each certificate must be issued by the one before it, and the first
 * by one of the Sub CAs. Progress and failures are printed.
 *
 * @chain:	concatenated DER certificates
 * @len:	length of @chain
 * @expected:	number of certificates @chain must hold
 * @root:	root CA
 * @subs:	Sub CAs issued by @root
 * @n_subs:	number of @subs, at most CPTRA_CERT_MAX
 * Return: 0 or a negative errno
 */
int cptra_cert_verify_chain(const u8 *chain, size_t len, int expected,
			    const struct cptra_cert_anchor *root,
			    const struct cptra_cert_anchor *subs, int n_subs);

#endif /* _CMD_ASPEED_CPTRA_CERT_H */
