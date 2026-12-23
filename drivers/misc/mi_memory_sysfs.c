// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi memory information nodes:
 *   /sys/class/mi_memory/mi_memory_device/ufshcd0/
 *   /sys/class/mi_memory/mi_memory_device/ddr/
 *
 * Node names, layout and output formats follow the stock elish kernel
 * (MI_MEMORY_SYSFS) and Xiaomi's published mi-memory driver, because the
 * vendor tools (ffu, mec, MI_IC, MI_RIC, dumpstate) parse them.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mi_memory.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <asm/unaligned.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_host.h>
#include "../scsi/ufs/ufshcd.h"

#define SMEM_ID_DDR_INFO	0x88
#define UFS_ERR_REASONS		10
#define UFS_ERR_REASON_LEN	32

struct desc_field {
	const char *name;
	u8 offset;
	u8 width;
};

static struct scsi_device *ufs_sdev;
static DEFINE_SPINLOCK(ufs_err_lock);
static u64 ufs_err_count;
static char ufs_err_reason[UFS_ERR_REASONS][UFS_ERR_REASON_LEN];

void mi_memory_set_ufs_sdev(struct scsi_device *sdev)
{
	if (sdev->lun == 0)
		cmpxchg(&ufs_sdev, NULL, sdev);
}

void mi_memory_clear_ufs_sdev(struct scsi_device *sdev)
{
	cmpxchg(&ufs_sdev, sdev, NULL);
}

/* Called from the UFS error paths, possibly in irq context with host_lock. */
void mi_memory_ufs_error(const char *reason)
{
	unsigned long flags;

	spin_lock_irqsave(&ufs_err_lock, flags);
	ufs_err_count++;
	memmove(ufs_err_reason[1], ufs_err_reason[0],
		sizeof(ufs_err_reason) - UFS_ERR_REASON_LEN);
	strlcpy(ufs_err_reason[0], reason, UFS_ERR_REASON_LEN);
	spin_unlock_irqrestore(&ufs_err_lock, flags);
}

static struct scsi_device *ufs_get_sdev(void)
{
	struct scsi_device *sdev = READ_ONCE(ufs_sdev);

	if (!sdev || scsi_device_get(sdev))
		return NULL;
	return sdev;
}

static ssize_t dump_desc(enum desc_idn idn, const struct desc_field *fields,
			 int nr, const char *err_msg, char *buf)
{
	struct scsi_device *sdev = ufs_get_sdev();
	struct ufs_hba *hba;
	u8 desc[QUERY_DESC_MAX_SIZE] = { 0 };
	ssize_t n = 0;
	int size = 0;
	int i, err;

	if (!sdev)
		return -ENODEV;
	hba = shost_priv(sdev->host);

	for (i = 0; i < nr; i++)
		size = max(size, fields[i].offset + fields[i].width);

	pm_runtime_get_sync(hba->dev);
	err = ufshcd_read_desc_param(hba, idn, 0, 0, desc, size);
	pm_runtime_put_sync(hba->dev);
	scsi_device_put(sdev);
	if (err)
		return scnprintf(buf, PAGE_SIZE, "%s\n", err_msg);

	for (i = 0; i < nr; i++) {
		const u8 *p = desc + fields[i].offset;
		u32 val;

		switch (fields[i].width) {
		case 2:
			val = get_unaligned_be16(p);
			break;
		case 4:
			val = get_unaligned_be32(p);
			break;
		default:
			val = *p;
			break;
		}
		n += scnprintf(buf + n, PAGE_SIZE - n,
			"Device Descriptor[Byte offset 0x%x]: %s = 0x%x\n",
			fields[i].offset, fields[i].name, val);
	}
	return n;
}

