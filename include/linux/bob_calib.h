/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BOB_CALIB_H
#define _LINUX_BOB_CALIB_H

#include <linux/types.h>

struct device;

enum bob_calib_source {
	BOB_CALIB_SOURCE_NONE = 0,
	BOB_CALIB_SOURCE_NVMEM,
	BOB_CALIB_SOURCE_FIRMWARE,
	BOB_CALIB_SOURCE_DEFAULT,
};

/**
 * struct bob_calib_request - parameters for unified BoB calibration loading
 * @nvmem_cell: optional NVMEM cell name (default "calibration")
 * @fw_prop: optional DT string property for firmware name (default "firmware-name")
 * @default_fw_name: fallback firmware filename if @fw_prop is not present
 * @min_size: minimum accepted image size in bytes
 * @max_size: maximum accepted image size in bytes
 * @validate: optional chip-specific validator; return 0 to accept
 * @ctx: opaque pointer passed to @validate
 */
struct bob_calib_request {
	const char *nvmem_cell;
	const char *fw_prop;
	const char *default_fw_name;
	size_t min_size;
	size_t max_size;
	int (*validate)(const u8 *data, size_t len, enum bob_calib_source src,
			void *ctx);
	void *ctx;
};

struct bob_calib_image {
	u8 *data;
	size_t size;
	enum bob_calib_source source;
};

int bob_calib_load(struct device *dev, const struct bob_calib_request *req,
		   struct bob_calib_image *img);
void bob_calib_free(struct bob_calib_image *img);
const char *bob_calib_source_name(enum bob_calib_source source);

#endif /* _LINUX_BOB_CALIB_H */
