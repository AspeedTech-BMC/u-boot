// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright 2026 Aspeed Technology Inc.
 *
 * Software ECDSA P-384 signature verification (FIPS 186-4 section 6.4.2).
 *
 * Integers are 12 little-endian 32-bit limbs. Arithmetic mod p and mod n
 * uses Montgomery multiplication (R = 2^384), inverses use Fermat's little
 * theorem, and points use Jacobian coordinates with a = -3. Only public
 * values are processed, so nothing here tries to be constant time.
 */

#include <linux/errno.h>
#include <linux/string.h>
#include <linux/types.h>
#include "ecdsa_p384.h"

#define N	12	/* limbs */

static const u8 p384_p[ECDSA_P384_BYTES] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xff, 0xff,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff,
};

static const u8 p384_b[ECDSA_P384_BYTES] = {
	0xb3, 0x31, 0x2f, 0xa7, 0xe2, 0x3e, 0xe7, 0xe4, 0x98, 0x8e, 0x05, 0x6b,
	0xe3, 0xf8, 0x2d, 0x19, 0x18, 0x1d, 0x9c, 0x6e, 0xfe, 0x81, 0x41, 0x12,
	0x03, 0x14, 0x08, 0x8f, 0x50, 0x13, 0x87, 0x5a, 0xc6, 0x56, 0x39, 0x8d,
	0x8a, 0x2e, 0xd1, 0x9d, 0x2a, 0x85, 0xc8, 0xed, 0xd3, 0xec, 0x2a, 0xef,
};

static const u8 p384_gx[ECDSA_P384_BYTES] = {
	0xaa, 0x87, 0xca, 0x22, 0xbe, 0x8b, 0x05, 0x37, 0x8e, 0xb1, 0xc7, 0x1e,
	0xf3, 0x20, 0xad, 0x74, 0x6e, 0x1d, 0x3b, 0x62, 0x8b, 0xa7, 0x9b, 0x98,
	0x59, 0xf7, 0x41, 0xe0, 0x82, 0x54, 0x2a, 0x38, 0x55, 0x02, 0xf2, 0x5d,
	0xbf, 0x55, 0x29, 0x6c, 0x3a, 0x54, 0x5e, 0x38, 0x72, 0x76, 0x0a, 0xb7,
};

static const u8 p384_gy[ECDSA_P384_BYTES] = {
	0x36, 0x17, 0xde, 0x4a, 0x96, 0x26, 0x2c, 0x6f, 0x5d, 0x9e, 0x98, 0xbf,
	0x92, 0x92, 0xdc, 0x29, 0xf8, 0xf4, 0x1d, 0xbd, 0x28, 0x9a, 0x14, 0x7c,
	0xe9, 0xda, 0x31, 0x13, 0xb5, 0xf0, 0xb8, 0xc0, 0x0a, 0x60, 0xb1, 0xce,
	0x1d, 0x7e, 0x81, 0x9d, 0x7a, 0x43, 0x1d, 0x7c, 0x90, 0xea, 0x0e, 0x5f,
};

static const u8 p384_n[ECDSA_P384_BYTES] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xc7, 0x63, 0x4d, 0x81, 0xf4, 0x37, 0x2d, 0xdf, 0x58, 0x1a, 0x0d, 0xb2,
	0x48, 0xb0, 0xa7, 0x7a, 0xec, 0xec, 0x19, 0x6a, 0xcc, 0xc5, 0x29, 0x73,
};

/* A prime modulus m with 2^383 < m < 2^384, set up for Montgomery arithmetic */
struct p384_mod {
	u32 m[N];
	u32 rr[N];	/* R^2 mod m */
	u32 one[N];	/* R mod m, i.e. 1 in Montgomery form */
	u32 m0inv;	/* -m^-1 mod 2^32 */
};

/* Jacobian point (X/Z^2, Y/Z^3), coordinates in Montgomery form; Z = 0 is infinity */
struct p384_point {
	u32 x[N];
	u32 y[N];
	u32 z[N];
};

