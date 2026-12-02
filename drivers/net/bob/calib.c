// SPDX-License-Identifier: GPL-2.0-only
/* Unified NVMEM + firmware calibration loader for BOSA-on-Board drivers. */

#include <linux/bob_calib.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/property.h>
#include <linux/slab.h>

const char *bob_calib_source_name(enum bob_calib_source source)
{
	switch (source) {
	case BOB_CALIB_SOURCE_NVMEM:
		return "nvmem";
	case BOB_CALIB_SOURCE_FIRMWARE:
		return "firmware";
	case BOB_CALIB_SOURCE_DEFAULT:
		return "default";
	case BOB_CALIB_SOURCE_NONE:
	default:
		return "none";
	}
}
EXPORT_SYMBOL_GPL(bob_calib_source_name);

static int bob_calib_check(const struct bob_calib_request *req,
			   const u8 *data, size_t len,
			   enum bob_calib_source src)
{
	if (req->min_size && len < req->min_size)
		return -EINVAL;
	if (req->max_size && len > req->max_size)
		return -EINVAL;
	if (req->validate)
		return req->validate(data, len, src, req->ctx);
	return 0;
}

static int bob_calib_try_nvmem(struct device *dev,
			       const struct bob_calib_request *req,
			       struct bob_calib_image *img)
{
	const char *cell_name = req->nvmem_cell ?: "calibration";
	struct nvmem_cell *cell;
	void *buf;
	size_t len;
	int ret;

	cell = nvmem_cell_get(dev, cell_name);
	if (IS_ERR(cell))
		return PTR_ERR(cell);

	buf = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	ret = bob_calib_check(req, buf, len, BOB_CALIB_SOURCE_NVMEM);
	if (ret) {
		kfree(buf);
		return ret;
	}

	img->data = buf;
	img->size = len;
	img->source = BOB_CALIB_SOURCE_NVMEM;
	return 0;
}

static int bob_calib_try_firmware(struct device *dev,
				  const struct bob_calib_request *req,
				  struct bob_calib_image *img)
{
	const char *fw_prop = req->fw_prop ?: "firmware-name";
	const char *fw_name = req->default_fw_name;
	const struct firmware *fw;
	u8 *copy;
	int ret;

	device_property_read_string(dev, fw_prop, &fw_name);
	if (!fw_name || !*fw_name)
		return -ENOENT;

	ret = firmware_request_nowarn(&fw, fw_name, dev);
	if (ret)
		return ret;

	ret = bob_calib_check(req, fw->data, fw->size,
			      BOB_CALIB_SOURCE_FIRMWARE);
	if (ret) {
		release_firmware(fw);
		return ret;
	}

	copy = kmemdup(fw->data, fw->size, GFP_KERNEL);
	release_firmware(fw);
	if (!copy)
		return -ENOMEM;

	img->data = copy;
	img->size = fw->size;
	img->source = BOB_CALIB_SOURCE_FIRMWARE;
	return 0;
}

int bob_calib_load(struct device *dev, const struct bob_calib_request *req,
		   struct bob_calib_image *img)
{
	int ret;

	if (!dev || !req || !img)
		return -EINVAL;

	memset(img, 0, sizeof(*img));

	ret = bob_calib_try_nvmem(dev, req, img);
	if (!ret || ret == -EPROBE_DEFER)
		return ret;

	ret = bob_calib_try_firmware(dev, req, img);
	if (!ret)
		return 0;

	return ret;
}
EXPORT_SYMBOL_GPL(bob_calib_load);

void bob_calib_free(struct bob_calib_image *img)
{
	if (!img)
		return;
	kfree(img->data);
	img->data = NULL;
	img->size = 0;
	img->source = BOB_CALIB_SOURCE_NONE;
}
EXPORT_SYMBOL_GPL(bob_calib_free);

MODULE_DESCRIPTION("Unified calibration loader for BOSA-on-Board drivers");
MODULE_LICENSE("GPL");