static ssize_t dump_health_desc_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	static const struct desc_field fields[] = {
		{ "bLength",			0x00, 1 },
		{ "bDescriptorType",		0x01, 1 },
		{ "bPreEOLInfo",		0x02, 1 },
		{ "bDeviceLifeTimeEstA",	0x03, 1 },
		{ "bDeviceLifeTimeEstB",	0x04, 1 },
	};

	return dump_desc(QUERY_DESC_IDN_HEALTH, fields, ARRAY_SIZE(fields),
			 "get health info fail", buf);
}
static DEVICE_ATTR_RO(dump_health_desc);

static ssize_t dump_device_desc_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	static const struct desc_field fields[] = {
		{ "bLength",			0x00, 1 },
		{ "bDescriptorType",		0x01, 1 },
		{ "bDevice",			0x02, 1 },
		{ "bDeviceClass",		0x03, 1 },
		{ "bDeviceSubClass",		0x04, 1 },
		{ "bProtocol",			0x05, 1 },
		{ "bNumberLU",			0x06, 1 },
		{ "bNumberWLU",			0x07, 1 },
		{ "bBootEnable",		0x08, 1 },
		{ "bDescrAccessEn",		0x09, 1 },
		{ "bInitPowerMode",		0x0a, 1 },
		{ "bHighPriorityLUN",		0x0b, 1 },
		{ "bSecureRemovalType",		0x0c, 1 },
		{ "bSecurityLU",		0x0d, 1 },
		{ "Reserved",			0x0e, 1 },
		{ "bInitActiveICCLevel",	0x0f, 1 },
		{ "wSpecVersion",		0x10, 2 },
		{ "wManufactureDate",		0x12, 2 },
		{ "iManufactureName",		0x14, 1 },
		{ "iProductName",		0x15, 1 },
		{ "iSerialNumber",		0x16, 1 },
		{ "iOemID",			0x17, 1 },
		{ "wManufactureID",		0x18, 2 },
		{ "bUD0BaseOffset",		0x1a, 1 },
		{ "bUDConfigPLength",		0x1b, 1 },
		{ "bDeviceRTTCap",		0x1c, 1 },
		{ "wPeriodicRTCUpdate",		0x1d, 2 },
		{ "bUFSFeaturesSupport",	0x1f, 1 },
		{ "bFFUTimeout",		0x20, 1 },
		{ "bQueueDepth",		0x21, 1 },
		{ "wDeviceVersion",		0x22, 2 },
		{ "bNumSecureWpArea",		0x24, 1 },
		{ "dPSAMaxDataSize",		0x25, 4 },
		{ "bPSAStateTimeout",		0x29, 1 },
		{ "iProductRevisionLevel",	0x2a, 1 },
	};

	return dump_desc(QUERY_DESC_IDN_DEVICE, fields, ARRAY_SIZE(fields),
			 "get desc info fail", buf);
}
static DEVICE_ATTR_RO(dump_device_desc);

static ssize_t dump_string_desc_serial_show(struct device *dev,
					    struct device_attribute *attr,
					    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "serial:%s\n", ufs_get_serial());
}
static DEVICE_ATTR_RO(dump_string_desc_serial);

static ssize_t show_hba_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct scsi_device *sdev = ufs_get_sdev();
	struct ufs_hba *hba;
	ssize_t n = 0;

	if (!sdev)
		return -ENODEV;
	hba = shost_priv(sdev->host);