static void bn_from_bytes(u32 *r, const u8 *b)
{
	int i;

	for (i = 0; i < N; i++) {
		const u8 *w = b + ECDSA_P384_BYTES - 4 * (i + 1);

		r[i] = (u32)w[0] << 24 | (u32)w[1] << 16 | (u32)w[2] << 8 | w[3];
	}
}

static bool bn_is_zero(const u32 *a)
{
	u32 acc = 0;
	int i;

	for (i = 0; i < N; i++)
		acc |= a[i];

	return !acc;
}

static int bn_cmp(const u32 *a, const u32 *b)
{
	int i;

	for (i = N - 1; i >= 0; i--) {
		if (a[i] != b[i])
			return a[i] > b[i] ? 1 : -1;
	}

	return 0;
}

static u32 bn_add(u32 *r, const u32 *a, const u32 *b)
{
	u64 c = 0;
	int i;

	for (i = 0; i < N; i++) {
		c += (u64)a[i] + b[i];
		r[i] = (u32)c;
		c >>= 32;
	}

	return (u32)c;
}

static u32 bn_sub(u32 *r, const u32 *a, const u32 *b)
{
	u64 borrow = 0;
	int i;

	for (i = 0; i < N; i++) {
		u64 d = (u64)a[i] - b[i] - borrow;

		r[i] = (u32)d;
		borrow = (d >> 32) & 1;
	}

	return (u32)borrow;
}

static bool bn_bit(const u32 *a, int bit)
{
	return (a[bit / 32] >> (bit % 32)) & 1;
}

/* r = a + b mod m, for a, b < m */
static void mod_add(u32 *r, const u32 *a, const u32 *b, const struct p384_mod *m)
{
	if (bn_add(r, a, b) || bn_cmp(r, m->m) >= 0)
		bn_sub(r, r, m->m);
}

/* r = a - b mod m, for a, b < m */
static void mod_sub(u32 *r, const u32 *a, const u32 *b, const struct p384_mod *m)
{
	if (bn_sub(r, a, b))
		bn_add(r, r, m->m);
}

/*
 * r = a * b / R mod m (CIOS Montgomery multiplication), for a < R and
 * b < m. r may alias a or b.
 */
static void mont_mul(u32 *r, const u32 *a, const u32 *b, const struct p384_mod *m)
{
	u32 t[N + 2] = { 0 };
	u64 uv, c;
	u32 q;
	int i, j;

	for (i = 0; i < N; i++) {
		c = 0;
		for (j = 0; j < N; j++) {
			uv = (u64)a[j] * b[i] + t[j] + c;
			t[j] = (u32)uv;
			c = uv >> 32;
		}
		uv = (u64)t[N] + c;
		t[N] = (u32)uv;
		t[N + 1] = (u32)(uv >> 32);

		q = t[0] * m->m0inv;
		uv = (u64)q * m->m[0] + t[0];
		c = uv >> 32;
		for (j = 1; j < N; j++) {
			uv = (u64)q * m->m[j] + t[j] + c;
			t[j - 1] = (u32)uv;
			c = uv >> 32;
		}
		uv = (u64)t[N] + c;
		t[N - 1] = (u32)uv;
		t[N] = t[N + 1] + (u32)(uv >> 32);
	}

	/* t < 2m here */
	if (t[N] || bn_cmp(t, m->m) >= 0)
		bn_sub(t, t, m->m);

	memcpy(r, t, N * sizeof(u32));
}

/* r = a^-1 mod m = a^(m-2), with a and r in Montgomery form */
static void mod_inv(u32 *r, const u32 *a, const struct p384_mod *m)
{
	u32 two[N] = { 2 };
	u32 e[N], acc[N];
	int i;

	bn_sub(e, m->m, two);
	memcpy(acc, m->one, sizeof(acc));
	for (i = N * 32 - 1; i >= 0; i--) {
		mont_mul(acc, acc, acc, m);
		if (bn_bit(e, i))
			mont_mul(acc, acc, a, m);
	}

	memcpy(r, acc, sizeof(acc));
}

