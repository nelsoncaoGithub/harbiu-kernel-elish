/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MI_MEMORY_H
#define _MI_MEMORY_H

struct scsi_device;

#ifdef CONFIG_MI_MEMORY_SYSFS
void mi_memory_set_ufs_sdev(struct scsi_device *sdev);
void mi_memory_clear_ufs_sdev(struct scsi_device *sdev);
void mi_memory_ufs_error(const char *reason);
#else
static inline void mi_memory_set_ufs_sdev(struct scsi_device *sdev) { }
static inline void mi_memory_clear_ufs_sdev(struct scsi_device *sdev) { }
static inline void mi_memory_ufs_error(const char *reason) { }
#endif

#endif
