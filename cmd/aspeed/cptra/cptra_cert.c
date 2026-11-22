// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright 2026 Aspeed Technology Inc.
 *
 * Minimal X.509 support for Caliptra certificate chains. It parses just
 * what verification needs from ecdsa-with-SHA384 / P-384 certificates and
 * checks issuers the way aspeed_app's mbedtls-based cert_chain_verify
 * (mbedtls_x509_crt_verify(), no time support) does: names, CA bit,
 * keyCertSign, path length and the signature. Validity dates are not
 * checked, since U-Boot has no trusted time.
 */

#include <stdio.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/types.h>
#include <u-boot/sha512.h>
#include "cptra_cert.h"
#include "ecdsa_p384.h"

#define ASN1_BOOLEAN		0x01
#define ASN1_INTEGER		0x02
#define ASN1_BIT_STRING		0x03
#define ASN1_OCTET_STRING	0x04
#define ASN1_OID		0x06
#define ASN1_UTF8_STRING	0x0c
#define ASN1_PRINTABLE_STRING	0x13
#define ASN1_SEQUENCE		0x30
#define ASN1_SET		0x31
#define ASN1_CTX(n)		(0x80 | (n))	/* [n] IMPLICIT, primitive */
#define ASN1_CTX_CONS(n)	(0xa0 | (n))	/* [n] EXPLICIT */

/* OID contents */
static const u8 oid_ecdsa_sha384[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x03 };
static const u8 oid_ec_public_key[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01 };
static const u8 oid_secp384r1[] = { 0x2b, 0x81, 0x04, 0x00, 0x22 };
static const u8 oid_basic_constraints[] = { 0x55, 0x1d, 0x13 };
static const u8 oid_key_usage[] = { 0x55, 0x1d, 0x0f };
static const u8 oid_common_name[] = { 0x55, 0x04, 0x03 };

#define KU_KEY_CERT_SIGN	0x04	/* keyUsage bit 5 in the first byte */

/* A DER byte range being read from p to end */
struct der {
	const u8 *p;
	const u8 *end;
};

/* Reads the next TLV of any tag into *tag and *val */
static int der_get(struct der *d, u8 *tag, struct der *val)
{
	const u8 *p = d->p;
	size_t len;
	int n;

	if (d->end - p < 2)
		return -EINVAL;

	*tag = *p++;
	if ((*tag & 0x1f) == 0x1f)	/* high tag numbers are never needed here */
		return -EINVAL;

	if (*p < 0x80) {
		len = *p++;
	} else {
		n = *p++ & 0x7f;
		if (n < 1 || n > 3 || d->end - p < n)
			return -EINVAL;
		for (len = 0; n; n--)
			len = len << 8 | *p++;
	}

	if ((size_t)(d->end - p) < len)
		return -EINVAL;

	val->p = p;
	val->end = p + len;
	d->p = p + len;

	return 0;
}

/* Reads the next TLV, which must have tag @tag */
static int der_next(struct der *d, u8 tag, struct der *val)
{
	struct der save = *d;
	u8 got;

	if (der_get(d, &got, val) || got != tag) {
		*d = save;
		return -EINVAL;
	}

	return 0;
}

static bool der_peek(const struct der *d, u8 tag)
{
	return d->p < d->end && *d->p == tag;
}

static bool der_done(const struct der *d)
{
	return d->p == d->end;
}

static size_t der_len(const struct der *d)
{
	return d->end - d->p;
}

static bool der_is(const struct der *d, const u8 *bytes, size_t len)
{
	return der_len(d) == len && !memcmp(d->p, bytes, len);
}

/* Reads a non-negative INTEGER of at most ECDSA_P384_BYTES into out, big-endian */
static int der_uint384(struct der *d, u8 *out)
{
	struct der v;
	size_t len;

	if (der_next(d, ASN1_INTEGER, &v) || !der_len(&v) || (v.p[0] & 0x80))
		return -EINVAL;

	while (der_len(&v) > 1 && !v.p[0])
		v.p++;

	len = der_len(&v);
	if (len > ECDSA_P384_BYTES)
		return -EINVAL;

	memset(out, 0, ECDSA_P384_BYTES - len);
	memcpy(out + ECDSA_P384_BYTES - len, v.p, len);

	return 0;
}