static void mod_init(struct p384_mod *m, const u8 *modulus)
{
	u32 zero[N] = { 0 };
	u32 inv;
	int i;

	bn_from_bytes(m->m, modulus);

	/* Newton's iteration, each step doubles the correct low bits (3 to start) */
	inv = m->m[0];
	for (i = 0; i < 5; i++)
		inv *= 2 - m->m[0] * inv;
	m->m0inv = -inv;

	/* R mod m = 2^384 - m, since m > 2^383 */
	bn_sub(m->one, zero, m->m);

	/* R^2 mod m: double R mod m another 384 times */
	memcpy(m->rr, m->one, sizeof(m->rr));
	for (i = 0; i < N * 32; i++)
		mod_add(m->rr, m->rr, m->rr, m);
}

static void to_mont(u32 *r, const u32 *a, const struct p384_mod *m)
{
	mont_mul(r, a, m->rr, m);
}

static void from_mont(u32 *r, const u32 *a, const struct p384_mod *m)
{
	u32 one[N] = { 1 };

	mont_mul(r, a, one, m);
}

/* r = 2a, dbl-2001-b for a = -3 */
static void point_dbl(struct p384_point *r, const struct p384_point *a,
		      const struct p384_mod *p)
{
	u32 delta[N], gamma[N], beta[N], alpha[N], t1[N], t2[N];
	struct p384_point o;

	if (bn_is_zero(a->z)) {
		*r = *a;
		return;
	}

	mont_mul(delta, a->z, a->z, p);
	mont_mul(gamma, a->y, a->y, p);
	mont_mul(beta, a->x, gamma, p);

	/* alpha = 3 * (X1 - delta) * (X1 + delta) */
	mod_sub(t1, a->x, delta, p);
	mod_add(t2, a->x, delta, p);
	mont_mul(alpha, t1, t2, p);
	mod_add(t1, alpha, alpha, p);
	mod_add(alpha, t1, alpha, p);

	/* Z3 = (Y1 + Z1)^2 - gamma - delta */
	mod_add(t1, a->y, a->z, p);
	mont_mul(t1, t1, t1, p);
	mod_sub(t1, t1, gamma, p);
	mod_sub(o.z, t1, delta, p);

	/* X3 = alpha^2 - 8 * beta */
	mod_add(t2, beta, beta, p);
	mod_add(t2, t2, t2, p);
	mont_mul(o.x, alpha, alpha, p);
	mod_sub(o.x, o.x, t2, p);
	mod_sub(o.x, o.x, t2, p);

	/* Y3 = alpha * (4 * beta - X3) - 8 * gamma^2 */
	mod_sub(t2, t2, o.x, p);
	mont_mul(t2, alpha, t2, p);
	mont_mul(t1, gamma, gamma, p);
	mod_add(t1, t1, t1, p);
	mod_add(t1, t1, t1, p);
	mod_add(t1, t1, t1, p);
	mod_sub(o.y, t2, t1, p);

	*r = o;
}

/* r = a + b, add-1998-cmo-2 */
static void point_add(struct p384_point *r, const struct p384_point *a,
		      const struct p384_point *b, const struct p384_mod *p)
{
	u32 z1z1[N], z2z2[N], u1[N], u2[N], s1[N], s2[N], h[N], rr[N];
	u32 hh[N], hhh[N], v[N], t[N];
	struct p384_point o;

	if (bn_is_zero(a->z)) {
		*r = *b;
		return;
	}
	if (bn_is_zero(b->z)) {
		*r = *a;
		return;
	}

	mont_mul(z1z1, a->z, a->z, p);
	mont_mul(z2z2, b->z, b->z, p);
	mont_mul(u1, a->x, z2z2, p);
	mont_mul(u2, b->x, z1z1, p);
	mont_mul(s1, a->y, b->z, p);
	mont_mul(s1, s1, z2z2, p);
	mont_mul(s2, b->y, a->z, p);
	mont_mul(s2, s2, z1z1, p);
	mod_sub(h, u2, u1, p);
	mod_sub(rr, s2, s1, p);

	if (bn_is_zero(h)) {
		if (bn_is_zero(rr))
			point_dbl(r, a, p);
		else
			memset(r, 0, sizeof(*r));	/* a == -b */
		return;
	}

	mont_mul(hh, h, h, p);
	mont_mul(hhh, h, hh, p);
	mont_mul(v, u1, hh, p);

	/* X3 = R^2 - H^3 - 2 * U1 * H^2 */
	mont_mul(o.x, rr, rr, p);
	mod_sub(o.x, o.x, hhh, p);
	mod_sub(o.x, o.x, v, p);
	mod_sub(o.x, o.x, v, p);

	/* Y3 = R * (U1 * H^2 - X3) - S1 * H^3 */
	mod_sub(t, v, o.x, p);
	mont_mul(t, rr, t, p);
	mont_mul(o.y, s1, hhh, p);
	mod_sub(o.y, t, o.y, p);

	/* Z3 = Z1 * Z2 * H */
	mont_mul(o.z, a->z, b->z, p);
	mont_mul(o.z, o.z, h, p);

	*r = o;
}

