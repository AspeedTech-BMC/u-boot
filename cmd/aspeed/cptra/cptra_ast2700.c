// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright 2026 Aspeed Technology Inc.
 *
 * "cptra cert_chain_verify": U-Boot port of aspeed_app's
 * "aspeed_cptra <mbox> 25" (cert_chain_verify) for AST2700. It reads
 * Caliptra's DPE certificate chain (IDevID, LDevID, FMC alias, RT alias)
 * over the BootMCU IPC channel, then verifies in software that every
 * ASPEED Sub CA is issued by the ASPEED Root CA and that the chain is
 * issued by one of the Sub CAs.
 */

#include <common.h>
#include <command.h>
#include <display_options.h>
#include <malloc.h>
#include <mapmem.h>
#include <linux/errno.h>
#include <u-boot/cptra_ipc.h>
#include "cptra_ca_cert.h"
#include "cptra_cert.h"

#define DPE_COMMAND_MAGIC		0x44504543	/* "DPEC" */
#define DPE_RESPONSE_MAGIC		0x44504552	/* "DPER" */
#define DPE_GET_CERTIFICATE_CHAIN	0x10
#define DPE_PROFILE_P384_SHA384		4

#define CPTRA_CHAIN_MAX			0x2000
#define CPTRA_CHAIN_CERTS		4	/* IDevID, LDevID, FMC alias, RT alias */

/* Same colors as otp_upgrade */
#define CPTRA_RED			"\e[91m"
#define CPTRA_GREEN			"\e[32m"
#define CPTRA_RESET			"\e[0m"

struct dpe_cmd_hdr {
	u32 magic;
	u32 cmd;
	u32 profile;
};

struct dpe_rsp_hdr {
	u32 magic;
	u32 status;
	u32 profile;
};

struct dpe_get_cert_chain_in {
	struct dpe_cmd_hdr hdr;
	u32 offset;
	u32 size;
};

struct dpe_get_cert_chain_out {
	struct dpe_rsp_hdr hdr;
	u32 size;
	u8 cert_chain[2048];
};

/* CPTRA_IPCCMD_INVOKE_DPE_COMMAND request, as BootMCU reads it from the IPC buffer */
struct cptra_invoke_dpe_ia {
	u32 data_size;
	u8 data[512];
};

/* Its response, only as far as a GetCertificateChain response reaches */
struct cptra_invoke_dpe_cert_chain_oa {
	u32 chksum;
	u32 fips_status;
	u32 data_size;
	struct dpe_get_cert_chain_out out;
};

static int cptra_get_cert_chain(u8 *chain, size_t max, size_t *len)
{
	struct cptra_invoke_dpe_ia ia;
	struct cptra_invoke_dpe_cert_chain_oa oa;
	struct dpe_get_cert_chain_in *in = (struct dpe_get_cert_chain_in *)ia.data;
	struct dpe_get_cert_chain_out *out = &oa.out;
	void *ipc_in;
	u32 offset = 0;
	int ret;

	ipc_in = map_sysmem(IPC_CHANNEL_1_NS_CA35_IN_ADDR, sizeof(ia));

	for (;;) {
		memset(&ia, 0, sizeof(ia));
		in->hdr.magic = DPE_COMMAND_MAGIC;
		in->hdr.cmd = DPE_GET_CERTIFICATE_CHAIN;
		in->hdr.profile = DPE_PROFILE_P384_SHA384;
		in->offset = offset;
		in->size = sizeof(out->cert_chain);
		ia.data_size = sizeof(*in);
		memcpy(ipc_in, &ia, sizeof(ia));

		ret = cptra_ipc_trigger(CPTRA_IPCCMD_INVOKE_DPE_COMMAND);
		if (ret) {
			printf("INVOKE_DPE_COMMAND: IPC send failed\n");
			break;
		}

		memset(&oa, 0, sizeof(oa));
		ret = cptra_ipc_receive(CPTRA_IPC_RX_TYPE_EXTERNAL, &oa, sizeof(oa));
		if (ret) {
			printf("INVOKE_DPE_COMMAND failed: 0x%x\n", ret);
			break;
		}

		if (out->hdr.magic != DPE_RESPONSE_MAGIC || out->hdr.status) {
			printf("DPE GetCertificateChain failed, magic:0x%08x status:0x%08x profile:0x%08x\n",
			       out->hdr.magic, out->hdr.status, out->hdr.profile);
			ret = -EIO;
			break;
		}

		if (out->size > sizeof(out->cert_chain) || out->size > max - offset) {
			printf("DPE GetCertificateChain: chain exceeds %zu bytes\n", max);
			ret = -E2BIG;
			break;
		}

		printf("Successful offset=%u size=%u\n", offset, out->size);
		memcpy(chain + offset, out->cert_chain, out->size);
		offset += out->size;

		/* A short chunk is the last one */
		if (out->size < sizeof(out->cert_chain))
			break;
	}

	unmap_sysmem(ipc_in);
	*len = offset;

	return ret;
}