/* AlgorithmIdentifier: ecdsa-with-SHA384, parameters absent (RFC 5758) */
static int parse_sig_alg(struct der *d)
{
	struct der alg, oid;

	if (der_next(d, ASN1_SEQUENCE, &alg) || der_next(&alg, ASN1_OID, &oid) ||
	    !der_is(&oid, oid_ecdsa_sha384, sizeof(oid_ecdsa_sha384)) || !der_done(&alg))
		return -EINVAL;

	return 0;
}

/* SubjectPublicKeyInfo: id-ecPublicKey on secp384r1, uncompressed point */
static int parse_spki(struct der *d, struct cptra_cert *crt)
{
	struct der spki, alg, oid, key;

	if (der_next(d, ASN1_SEQUENCE, &spki) || der_next(&spki, ASN1_SEQUENCE, &alg) ||
	    der_next(&alg, ASN1_OID, &oid) ||
	    !der_is(&oid, oid_ec_public_key, sizeof(oid_ec_public_key)) ||
	    der_next(&alg, ASN1_OID, &oid) ||
	    !der_is(&oid, oid_secp384r1, sizeof(oid_secp384r1)) || !der_done(&alg))
		return -EINVAL;

	/* BIT STRING: 0 unused bits, then 0x04 || X || Y */
	if (der_next(&spki, ASN1_BIT_STRING, &key) || !der_done(&spki) ||
	    der_len(&key) != 2 + 2 * ECDSA_P384_BYTES || key.p[0] || key.p[1] != 0x04)
		return -EINVAL;

	memcpy(crt->qx, key.p + 2, ECDSA_P384_BYTES);
	memcpy(crt->qy, key.p + 2 + ECDSA_P384_BYTES, ECDSA_P384_BYTES);

	return 0;
}

/* BasicConstraints ::= SEQUENCE { cA BOOLEAN DEFAULT FALSE, pathLenConstraint INTEGER OPTIONAL } */
static int parse_basic_constraints(struct der *val, struct cptra_cert *crt)
{
	struct der bc, v;

	if (der_next(val, ASN1_SEQUENCE, &bc) || !der_done(val))
		return -EINVAL;

	if (der_peek(&bc, ASN1_BOOLEAN)) {
		if (der_next(&bc, ASN1_BOOLEAN, &v) || der_len(&v) != 1)
			return -EINVAL;
		crt->ca = v.p[0];
	}

	if (der_peek(&bc, ASN1_INTEGER)) {
		if (der_next(&bc, ASN1_INTEGER, &v) || der_len(&v) != 1 || (v.p[0] & 0x80))
			return -EINVAL;
		crt->max_pathlen = v.p[0];
	}

	return der_done(&bc) ? 0 : -EINVAL;
}

/* KeyUsage ::= BIT STRING */
static int parse_key_usage(struct der *val, struct cptra_cert *crt)
{
	struct der ku;

	if (der_next(val, ASN1_BIT_STRING, &ku) || !der_done(val) || !der_len(&ku))
		return -EINVAL;

	crt->has_key_usage = true;
	crt->key_cert_sign = der_len(&ku) > 1 && (ku.p[1] & KU_KEY_CERT_SIGN);

	return 0;
}