#define P(fmt, ...) \
	(n += scnprintf(buf + n, PAGE_SIZE - n, fmt "\n", ##__VA_ARGS__))
	P("hba->outstanding_tasks = 0x%x", (u32)hba->outstanding_tasks);
	P("hba->outstanding_reqs = 0x%x", (u32)hba->outstanding_reqs);
	P("hba->capabilities = 0x%x", hba->capabilities);
	P("hba->nutrs = %d", hba->nutrs);
	P("hba->nutmrs = %d", hba->nutmrs);
	P("hba->ufs_version = 0x%x", hba->ufs_version);
	P("hba->irq = 0x%x", hba->irq);
	P("hba->auto_bkops_enabled = %d", hba->auto_bkops_enabled);
	P("hba->ufshcd_state = 0x%x", hba->ufshcd_state);
	P("hba->clk_gating.state = 0x%x", hba->clk_gating.state);
	P("hba->eh_flags = 0x%x", hba->eh_flags);
	P("hba->intr_mask = 0x%x", hba->intr_mask);
	P("hba->ee_ctrl_mask = 0x%x", hba->ee_ctrl_mask);
	P("hba->errors = 0x%x", hba->errors);
	P("hba->uic_error = 0x%x", hba->uic_error);
	P("hba->saved_err = 0x%x", hba->saved_err);
	P("hba->saved_uic_err = 0x%x", hba->saved_uic_err);
	P("power_mode_change_cnt = %d", hba->ufs_stats.power_mode_change_cnt);
	P("hibern8_exit_cnt = %d", hba->ufs_stats.hibern8_exit_cnt);
	P("pa_err_cnt_total = %d", hba->ufs_stats.pa_err_cnt_total);
	P("pa_lane_0_err_cnt = %d",
	  hba->ufs_stats.pa_err_cnt[UFS_EC_PA_LANE_0]);
	P("pa_lane_1_err_cnt = %d",
	  hba->ufs_stats.pa_err_cnt[UFS_EC_PA_LANE_1]);
	P("pa_line_reset_err_cnt = %d",
	  hba->ufs_stats.pa_err_cnt[UFS_EC_PA_LINE_RESET]);
	P("dl_err_cnt_total = %d", hba->ufs_stats.dl_err_cnt_total);
	P("dl_nac_received_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_NAC_RECEIVED]);
	P("dl_tcx_replay_timer_expired_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_TCx_REPLAY_TIMER_EXPIRED]);
	P("dl_afcx_request_timer_expired_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_AFCx_REQUEST_TIMER_EXPIRED]);
	P("dl_fcx_protection_timer_expired_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_FCx_PROTECT_TIMER_EXPIRED]);
	P("dl_crc_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_CRC_ERROR]);
	P("dll_rx_buffer_overflow_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_RX_BUFFER_OVERFLOW]);
	P("dl_max_frame_length_exceeded_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_MAX_FRAME_LENGTH_EXCEEDED]);
	P("dl_wrong_sequence_number_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_WRONG_SEQUENCE_NUMBER]);
	P("dl_afc_frame_syntax_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_AFC_FRAME_SYNTAX_ERROR]);
	P("dl_nac_frame_syntax_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_NAC_FRAME_SYNTAX_ERROR]);
	P("dl_eof_syntax_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_EOF_SYNTAX_ERROR]);
	P("dl_frame_syntax_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_FRAME_SYNTAX_ERROR]);
	P("dl_bad_ctrl_symbol_type_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_BAD_CTRL_SYMBOL_TYPE]);
	P("dl_pa_init_err_cnt = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_PA_INIT_ERROR]);
	P("dl_pa_error_ind_received = %d",
	  hba->ufs_stats.dl_err_cnt[UFS_EC_DL_PA_ERROR_IND_RECEIVED]);
	P("dme_err_cnt = %d", hba->ufs_stats.dme_err_cnt);
#undef P

	scsi_device_put(sdev);
	return n;
}
static DEVICE_ATTR_RO(show_hba);

/*
 * Same read-only query as /sys/block/sda/device/hr. Stock additionally enters
 * a vendor mode on Samsung/Hynix parts to append 0x4c bytes; that is left out.
 */
static ssize_t hr_show(struct device *dev, struct device_attribute *attr,
		       char *buf)
{
	struct scsi_device *sdev = ufs_get_sdev();
	ssize_t n;

	if (!sdev)
		return -ENODEV;
	n = scsi_sdev_hr_show(sdev, buf);
	scsi_device_put(sdev);
	return n;
}
static DEVICE_ATTR_RO(hr);

static ssize_t err_state_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%llu\n", READ_ONCE(ufs_err_count));
}
static DEVICE_ATTR_RO(err_state);

static ssize_t err_reason_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	unsigned long flags;
	ssize_t n = 0;
	int i;

	spin_lock_irqsave(&ufs_err_lock, flags);
	for (i = 0; i < UFS_ERR_REASONS && ufs_err_reason[i][0]; i++)
		n += scnprintf(buf + n, PAGE_SIZE - n, "%s\n",
			       ufs_err_reason[i]);
	spin_unlock_irqrestore(&ufs_err_lock, flags);
	return n;
}
static DEVICE_ATTR_RO(err_reason);

static struct attribute *ufshcd_attrs[] = {
	&dev_attr_dump_health_desc.attr,
	&dev_attr_dump_string_desc_serial.attr,
	&dev_attr_dump_device_desc.attr,
	&dev_attr_show_hba.attr,
	&dev_attr_hr.attr,
	&dev_attr_err_state.attr,
	&dev_attr_err_reason.attr,
	NULL,
};

static const struct attribute_group ufshcd_group = {
	.name = "ufshcd0",
	.attrs = ufshcd_attrs,
};

static int ddr_manufacturer_id(void)
{
	size_t size;
	u32 *info = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_ID_DDR_INFO, &size);

	if (IS_ERR(info))
		return PTR_ERR(info);
	return size < sizeof(*info) ? -EINVAL : (*info & 0xff);
}

static ssize_t ddr_size_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	static const u8 tiers[] = { 2, 3, 4, 6, 8, 10, 12, 16, 18 };
	unsigned long gib = DIV_ROUND_UP(totalram_pages,
					 1UL << (30 - PAGE_SHIFT));
	int i;

	for (i = 0; i < ARRAY_SIZE(tiers) - 1 && tiers[i] < gib; i++)
		;
	return scnprintf(buf, PAGE_SIZE, "%d\n", tiers[i]);
}
static DEVICE_ATTR_RO(ddr_size);

static ssize_t ddr_id_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	int id = ddr_manufacturer_id();

	return id < 0 ? id : scnprintf(buf, PAGE_SIZE, "0x%02x\n", id);
}
static DEVICE_ATTR_RO(ddr_id);

static ssize_t ddr_vendor_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	int id = ddr_manufacturer_id();
	const char *name = "UNKNOWN";

	if (id < 0)
		return id;
	switch (id) {
	case 0x01:
		name = "SAMSUNG";
		break;
	case 0x03:
		name = "ELPIDA";
		break;
	case 0x05:
		name = "NANYA";
		break;
	case 0x06:
		name = "HYNIX";
		break;
	case 0x0e:
		name = "INTEL";
		break;
	case 0xff:
		name = "MICRON";
		break;
	}
	return scnprintf(buf, PAGE_SIZE, "%s\n", name);
}
static DEVICE_ATTR_RO(ddr_vendor);

static struct attribute *ddr_attrs[] = {
	&dev_attr_ddr_size.attr,
	&dev_attr_ddr_id.attr,
	&dev_attr_ddr_vendor.attr,
	NULL,
};

static const struct attribute_group ddr_group = {
	.name = "ddr",
	.attrs = ddr_attrs,
};

static const struct attribute_group *mi_memory_groups[] = {
	&ufshcd_group,
	&ddr_group,
	NULL,
};

static int __init mi_memory_sysfs_init(void)
{
	struct class *cls;
	struct device *dev;

	cls = class_create(THIS_MODULE, "mi_memory");
	if (IS_ERR(cls))
		return PTR_ERR(cls);

	dev = device_create_with_groups(cls, NULL, MKDEV(0, 0), NULL,
					mi_memory_groups, "mi_memory_device");
	if (IS_ERR(dev)) {
		class_destroy(cls);
		return PTR_ERR(dev);
	}
	return 0;
}
subsys_initcall(mi_memory_sysfs_init);
