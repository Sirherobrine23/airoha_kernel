// SPDX-License-Identifier: GPL-2.0
/*
 * Authors:
 *	Andrey Zolotarev <andrey.zolotarev@keenetic.com> - the main driver logic
 *	Aleksei Sviridkin <f@lex.la> - adaptation to the mainline Linux kernel
 *	Hieu Duong <hieusmd@gmail.com> - add support for every other than HYF1GUDACAE
 *
 * Based on:
 *	https://github.com/keenetic/kernel-49/commit/bacade569fb12bc0ad31ba09bca9b890118fbca7
 */

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/mtd/spinand.h>

#define SPINAND_MFR_HEYANGTEK			0xc9

#define HEYANGTEK_STATUS_ECC_LIMIT_BITFLIPS	(3 << 4)

static SPINAND_OP_VARIANTS(read_cache_variants,
		SPINAND_PAGE_READ_FROM_CACHE_1S_4S_4S_OP(0, 1, NULL, 0, 0),
		SPINAND_PAGE_READ_FROM_CACHE_1S_1S_4S_OP(0, 1, NULL, 0, 0),
		SPINAND_PAGE_READ_FROM_CACHE_1S_2S_2S_OP(0, 1, NULL, 0, 0),
		SPINAND_PAGE_READ_FROM_CACHE_1S_1S_2S_OP(0, 1, NULL, 0, 0),
		SPINAND_PAGE_READ_FROM_CACHE_FAST_1S_1S_1S_OP(0, 1, NULL, 0, 0),
		SPINAND_PAGE_READ_FROM_CACHE_1S_1S_1S_OP(0, 1, NULL, 0, 0));

static SPINAND_OP_VARIANTS(write_cache_variants,
		SPINAND_PROG_LOAD_1S_1S_4S_OP(true, 0, NULL, 0),
		SPINAND_PROG_LOAD_1S_1S_1S_OP(true, 0, NULL, 0));

static SPINAND_OP_VARIANTS(update_cache_variants,
		SPINAND_PROG_LOAD_1S_1S_4S_OP(false, 0, NULL, 0),
		SPINAND_PROG_LOAD_1S_1S_1S_OP(false, 0, NULL, 0));

/*
 * HYF1GQ4UDACAE, HYF2GQ4UDACAE, HYF1GQ4IDACAE and HYFQ512NAC are
 * GD5F1GQ4-compatible dies, so the OOB layout is taken from gd5fxgq4xa:
 * the on-die ECC parity occupies bytes 8..15 of each 16-byte section,
 * the bad block marker sits in byte 0 and the remaining bytes are
 * exposed as free.
 */
static int hyf1gq4_ooblayout_ecc(struct mtd_info *mtd, int section,
				 struct mtd_oob_region *region)
{
	if (section > 3)
		return -ERANGE;

	region->offset = (16 * section) + 8;
	region->length = 8;

	return 0;
}

static int hyf1gq4_ooblayout_free(struct mtd_info *mtd, int section,
				  struct mtd_oob_region *region)
{
	if (section > 3)
		return -ERANGE;

	if (section) {
		region->offset = 16 * section;
		region->length = 8;
	} else {
		/* section 0 has one byte reserved for the bad block marker */
		region->offset = 1;
		region->length = 7;
	}

	return 0;
}

static const struct mtd_ooblayout_ops hyf1gq4_ooblayout = {
	.ecc = hyf1gq4_ooblayout_ecc,
	.free = hyf1gq4_ooblayout_free,
};

/*
 * HYF2GQ4UAACAE, HYF2GQ4UHCCAE, HYF2GQ4IAACAE and HYF8GQ4UACCAE use
 * 128 bytes of OOB, split into four 32-byte sections.  Each section
 * has 8 bytes of free/metadata space at the start followed by 24 bytes
 * of ECC parity.
 */
static int hyf2gq4_ooblayout_ecc(struct mtd_info *mtd, int section,
				 struct mtd_oob_region *region)
{
	if (section > 3)
		return -ERANGE;

	region->offset = (32 * section) + 8;
	region->length = 24;

	return 0;
}

static int hyf2gq4_ooblayout_free(struct mtd_info *mtd, int section,
				  struct mtd_oob_region *region)
{
	if (section > 3)
		return -ERANGE;

	region->offset = 32 * section;
	region->length = 8;

	return 0;
}

static const struct mtd_ooblayout_ops hyf2gq4_ooblayout = {
	.ecc = hyf2gq4_ooblayout_ecc,
	.free = hyf2gq4_ooblayout_free,
};

/*
 * HYF1GQ4UPACAE and HYF1GQ4UAACAE use 128 bytes of OOB with a single
 * 64-byte ECC parity region starting at offset 64 and 63 bytes of
 * free space at offset 1 (byte 0 holds the bad block marker).
 */
static int hyf1gq4upacae_ooblayout_ecc(struct mtd_info *mtd, int section,
				       struct mtd_oob_region *region)
{
	if (section)
		return -ERANGE;

	region->offset = 64;
	region->length = 64;

	return 0;
}

static int hyf1gq4upacae_ooblayout_free(struct mtd_info *mtd, int section,
					struct mtd_oob_region *region)
{
	if (section)
		return -ERANGE;

	region->offset = 1;
	region->length = 63;

	return 0;
}

static const struct mtd_ooblayout_ops hyf1gq4upacae_ooblayout = {
	.ecc = hyf1gq4upacae_ooblayout_ecc,
	.free = hyf1gq4upacae_ooblayout_free,
};