/* [3] EXPLICIT Extensions ::= SEQUENCE OF Extension */
static int parse_extensions(struct der *d, struct cptra_cert *crt)
{
	struct der wrap, exts, ext, oid, v;

	if (der_next(d, ASN1_CTX_CONS(3), &wrap) || der_next(&wrap, ASN1_SEQUENCE, &exts) ||
	    !der_done(&wrap))
		return -EINVAL;

	while (!der_done(&exts)) {
		/* Extension ::= SEQUENCE { extnID, critical BOOLEAN DEFAULT FALSE, extnValue } */
		if (der_next(&exts, ASN1_SEQUENCE, &ext) || der_next(&ext, ASN1_OID, &oid))
			return -EINVAL;
		if (der_peek(&ext, ASN1_BOOLEAN) && der_next(&ext, ASN1_BOOLEAN, &v))
			return -EINVAL;
		if (der_next(&ext, ASN1_OCTET_STRING, &v) || !der_done(&ext))
			return -EINVAL;

		if (der_is(&oid, oid_basic_constraints, sizeof(oid_basic_constraints))) {
			if (parse_basic_constraints(&v, crt))
				return -EINVAL;
		} else if (der_is(&oid, oid_key_usage, sizeof(oid_key_usage))) {
			if (parse_key_usage(&v, crt))
				return -EINVAL;
		}
	}

	return 0;
}

int cptra_cert_parse(struct cptra_cert *crt, const u8 *der, size_t len,
		     const char **why)
{
	struct der top = { der, der + len };
	struct der cert, tbs, v, bits, sig;
	u8 tag;

	memset(crt, 0, sizeof(*crt));
	crt->max_pathlen = -1;
	*why = "malformed DER";

	/* Certificate ::= SEQUENCE { tbsCertificate, signatureAlgorithm, signatureValue } */
	if (der_next(&top, ASN1_SEQUENCE, &cert) || !der_done(&top))
		return -EINVAL;

	crt->tbs = cert.p;
	if (der_next(&cert, ASN1_SEQUENCE, &tbs))
		return -EINVAL;
	crt->tbs_len = cert.p - crt->tbs;

	/* [0] EXPLICIT version, then serialNumber */
	if (der_peek(&tbs, ASN1_CTX_CONS(0)) && der_next(&tbs, ASN1_CTX_CONS(0), &v))
		return -EINVAL;
	if (der_next(&tbs, ASN1_INTEGER, &v))
		return -EINVAL;

	if (parse_sig_alg(&tbs)) {
		*why = "not signed with ecdsa-with-SHA384";
		return -EINVAL;
	}

	if (der_next(&tbs, ASN1_SEQUENCE, &v))
		return -EINVAL;
	crt->issuer = v.p;
	crt->issuer_len = der_len(&v);

	if (der_next(&tbs, ASN1_SEQUENCE, &v))	/* validity */
		return -EINVAL;

	if (der_next(&tbs, ASN1_SEQUENCE, &v))
		return -EINVAL;
	crt->subject = v.p;
	crt->subject_len = der_len(&v);

	if (parse_spki(&tbs, crt)) {
		*why = "public key is not an uncompressed P-384 key";
		return -EINVAL;
	}

	/* issuerUniqueID [1], subjectUniqueID [2] */
	if (der_peek(&tbs, ASN1_CTX(1)) && der_get(&tbs, &tag, &v))
		return -EINVAL;
	if (der_peek(&tbs, ASN1_CTX(2)) && der_get(&tbs, &tag, &v))
		return -EINVAL;

	if (der_peek(&tbs, ASN1_CTX_CONS(3)) && parse_extensions(&tbs, crt))
		return -EINVAL;

	if (!der_done(&tbs))
		return -EINVAL;

	/* Outer signatureAlgorithm must match the one in tbsCertificate */
	if (parse_sig_alg(&cert)) {
		*why = "not signed with ecdsa-with-SHA384";
		return -EINVAL;
	}

	/* BIT STRING (0 unused bits) wrapping ECDSA-Sig-Value ::= SEQUENCE { r, s } */
	if (der_next(&cert, ASN1_BIT_STRING, &bits) || !der_done(&cert) ||
	    !der_len(&bits) || bits.p[0])
		return -EINVAL;
	bits.p++;
	if (der_next(&bits, ASN1_SEQUENCE, &sig) || !der_done(&bits) ||
	    der_uint384(&sig, crt->sig_r) || der_uint384(&sig, crt->sig_s) || !der_done(&sig))
		return -EINVAL;

	*why = NULL;

	return 0;
}

