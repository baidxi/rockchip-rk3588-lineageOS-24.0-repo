// SPDX-License-Identifier: GPL-2.0-only
/*
 * Crash dump service of BL31 for Rockchip SoCs
 *
 * BL31 can serve the non-secure RAM over USB when the kernel dies, instead
 * of rebooting.  This driver tells BL31 which RAM may be dumped and which
 * memory it may use for the DMA of its USB controller, and asks for a dump
 * when the kernel panics.
 *
 * The service never returns to the kernel: it ends with a reset, requested
 * by the host once the memory has been read.
 *
 * Copyright (c) 2026, The LineageOS Project
 */

#include <linux/arm-smccc.h>
#include <linux/console.h>
#include <linux/debugfs.h>
#include <linux/fs.h>
#include <linux/memblock.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/panic.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/smp.h>

#define RK_SIP_COREDUMP			0x82000030

/* x1: function */
#define RK_COREDUMP_QUERY		0
#define RK_COREDUMP_ADD_REGION		1
#define RK_COREDUMP_SET_SCRATCH		2
#define RK_COREDUMP_ENTER		3

/* x2: flags of RK_COREDUMP_ENTER */
/* BL31 sweeps the RAM to flush the caches of the other CPUs */
#define RK_COREDUMP_FLAG_SWEEP		BIT(0)

/* Enough for the descriptors, the packets and the bounce buffers of BL31 */
#define COREDUMP_DMA_SIZE		SZ_64K

/* Before the PSCI restart handler */
#define COREDUMP_RESTART_PRIORITY	140
/* After the other notifiers, the kernel log is complete */
#define COREDUMP_PANIC_PRIORITY		-128

static bool coredump_ready;
static bool coredump_panicked;
static struct dentry *coredump_dentry;

static int coredump_smc(unsigned long function, unsigned long arg0,
			unsigned long arg1)
{
	struct arm_smccc_res res;

	arm_smccc_1_1_smc(RK_SIP_COREDUMP, function, arg0, arg1, &res);

	return res.a0 ? -ENODEV : 0;
}

/*
 * Hand over the RAM known to the kernel to BL31.  No-map reserved memory,
 * such as the secure memory of OP-TEE, is left out: it must neither be read
 * nor swept by BL31.
 */
static int coredump_register_ram(void)
{
	struct memblock_region *r;
	u64 idx, start, end;
	unsigned int num = 0;
	int ret = 0;

	for_each_mem_range(idx, &start, &end) {
		for_each_reserved_mem_region(r) {
			if (!memblock_is_nomap(r) || r->base >= end)
				continue;

			if (start < r->base) {
				ret = coredump_smc(RK_COREDUMP_ADD_REGION,
						   (unsigned long)start,
						   (unsigned long)(r->base - start));
				if (ret)
					goto out;
				num++;
			}

			start = max(start, r->base + r->size);
			if (start >= end)
				break;
		}

		if (start < end) {
			ret = coredump_smc(RK_COREDUMP_ADD_REGION,
					   (unsigned long)start,
					   (unsigned long)(end - start));
			if (ret)
				goto out;
			num++;
		}
	}

out:
	if (ret)
		pr_err("rockchip-coredump: BL31 refused RAM region %u\n", num);

	return ret;
}

/*
 * Ask BL31 for the dump, which does not return unless it fails.
 */
static void coredump_dump(const char *reason)
{
	struct arm_smccc_res res;

	pr_emerg("rockchip-coredump: dumping the memory (%s)\n", reason);

	/* the serial console is the only trace of what happens next */
	console_flush_on_panic(CONSOLE_FLUSH_PENDING);

	/*
	 * The other CPUs are parked as panic() does: BL31 flushes their
	 * caches by sweeping the RAM, they must not run anymore.
	 */
	smp_send_stop();
	local_irq_disable();

	arm_smccc_1_1_smc(RK_SIP_COREDUMP, RK_COREDUMP_ENTER,
			  RK_COREDUMP_FLAG_SWEEP, 0, &res);

	pr_emerg("rockchip-coredump: BL31 refused to dump the memory (%ld)\n",
		 (long)res.a0);
}

static int coredump_panic(struct notifier_block *nb, unsigned long action,
			  void *data)
{
	coredump_panicked = true;

	/*
	 * The other CPUs are stopped already.  Without a panic timeout the
	 * kernel would halt here: dump now instead of waiting for a reboot.
	 */
	if (coredump_ready && panic_timeout == 0)
		coredump_dump("panic");

	return NOTIFY_DONE;
}