int ecdsa_p384_verify(const u8 *qx, const u8 *qy, const u8 *hash,
		      const u8 *r_be, const u8 *s_be)
{
	struct p384_mod p, n;
	struct p384_point g, q, gq, acc;
	u32 r[N], s[N], e[N], w[N], u1[N], u2[N], t1[N], t2[N];
	int i;

	mod_init(&p, p384_p);
	mod_init(&n, p384_n);

	/* 1 <= r, s <= n - 1 */
	bn_from_bytes(r, r_be);
	bn_from_bytes(s, s_be);
	if (bn_is_zero(r) || bn_cmp(r, n.m) >= 0 ||
	    bn_is_zero(s) || bn_cmp(s, n.m) >= 0)
		return -EBADMSG;

	/* Q must be a point on the curve: y^2 = x^3 - 3x + b */
	bn_from_bytes(t1, qx);
	bn_from_bytes(t2, qy);
	if (bn_cmp(t1, p.m) >= 0 || bn_cmp(t2, p.m) >= 0)
		return -EINVAL;
	to_mont(q.x, t1, &p);
	to_mont(q.y, t2, &p);
	memcpy(q.z, p.one, sizeof(q.z));

	mont_mul(t1, q.x, q.x, &p);
	mont_mul(t1, t1, q.x, &p);
	for (i = 0; i < 3; i++)
		mod_sub(t1, t1, q.x, &p);
	bn_from_bytes(t2, p384_b);
	to_mont(t2, t2, &p);
	mod_add(t1, t1, t2, &p);
	mont_mul(t2, q.y, q.y, &p);
	if (bn_cmp(t1, t2))
		return -EINVAL;

	bn_from_bytes(t1, p384_gx);
	to_mont(g.x, t1, &p);
	bn_from_bytes(t1, p384_gy);
	to_mont(g.y, t1, &p);
	memcpy(g.z, p.one, sizeof(g.z));

	/* e = H mod n; SHA-384 is exactly 384 bits, so no truncation */
	bn_from_bytes(e, hash);
	if (bn_cmp(e, n.m) >= 0)
		bn_sub(e, e, n.m);

	/* w = s^-1 (Montgomery form), u1 = e * w, u2 = r * w (plain) */
	to_mont(t1, s, &n);
	mod_inv(w, t1, &n);
	mont_mul(u1, e, w, &n);
	mont_mul(u2, r, w, &n);

	/* acc = u1 * G + u2 * Q, both scalars at once (Shamir's trick) */
	point_add(&gq, &g, &q, &p);
	memset(&acc, 0, sizeof(acc));
	for (i = N * 32 - 1; i >= 0; i--) {
		bool b1 = bn_bit(u1, i), b2 = bn_bit(u2, i);

		point_dbl(&acc, &acc, &p);
		if (b1 && b2)
			point_add(&acc, &acc, &gq, &p);
		else if (b1)
			point_add(&acc, &acc, &g, &p);
		else if (b2)
			point_add(&acc, &acc, &q, &p);
	}

	if (bn_is_zero(acc.z))
		return -EBADMSG;

	/* x = X / Z^2, then compare x mod n with r */
	mod_inv(t1, acc.z, &p);
	mont_mul(t1, t1, t1, &p);
	mont_mul(t1, acc.x, t1, &p);
	from_mont(t2, t1, &p);
	if (bn_cmp(t2, n.m) >= 0)
		bn_sub(t2, t2, n.m);

	return bn_cmp(t2, r) ? -EBADMSG : 0;
}