static bool ascii_caseless_eq(const u8 *a, const u8 *b, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		u8 x = a[i], y = b[i];

		if (x >= 'A' && x <= 'Z')
			x += 'a' - 'A';
		if (y >= 'A' && y <= 'Z')
			y += 'a' - 'A';
		if (x != y)
			return false;
	}

	return true;
}

static bool is_caseless_string(u8 tag)
{
	return tag == ASN1_UTF8_STRING || tag == ASN1_PRINTABLE_STRING;
}

/*
 * Compares two Name contents like mbedtls's x509_name_cmp(): same RDN
 * structure, same attribute types in the same order, and values that are
 * byte-identical with the same tag, or caseless-equal when both are
 * UTF8String or PrintableString.
 */
static bool name_eq(const u8 *a, size_t a_len, const u8 *b, size_t b_len)
{
	struct der na = { a, a + a_len }, nb = { b, b + b_len };
	struct der sa, sb, aa, ab, oa, ob, va, vb;
	u8 ta, tb;

	while (!der_done(&na) || !der_done(&nb)) {
		if (der_next(&na, ASN1_SET, &sa) || der_next(&nb, ASN1_SET, &sb))
			return false;

		while (!der_done(&sa) || !der_done(&sb)) {
			if (der_next(&sa, ASN1_SEQUENCE, &aa) ||
			    der_next(&sb, ASN1_SEQUENCE, &ab) ||
			    der_next(&aa, ASN1_OID, &oa) || der_next(&ab, ASN1_OID, &ob) ||
			    der_get(&aa, &ta, &va) || der_get(&ab, &tb, &vb) ||
			    !der_done(&aa) || !der_done(&ab))
				return false;

			if (!der_is(&oa, ob.p, der_len(&ob)) || der_len(&va) != der_len(&vb))
				return false;

			if (ta == tb && !memcmp(va.p, vb.p, der_len(&va)))
				continue;

			if (!is_caseless_string(ta) || !is_caseless_string(tb) ||
			    !ascii_caseless_eq(va.p, vb.p, der_len(&va)))
				return false;
		}
	}

	return true;
}

/* Prints a Name's first commonName, or "?" */
static void print_cn(const u8 *name, size_t len)
{
	struct der n = { name, name + len };
	struct der set, atv, oid, val;
	u8 tag;

	while (!der_next(&n, ASN1_SET, &set)) {
		while (!der_next(&set, ASN1_SEQUENCE, &atv)) {
			if (!der_next(&atv, ASN1_OID, &oid) &&
			    der_is(&oid, oid_common_name, sizeof(oid_common_name)) &&
			    !der_get(&atv, &tag, &val)) {
				printf("%.*s", (int)der_len(&val), (const char *)val.p);
				return;
			}
		}
	}

	printf("?");
}

int cptra_cert_check_issuer(const struct cptra_cert *child,
			    const struct cptra_cert *parent, int child_depth,
			    const char **why)
{
	u8 hash[SHA384_SUM_LEN];
	int ret;

	if (!name_eq(child->issuer, child->issuer_len, parent->subject, parent->subject_len)) {
		*why = "issuer name does not match";
		return -EINVAL;
	}

	if (!parent->ca) {
		*why = "issuer is not a CA";
		return -EINVAL;
	}

	if (parent->has_key_usage && !parent->key_cert_sign) {
		*why = "issuer key usage lacks keyCertSign";
		return -EINVAL;
	}

	/* child_depth = CA certificates between the leaf and parent */
	if (parent->max_pathlen >= 0 && child_depth > parent->max_pathlen) {
		*why = "issuer path length constraint exceeded";
		return -EINVAL;
	}

	sha384_csum_wd(child->tbs, child->tbs_len, hash, CHUNKSZ_SHA384);
	ret = ecdsa_p384_verify(parent->qx, parent->qy, hash, child->sig_r, child->sig_s);
	if (ret == -EINVAL) {
		*why = "issuer public key is not on the P-384 curve";
		return ret;
	}
	if (ret) {
		*why = "signature does not verify";
		return ret;
	}

	return 0;
}