static int do_cptra_cert_chain_verify(struct cmd_tbl *cmdtp, int flag, int argc,
				      char *const argv[])
{
	struct cptra_cert_anchor root = {
		.name = "ASPEED Root CA",
		.der = aspeed_root_ca_cert_der,
		.len = sizeof(aspeed_root_ca_cert_der),
	};
	struct cptra_cert_anchor subs[ARRAY_SIZE(aspeed_sub_cas)];
	bool verbose = false;
	size_t len;
	u8 *chain;
	int i, ret;

	if (argc == 2 && !strcmp(argv[1], "-v"))
		verbose = true;
	else if (argc != 1)
		return CMD_RET_USAGE;

	for (i = 0; i < ARRAY_SIZE(aspeed_sub_cas); i++) {
		subs[i].name = aspeed_sub_cas[i].name;
		subs[i].der = aspeed_sub_cas[i].der;
		subs[i].len = aspeed_sub_cas[i].len;
	}

	chain = malloc(CPTRA_CHAIN_MAX);
	if (!chain)
		return CMD_RET_FAILURE;

	printf("\tTest GetCertificateChain...\n");
	ret = cptra_get_cert_chain(chain, CPTRA_CHAIN_MAX, &len);
	if (!ret) {
		if (verbose) {
			printf("certificate_chain:\n");
			print_buffer(0, chain, 1, len, 16);
		}

		ret = cptra_cert_verify_chain(chain, len, CPTRA_CHAIN_CERTS, &root,
					      subs, ARRAY_SIZE(subs));
	}

	free(chain);

	/*
	 * Make the verdict obvious at a glance: PASSED is green in a thin font,
	 * FAILED is red in a heavy block font between "!" rules. The plain
	 * last line is for logs where the colors are lost.
	 * The banners go through puts(): printf() truncates its output at
	 * CONFIG_SYS_PBSIZE bytes.
	 */
	if (!ret) {
		puts("\n" CPTRA_GREEN
		     "______________________________________________\n"
		     "___  __ \\__    |_  ___/_  ___/__  ____/__  __ \\\n"
		     "__  /_/ /_  /| |____ \\_____ \\__  __/  __  / / /\n"
		     "_  ____/_  ___ |___/ /____/ /_  /___  _  /_/ /\n"
		     "/_/     /_/  |_/____/ /____/ /_____/  /_____/\n"
		     "\n"
		     "cptra cert_chain_verify: PASSED\n" CPTRA_RESET);
	} else {
		puts("\n" CPTRA_RED
		     "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n"
		     "#######    ###    ####  ##       #######  ######\n"
		     "##        ## ##    ##   ##       ##       ##   ##\n"
		     "#####    ##   ##   ##   ##       #####    ##   ##\n"
		     "##       #######   ##   ##       ##       ##   ##\n"
		     "##       ##   ##  ####  #######  #######  ######\n"
		     "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n"
		     "\n");
		printf("cptra cert_chain_verify: FAILED (%d)\n" CPTRA_RESET, ret);
	}

	return ret ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
}

static struct cmd_tbl cmd_cptra_sub[] = {
	U_BOOT_CMD_MKENT(cert_chain_verify, 2, 0, do_cptra_cert_chain_verify, "", ""),
};

static int do_cptra(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	struct cmd_tbl *cp;

	if (argc < 2)
		return CMD_RET_USAGE;

	cp = find_cmd_tbl(argv[1], cmd_cptra_sub, ARRAY_SIZE(cmd_cptra_sub));
	if (!cp || argc - 1 > cp->maxargs)
		return CMD_RET_USAGE;

	return cp->cmd(cmdtp, flag, argc - 1, argv + 1);
}

U_BOOT_CMD(cptra, 3, 0, do_cptra,
	   "Caliptra utilities over the BootMCU IPC channel",
	   "cert_chain_verify [-v]\n"
	   "    - get Caliptra's certificate chain (IDevID, LDevID, FMC alias, RT alias)\n"
	   "      and verify it against the ASPEED Root CA and Sub CAs\n"
	   "      -v: also dump the chain\n");
