// SPDX-License-Identifier: GPL-2.0-only
/*
 * regpeek: SoC registers from the shell, for bring-up.
 *
 * A debugfs file that reads or writes 32 bit words of the SoC's register
 * space.  Build it against the kernel the board runs and load it as a
 * module while debugging (see build.sh); it is not part of any image.
 *
 *   echo "r 0xfdcb0400 4" > /sys/kernel/debug/regpeek/reg
 *   cat /sys/kernel/debug/regpeek/reg            # four words from 0xfdcb0400
 *   echo "w 0xfdcb0400 0x205" > /sys/kernel/debug/regpeek/reg
 *   echo "r! 0xfd58c318 1" > /sys/kernel/debug/regpeek/reg    # an address no
 *                                                         # platform device owns
 *
 * Reading a block whose power domain is off is a synchronous external
 * abort, and with panic_on_oops that is a panic and a memory dump on the
 * user's board.  It happened on 2026-12-20: a script went on reading ISP
 * registers after the stream that kept the domain on had ended, and the
 * board sat in the crash dump until it was power-cycled.  So the platform
 * device whose memory resource holds the address is resumed for the access
 * (the runtime PM of its driver: clock and power domain on) and let go
 * after it; an address that no bound platform device owns is refused
 * unless the command carries a '!'.
 */

#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include <linux/uaccess.h>

static struct dentry *dir;
static DEFINE_MUTEX(lock);
static resource_size_t read_addr;
static unsigned int read_count;
static bool read_force;

static int match_addr(struct device *dev, const void *data)
{
	const struct platform_device *pdev = to_platform_device(dev);
	resource_size_t addr = *(const resource_size_t *)data;
	unsigned int i;

	if (!dev->driver)
		return 0;
	for (i = 0; i < pdev->num_resources; i++) {
		const struct resource *r = &pdev->resource[i];

		if (resource_type(r) == IORESOURCE_MEM && r->start <= addr && addr <= r->end)
			return 1;
	}
	return 0;
}

/* Power the owner of the address for an access: the device, with a
 * reference held for power_off().  -ENXIO: no bound platform device owns
 * the address.  -EACCES: one does, but its driver has no runtime PM, so
 * whether the block is powered is not known here. */
static struct device *power_on(resource_size_t addr)
{
	struct device *dev = bus_find_device(&platform_bus_type, NULL, &addr, match_addr);
	int ret;

	if (!dev)
		return ERR_PTR(-ENXIO);
	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		put_device(dev);
		return ERR_PTR(ret == -EACCES ? -EACCES : -EIO);
	}
	return dev;
}

static void power_off(struct device *dev)
{
	if (!dev)
		return;
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
	put_device(dev);
}

/* Why an access without an owner's power was refused. */
static void refused(resource_size_t addr, int err, const char *hint)
{
	pr_info("regpeek: 0x%llx %s (%s)\n", (unsigned long long)addr,
		err == -ENXIO ? "belongs to no bound platform device" :
		err == -EACCES ? "belongs to a device whose driver has no runtime PM" :
		"could not be resumed",
		hint);
}

static ssize_t reg_write(struct file *file, const char __user *buf, size_t len,
			 loff_t *ppos)
{
	char text[80], *p, cmd;
	const char *bang;
	unsigned long long addr, arg;
	void __iomem *base;
	struct device *dev;
	int ret;

	if (len >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, len))
		return -EFAULT;
	text[len] = '\0';
	/* "r!"/"w!" before the address: the address may be nobody's. */
	p = skip_spaces(text);
	cmd = *p++;
	bang = *p == '!' ? p++ : NULL;
	if (sscanf(p, "%llx %llx", &addr, &arg) != 2)
		return -EINVAL;

	mutex_lock(&lock);
	switch (cmd) {
	case 'r':
		read_addr = addr;
		read_count = arg;
		read_force = !!bang;
		ret = len;
		break;
	case 'w':
		dev = power_on(addr);
		if (IS_ERR(dev)) {
			if (!bang) {
				refused(addr, PTR_ERR(dev), "w! goes ahead");
				ret = -EACCES;
				break;
			}
			dev = NULL;
		}
		base = ioremap(addr & ~0xffUL, 0x100);
		if (!base) {
			power_off(dev);
			ret = -ENOMEM;
			break;
		}
		writel(arg, base + (addr & 0xff));
		readl(base + (addr & 0xff));
		iounmap(base);
		power_off(dev);
		ret = len;
		break;
	default:
		ret = -EINVAL;
	}
	mutex_unlock(&lock);
	return ret;
}

static int reg_show(struct seq_file *m, void *p)
{
	resource_size_t base_addr = read_addr & ~0xffUL;
	unsigned int first = read_addr & 0xff;
	void __iomem *base;
	struct device *dev;
	unsigned int i;
	int ret = 0;

	mutex_lock(&lock);
	dev = power_on(read_addr);
	if (IS_ERR(dev)) {
		if (!read_force) {
			refused(read_addr, PTR_ERR(dev), "r! goes ahead");
			seq_puts(m, "regpeek: not read\n");
			goto out;
		}
		dev = NULL;
	}
	base = ioremap(base_addr, round_up(first + read_count * 4, 0x100));
	if (!base) {
		power_off(dev);
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < read_count; i++)
		seq_printf(m, "0x%llx: 0x%08x\n", (unsigned long long)(read_addr + i * 4),
			   readl(base + first + i * 4));
	iounmap(base);
	power_off(dev);
out:
	mutex_unlock(&lock);
	return ret;
}

DEFINE_SHOW_STORE_ATTRIBUTE(reg);

static int __init regpeek_init(void)
{
	dir = debugfs_create_dir("regpeek", NULL);
	debugfs_create_file("reg", 0600, dir, NULL, &reg_fops);
	return 0;
}

static void __exit regpeek_exit(void)
{
	debugfs_remove_recursive(dir);
}

module_init(regpeek_init);
module_exit(regpeek_exit);

MODULE_DESCRIPTION("SoC register access from debugfs, for bring-up");
MODULE_AUTHOR("The LineageOS Project");
MODULE_LICENSE("GPL");