static struct notifier_block coredump_panic_nb = {
	.notifier_call = coredump_panic,
	.priority = COREDUMP_PANIC_PRIORITY,
};

static int coredump_restart(struct notifier_block *nb, unsigned long action,
			    void *cmd)
{
	/* machine_restart() has stopped the other CPUs already, as panic() does */
	if (coredump_ready && coredump_panicked)
		coredump_dump("panic reboot");

	return NOTIFY_DONE;
}

static struct notifier_block coredump_restart_nb = {
	.notifier_call = coredump_restart,
	.priority = COREDUMP_RESTART_PRIORITY,
};

static ssize_t coredump_status_read(struct file *file, char __user *buf,
				    size_t len, loff_t *ppos)
{
	char text[64];

	return simple_read_from_buffer(buf, len, ppos, text,
				       snprintf(text, sizeof(text),
						"ready: %d\npanicked: %d\n",
						coredump_ready,
						coredump_panicked));
}

static ssize_t coredump_dump_write(struct file *file, const char __user *buf,
				   size_t len, loff_t *ppos)
{
	char cmd[16];

	if (!coredump_ready)
		return -ENODEV;

	if (copy_from_user(cmd, buf, min(len, sizeof(cmd) - 1)))
		return -EFAULT;

	cmd[min(len, sizeof(cmd) - 1)] = '\0';
	if (!sysfs_streq(cmd, "dump"))
		return -EINVAL;

	/* the system is dead with the other CPUs stopped, reboot if BL31 failed */
	coredump_dump("debugfs");
	emergency_restart();

	return len;
}

static const struct file_operations coredump_fops = {
	.owner = THIS_MODULE,
	.read = coredump_status_read,
	.write = coredump_dump_write,
};

static int rockchip_coredump_probe(struct platform_device *pdev)
{
	struct reserved_mem *rmem;
	struct device_node *np;
	int ret;

	ret = coredump_smc(RK_COREDUMP_QUERY, 0, 0);
	if (ret)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "BL31 has no crash dump service\n");

	np = of_parse_phandle(pdev->dev.of_node, "memory-region", 0);
	if (!np)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "no DMA memory\n");

	rmem = of_reserved_mem_lookup(np);
	of_node_put(np);
	if (!rmem)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "DMA memory not reserved\n");

	if (rmem->size < COREDUMP_DMA_SIZE)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "DMA memory too small (%pa)\n", &rmem->size);

	ret = coredump_smc(RK_COREDUMP_SET_SCRATCH, rmem->base, rmem->size);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "BL31 refused the DMA memory\n");

	ret = coredump_register_ram();
	if (ret)
		return ret;

	ret = register_restart_handler(&coredump_restart_nb);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "cannot register the restart handler\n");

	ret = atomic_notifier_chain_register(&panic_notifier_list,
					     &coredump_panic_nb);
	if (ret) {
		unregister_restart_handler(&coredump_restart_nb);
		return dev_err_probe(&pdev->dev, ret,
				     "cannot register the panic notifier\n");
	}

	coredump_dentry = debugfs_create_file("rockchip-coredump", 0200, NULL,
					      NULL, &coredump_fops);

	coredump_ready = true;
	dev_info(&pdev->dev, "ready, DMA memory %pa + %pa\n",
		 &rmem->base, &rmem->size);

	return 0;
}

static void rockchip_coredump_remove(struct platform_device *pdev)
{
	coredump_ready = false;

	debugfs_remove(coredump_dentry);
	atomic_notifier_chain_unregister(&panic_notifier_list,
					 &coredump_panic_nb);
	unregister_restart_handler(&coredump_restart_nb);
}

static const struct of_device_id rockchip_coredump_of_match[] = {
	{ .compatible = "rockchip,rk3588-coredump" },
	{ }
};
MODULE_DEVICE_TABLE(of, rockchip_coredump_of_match);

static struct platform_driver rockchip_coredump_driver = {
	.probe = rockchip_coredump_probe,
	.remove = rockchip_coredump_remove,   // check name in 6.18: `.remove_new` deprecated in favour of `.remove` (since 6.11?). In 6.18: `void (*remove)(struct platform_device *)` is the new void-returning one. Use `.remove`.
	.driver = {
		.name = "rockchip-coredump",
		.of_match_table = rockchip_coredump_of_match,
	},
};
module_platform_driver(rockchip_coredump_driver);

MODULE_AUTHOR("The LineageOS Project");
MODULE_DESCRIPTION("Rockchip BL31 crash dump service");
MODULE_LICENSE("GPL");