int cptra_cert_verify_chain(const u8 *chain, size_t len, int expected,
			    const struct cptra_cert_anchor *root,
			    const struct cptra_cert_anchor *subs, int n_subs)
{
	struct cptra_cert root_crt;
	struct cptra_cert sub[CPTRA_CERT_MAX];
	struct cptra_cert crt[CPTRA_CERT_MAX];
	const char *why, *top_why = NULL;
	struct der d = { chain, chain + len };
	struct der v;
	const u8 *start;
	int i, anchor, n = 0;
	u8 tag;

	if (expected < 1 || n_subs < 1 || n_subs > CPTRA_CERT_MAX)
		return -EINVAL;

	printf("Verifying Sub CA certificates against %s...\n", root->name);

	if (cptra_cert_parse(&root_crt, root->der, root->len, &why)) {
		printf("%s certificate parse failed: %s\n", root->name, why);
		return -EINVAL;
	}

	/* Each step prints "  [step/total] <cert> ... " before the slow ECDSA verify */
	for (i = 0; i < n_subs; i++) {
		printf("  [%d/%d] Sub CA %s ... ", i + 1, n_subs, subs[i].name);

		if (cptra_cert_parse(&sub[i], subs[i].der, subs[i].len, &why)) {
			printf("FAILED, parse error: %s\n", why);
			return -EINVAL;
		}

		if (cptra_cert_check_issuer(&sub[i], &root_crt, 0, &why)) {
			printf("FAILED: %s\n", why);
			return -EINVAL;
		}

		printf("OK\n");
	}

	while (!der_done(&d)) {
		start = d.p;
		if (der_get(&d, &tag, &v) || tag != ASN1_SEQUENCE) {
			printf("Certificate chain: bad DER at offset %d\n", (int)(start - chain));
			return -EINVAL;
		}

		if (n == CPTRA_CERT_MAX) {
			printf("Certificate chain: more than %d certificates\n", CPTRA_CERT_MAX);
			return -EINVAL;
		}

		if (cptra_cert_parse(&crt[n], start, d.p - start, &why)) {
			printf("Certificate %d parse failed: %s\n", n, why);
			return -EINVAL;
		}
		n++;
	}

	printf("Certificate chain: %d certificates, %d bytes\n", n, (int)len);
	for (i = 0; i < n; i++) {
		printf("  [%d] CN=", i);
		print_cn(crt[i].subject, crt[i].subject_len);
		printf(", issuer CN=");
		print_cn(crt[i].issuer, crt[i].issuer_len);
		printf("\n");
	}

	if (n != expected) {
		printf("Certificate chain verification failed, %d certificates, expected %d\n",
		       n, expected);
		return -EINVAL;
	}

	/* From the Sub CA down to the leaf: [0] by a Sub CA, then [i] by [i - 1] */
	printf("Verifying certificate chain...\n");

	printf("  [1/%d] [0] CN=", n);
	print_cn(crt[0].subject, crt[0].subject_len);
	printf(", issued by a Sub CA ... ");

	for (anchor = 0; anchor < n_subs; anchor++) {
		if (!cptra_cert_check_issuer(&crt[0], &sub[anchor], n - 1, &why))
			break;
		/* Keep the reason from the Sub CA the name points at, if any */
		if (!top_why || name_eq(crt[0].issuer, crt[0].issuer_len,
					sub[anchor].subject, sub[anchor].subject_len))
			top_why = why;
	}

	if (anchor == n_subs) {
		printf("FAILED: %s\n", top_why);
		return -EINVAL;
	}

	printf("OK (Sub CA %s)\n", subs[anchor].name);

	for (i = 1; i < n; i++) {
		printf("  [%d/%d] [%d] CN=", i + 1, n, i);
		print_cn(crt[i].subject, crt[i].subject_len);
		printf(", issued by [%d] ... ", i - 1);

		if (cptra_cert_check_issuer(&crt[i], &crt[i - 1], n - 1 - i, &why)) {
			printf("FAILED: %s\n", why);
			return -EINVAL;
		}

		printf("OK\n");
	}

	printf("Certificate chain verified by Sub CA %s successfully !!!\n", subs[anchor].name);

	return 0;
}