/*
 * HYF4GQ4UAACBE: 4 KB page, 256-byte spare area. The die uses eight
 * 512-byte ECC steps, each owning one 32-byte group of the spare area:
 * bytes 0..7 are exposed as free and bytes 8..31 hold the on-die parity
 * (24 bytes, i.e. 14 bit / 512 B). 8 x 32 = 256 bytes, of which 192 are
 * parity.
 */
static int hyf4gq4_ooblayout_ecc(struct mtd_info *mtd, int section,
				 struct mtd_oob_region *region)
{
	if (section > 7)
		return -ERANGE;

	region->offset = (32 * section) + 8;
	region->length = 24;

	return 0;
}

static int hyf4gq4_ooblayout_free(struct mtd_info *mtd, int section,
				  struct mtd_oob_region *region)
{
	if (section > 7)
		return -ERANGE;

	if (section) {
		region->offset = 32 * section;
		region->length = 8;
	} else {
		/* section 0 has two bytes reserved for the bad block marker */
		region->offset = 2;
		region->length = 6;
	}

	return 0;
}

static const struct mtd_ooblayout_ops hyf4gq4_ooblayout = {
	.ecc = hyf4gq4_ooblayout_ecc,
	.free = hyf4gq4_ooblayout_free,
};

static int hyf1gq4_ecc_get_status(struct spinand_device *spinand, u8 status)
{
	struct nand_device *nand = spinand_to_nand(spinand);
	u8 strength = nanddev_get_ecc_conf(nand)->strength;

	switch (status & STATUS_ECC_MASK) {
	case STATUS_ECC_NO_BITFLIPS:
		return 0;

	case STATUS_ECC_UNCOR_ERROR:
		return -EBADMSG;

	case STATUS_ECC_HAS_BITFLIPS:
		/*
		 * The die exposes only a coarse 2-bit ECC status and has no
		 * register for the exact bitflip count. This code means
		 * "corrected, below the refresh threshold", so report half of
		 * the ECC strength as a representative value, clamped to at
		 * least 1 so that devices with 1-bit ECC are handled
		 * correctly.
		 */
		return strength >= 2 ? strength / 2 : 1;

	case HEYANGTEK_STATUS_ECC_LIMIT_BITFLIPS:
		/*
		 * "Corrected, refresh recommended": report the full ECC
		 * strength so the upper layers relocate the data.
		 */
		return strength;

	default:
		break;
	}

	return -EINVAL;
}

static const struct spinand_info heyangtek_spinand_table[] = {
	SPINAND_INFO("HYF1GQ4UDACAE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0x21),
		     NAND_MEMORG(1, 2048, 64, 64, 1024, 20, 1, 1, 1),
		     NAND_ECCREQ(4, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf1gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF2GQ4UDACAE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0x22),
		     NAND_MEMORG(1, 2048, 64, 64, 2048, 40, 1, 1, 1),
		     NAND_ECCREQ(4, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf1gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF2GQ4UAACAE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0x52),
		     NAND_MEMORG(1, 2048, 128, 64, 2048, 40, 1, 1, 1),
		     NAND_ECCREQ(14, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf2gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF1GQ4UPACAE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0xA1),
		     NAND_MEMORG(1, 2048, 128, 64, 1024, 20, 1, 1, 1),
		     NAND_ECCREQ(14, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf2gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF1GQ4UAACAE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0x51),
		     NAND_MEMORG(1, 2048, 128, 64, 1024, 20, 1, 1, 1),
		     NAND_ECCREQ(14, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf2gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF2GQ4UHCCAE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0x5A),
		     NAND_MEMORG(1, 2048, 128, 64, 2048, 40, 1, 1, 1),
		     NAND_ECCREQ(14, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf2gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF4GQ4UAACBE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0xD4),
		     NAND_MEMORG(1, 4096, 256, 64, 2048, 40, 1, 1, 1),
		     NAND_ECCREQ(14, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf4gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF2GQ4IAACAE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0x82),
		     NAND_MEMORG(1, 2048, 128, 64, 2048, 20, 1, 1, 1),
		     NAND_ECCREQ(14, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf2gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF1GQ4IDACAE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0x81),
		     NAND_MEMORG(1, 2048, 64, 64, 1024, 10, 1, 1, 1),
		     NAND_ECCREQ(4, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf1gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF4GQ4IAACBE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_DUMMY, 0x86),
		     NAND_MEMORG(1, 4096, 256, 64, 2048, 40, 1, 1, 1),
		     NAND_ECCREQ(14, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf4gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYFQ512NAC",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0x2B),
		     NAND_MEMORG(1, 2048, 64, 64, 512, 10, 1, 1, 1),
		     NAND_ECCREQ(4, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf1gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
	SPINAND_INFO("HYF8GQ4UACCAE",
		     SPINAND_ID(SPINAND_READID_METHOD_OPCODE_ADDR, 0x58),
		     NAND_MEMORG(1, 2048, 128, 64, 8192, 40, 1, 1, 1),
		     NAND_ECCREQ(14, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     SPINAND_HAS_QE_BIT,
		     SPINAND_ECCINFO(&hyf2gq4_ooblayout,
				     hyf1gq4_ecc_get_status)),
};

static const struct spinand_manufacturer_ops heyangtek_spinand_manuf_ops = {
};

const struct spinand_manufacturer heyangtek_spinand_manufacturer = {
	.id = SPINAND_MFR_HEYANGTEK,
	.name = "HeYangTek",
	.chips = heyangtek_spinand_table,
	.nchips = ARRAY_SIZE(heyangtek_spinand_table),
	.ops = &heyangtek_spinand_manuf_ops,
};