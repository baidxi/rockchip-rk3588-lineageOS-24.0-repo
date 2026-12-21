// SPDX-License-Identifier: GPL-2.0-only
/*
 * pmres: devices out of the runtime PM error state, for bring-up.
 *
 * A device whose runtime PM callback failed (an IOMMU that could not stop
 * paging while its master wrote into unmapped pages, and with it the
 * master: "runtime_status: error") answers every resume with -EINVAL until
 * a driver is bound again or the system sleeps.  This module takes named
 * devices and marks them suspended, what the PM core does when their
 * driver goes away; the caller has to make sure the hardware is in that
 * state (the reset of the block pulsed, nothing in flight).
 *
 *   insmod pmres.ko names=fdcb7f00.iommu,fdcb0000.isp
 */

#include <linux/device.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/string.h>

static char *names = "";
module_param(names, charp, 0);
MODULE_PARM_DESC(names, "comma separated device names");

static int __init pmres_init(void)
{
	char names_copy[256];
	char *name, *p;
	int done = 0;

	strscpy(names_copy, names);
	for (p = names_copy; (name = strsep(&p, ",")) != NULL;) {
		struct device *dev = bus_find_device_by_name(&platform_bus_type, NULL, name);

		if (!dev) {
			pr_info("pmres: no device %s\n", name);
			continue;
		}
		device_lock(dev);
		pm_runtime_set_suspended(dev);
		pr_info("pmres: %s marked suspended\n", name);
		device_unlock(dev);
		put_device(dev);
		done++;
	}
	pr_info("pmres: %d device(s) marked suspended\n", done);
	return 0;
}

static void __exit pmres_exit(void)
{
}

module_init(pmres_init);
module_exit(pmres_exit);

MODULE_DESCRIPTION("Devices out of the runtime PM error state, for bring-up");
MODULE_AUTHOR("The LineageOS Project");
MODULE_LICENSE("GPL");
