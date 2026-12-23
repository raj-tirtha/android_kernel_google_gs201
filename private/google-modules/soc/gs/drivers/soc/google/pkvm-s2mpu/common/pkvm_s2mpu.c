// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 - Google LLC
 * Author: David Brazdil <dbrazdil@google.com>
 */

#include <linux/debugfs.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>

#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/moduleparam.h>

#include <linux/kvm_host.h>
#include "kvm_s2mpu.h"
#include <soc/google/exynos-pd.h>
#include <soc/google/pkvm-s2mpu.h>

/* Print caches in s2mpu faults. */
static bool print_caches;
module_param(print_caches, bool, 0);

/*
 * Without the hypervisor (S2MPUs under EL1 control): ','-list of device-name
 * substrings of the S2MPUs to put into bypass (empty = all); others keep the
 * bootloader state.
 */
static char *el1_bypass_only;
module_param(el1_bypass_only, charp, 0444);

/* ','-separated list of substrings; NULL/empty matches everything */
static bool el1_list_match(const char *list, const char *name)
{
	char buf[256], *s, *tok;

	if (!list || !*list)
		return true;
	strscpy(buf, list, sizeof(buf));
	s = buf;
	while ((tok = strsep(&s, ",")))
		if (*tok && strstr(name, tok))
			return true;
	return false;
}

static bool el1_bypass_match(const char *name)
{
	return el1_list_match(el1_bypass_only, name);
}

/* PD-backed S2MPUs (','-list of substrings) re-bypassed on every domain power-on */
static char *el1_bypass_pd_notify;
module_param(el1_bypass_pd_notify, charp, 0444);

/*
 * Fault IRQs without the hypervisor. With the S2MPUs in bypass they cannot
 * fault anyway (gs201 boot #3 hung silently once all 36 fault IRQs were
 * requested, with other bring-up bugs present; not root-caused). With the
 * hypervisor they are always requested (36 IRQs verified on gs201).
 */
static bool fault_irqs;
module_param(fault_irqs, bool, 0444);

static struct platform_device *__of_get_phandle_pdev(struct device *parent,
						     const char *prop, int index)
{
	struct device_node *np;
	struct platform_device *pdev;

	np = of_parse_phandle(parent->of_node, prop, index);
	if (!np)
		return NULL;

	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return ERR_PTR(-EINVAL);

	return pdev;
}

static struct s2mpu_data *s2mpu_dev_data(struct device *dev)
{
	return platform_get_drvdata(to_platform_device(dev));
}

int __pkvm_s2mpu_of_link(struct device *parent)
{
	struct platform_device *pdev;
	struct device_link *link;
	struct s2mpu_data *data;
	int i;

	/* Check that all S2MPUs have been initialized. */
	for (i = 0; (pdev = __of_get_phandle_pdev(parent, "s2mpus", i)); i++) {
		if (IS_ERR(pdev))
			return PTR_ERR(pdev);

		if (!pkvm_s2mpu_ready(&pdev->dev))
			return -EAGAIN;
	}

	/* Link all S2MPUs as suppliers to the parent. */
	for (i = 0; (pdev = __of_get_phandle_pdev(parent, "s2mpus", i)); i++) {
		if (IS_ERR(pdev))
			return PTR_ERR(pdev);

		link = device_link_add(/*consumer=*/parent, /*supplier=*/&pdev->dev,
				       DL_FLAG_AUTOREMOVE_CONSUMER | DL_FLAG_PM_RUNTIME);

		/*
		 * If device has an SysMMU, it has typeA STLB.
		 * This relies on SysMMU nodes not being disabled so the at probe this function
		 * would be called.
		 */
		data  = s2mpu_dev_data(&pdev->dev);
		if (data && of_device_is_compatible(parent->of_node, "samsung,sysmmu-v9"))
			data->has_sysmmu = true;

		if (!link)
			return -EINVAL;
	}

	return 0;
}

struct device *__pkvm_s2mpu_of_parse(struct device *parent)
{
	struct platform_device *pdev;

	pdev = __of_get_phandle_pdev(parent, "s2mpu", 0);
	if (IS_ERR_OR_NULL(pdev))
		return ERR_PTR(PTR_ERR(pdev));

	return &pdev->dev;
}

static irqreturn_t s2mpu_irq_handler(int irq, void *ptr)
{
	return s2mpu_fault_handler((struct s2mpu_data *)ptr, print_caches);
}

/*
 * Parse interrupt information from DT and if found, register IRQ handler.
 * This is considered optional and will not fail even if the initialization is
 * unsuccessful. In that case the IRQ will remain masked.
 */
static void s2mpu_probe_irq(struct platform_device *pdev, struct s2mpu_data *data)
{
	int ret, irq;

	irq = platform_get_irq_optional(pdev, 0);

	if (irq == -ENXIO)
		return; /* No IRQ specified. */

	if (irq < 0) {
		/* IRQ specified but failed to parse. */
		dev_err(data->dev, "failed to parse IRQ, IRQ not enabled");
		return;
	}

	ret = devm_request_irq(data->dev, irq, s2mpu_irq_handler, 0,
			       dev_name(data->dev), data);
	if (ret) {
		dev_err(&pdev->dev, "failed to register IRQ, IRQ not enabled");
		return;
	}
}

/*
 * With the hypervisor active the S2MPU registers belong to EL2 (host writes
 * other than INTERRUPT_CLEAR/READ_MPTC abort), so power transitions are
 * reported through the host-HVC power domains and EL2 (re)programs the S2MPU.
 */
static bool s2mpu_hyp(struct s2mpu_data *data)
{
	return data->hyp_id >= 0 && pkvm_s2mpu_hyp_active();
}

/* Tell EL2 that the S2MPU is about to lose power: it is set to blocking. */
static int s2mpu_hyp_suspend(struct s2mpu_data *data)
{
	int ret = pkvm_iommu_suspend(data->hyp_id);

	if (ret)
		dev_err(data->dev, "hyp suspend failed: %d\n", ret);
	return ret;
}

/* Tell EL2 that the S2MPU is powered: it is programmed with the host MPT. */
static int s2mpu_hyp_resume(struct s2mpu_data *data)
{
	int ret = pkvm_iommu_resume(data->hyp_id);

	if (ret)
		dev_err(data->dev, "hyp resume failed: %d\n", ret);
	return ret;
}

int __pkvm_s2mpu_suspend(struct device *dev)
{
	struct s2mpu_data *data = s2mpu_dev_data(dev);

	if (!data)
		return 0;

	if(data->always_on)
		return 0;

	/*
	 * PD-backed S2MPUs are blocked from the genpd PRE_OFF notification
	 * instead: the S2MPU device can be runtime-suspended while consumers
	 * that are not device-linked to it keep the domain powered.
	 */
	if (s2mpu_hyp(data) && !data->has_pd)
		return s2mpu_hyp_suspend(data);

	return 0;
}

int __pkvm_s2mpu_resume(struct device *dev)
{
	struct s2mpu_data *data = s2mpu_dev_data(dev);

	if (!data)
		return 0;

	if (s2mpu_hyp(data))
		return s2mpu_hyp_resume(data);

	if (!el1_bypass_match(dev_name(dev)))
		return 0;
	{
		u32 ctrl0 = readl_relaxed(data->base + REG_NS_CTRL0);

		if (ctrl0)
			dev_dbg(dev, "EL1 bypass: CTRL0 was 0x%x\n", ctrl0);
	}

	/* Need to bypass S2MPU if pKVM is not there (ex: in userspace fastboot). */
#ifdef S2MPU_V9
	writel_relaxed(0xFF, data->base + REG_NS_V9_CTRL_PROT_EN_PER_VID_CLR);
#else
	writel_relaxed(0, data->base + REG_NS_CTRL0);
#endif
	return 0;
}

int s2mpu_pm_control(struct device *dev, bool on)
{
	if (on)
		return __pkvm_s2mpu_resume(dev);
	return __pkvm_s2mpu_suspend(dev);
}

static int s2mpu_late_suspend(struct device *dev)
{
	struct s2mpu_data *data = s2mpu_dev_data(dev);

	/*
	 * Some always-on S2MPUs need to allow traffic while the CPU is asleep.
	 * Do not call pkvm_iommu_suspend() here because that would put them
	 * in a blocking state.
	 */
	if (data->always_on || pm_runtime_status_suspended(dev) || !data->has_pd)
		return 0;

	/* EL2 blocks it from the genpd PRE_OFF notification. */
	if (s2mpu_hyp(data))
		return 0;

	dev->power.must_resume = true;
	return __pkvm_s2mpu_suspend(dev);
}

static int s2mpu_late_resume(struct device *dev)
{
	/*
	 * Some always-on S2MPUs reset while the CPU is asleep. Call
	 * pkvm_iommu_resume() here regardless of always-on to reconfigure them.
	 */

	if (pm_runtime_status_suspended(dev))
		return 0;

	return __pkvm_s2mpu_resume(dev);
}

/*
 * A PD-backed S2MPU resets to blocking whenever its domain powers off. Runtime
 * resume only reconfigures it when a consumer is device-linked to it, and not
 * all consumers are (on gs201 bring-up the DPU S2MPUs were only linked from
 * the then disabled sysmmu_dpu* nodes -> after the first DPU power cycle all
 * display DMA reads were blocked). Follow the domain instead: genpd calls
 * this right after power-on and right before power-off.
 *
 * With the hypervisor: program on every power-on, block before power-off.
 * Without: bypass on power-on for the S2MPUs listed in el1_bypass_pd_notify.
 */
struct s2mpu_pd_nb {
	struct notifier_block nb;
	struct device *dev;
	bool el1_bypass;
};

static int s2mpu_pd_notify(struct notifier_block *nb, unsigned long action, void *unused)
{
	struct s2mpu_pd_nb *pnb = container_of(nb, struct s2mpu_pd_nb, nb);
	struct s2mpu_data *data = s2mpu_dev_data(pnb->dev);

	if (s2mpu_hyp(data)) {
		if (action == GENPD_NOTIFY_ON)
			s2mpu_hyp_resume(data);
		else if (action == GENPD_NOTIFY_PRE_OFF)
			s2mpu_hyp_suspend(data);
	} else if (pnb->el1_bypass && action == GENPD_NOTIFY_ON) {
		__pkvm_s2mpu_resume(pnb->dev);
	}
	return NOTIFY_OK;
}

static void s2mpu_pd_notifier_del(void *dev)
{
	dev_pm_genpd_remove_notifier(dev);
}

static void s2mpu_pd_notifier_add(struct device *dev)
{
	struct s2mpu_data *data = s2mpu_dev_data(dev);
	struct s2mpu_pd_nb *pnb;
	bool el1_bypass;
	int ret;

	el1_bypass = el1_bypass_pd_notify && *el1_bypass_pd_notify &&
		     el1_bypass_match(dev_name(dev)) &&
		     el1_list_match(el1_bypass_pd_notify, dev_name(dev));
	if (data->hyp_id < 0 && !el1_bypass)
		return;

	pnb = devm_kzalloc(dev, sizeof(*pnb), GFP_KERNEL);
	if (!pnb)
		return;
	pnb->nb.notifier_call = s2mpu_pd_notify;
	pnb->dev = dev;
	pnb->el1_bypass = el1_bypass;
	ret = dev_pm_genpd_add_notifier(dev, &pnb->nb);
	if (!ret)
		ret = devm_add_action_or_reset(dev, s2mpu_pd_notifier_del, dev);
	if (ret)
		dev_warn(dev, "no genpd power notifier: %d\n", ret);
}

static int s2mpu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = pdev->dev.of_node;
	struct resource *res;
	struct s2mpu_data *data;
	bool off_at_boot;

	/*
	 * Loaded through kvm-arm.protected_modules the module comes up from
	 * finalize_pkvm(), before userspace. Probe from first-stage init, when
	 * 6.1 and the EL1-bypass builds first touched the S2MPUs; the EL2 side
	 * only needs the DT.
	 */
	if (system_state < SYSTEM_RUNNING)
		return -EPROBE_DEFER;

	data = devm_kmalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->dev = dev;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		dev_err(dev, "failed to parse 'reg'");
		return -EINVAL;
	}

	/* devm_ioremap_resource internally calls devm_request_mem_region. */
	data->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(data->base)) {
		dev_err(dev, "could not ioremap resource: %ld", PTR_ERR(data->base));
		return PTR_ERR(data->base);
	}

	data->always_on = !!of_get_property(np, "always-on", NULL);
	off_at_boot = !!of_get_property(np, "off-at-boot", NULL);
	data->has_pd = !!of_get_property(np, "power-domains", NULL);
	/* Index of this S2MPU in the EL2 driver, if it was set up. */
	data->hyp_id = pkvm_s2mpu_hyp_id(res->start);
	/*
	 * Try to parse IRQ information. This is optional as it only affects
	 * runtime fault reporting, and therefore errors do not fail the whole
	 * driver initialization.
	 */
	if (fault_irqs || s2mpu_hyp(data))
		s2mpu_probe_irq(pdev, data);

	platform_set_drvdata(pdev, data);

	data->has_sysmmu = false;
	/*
	 * The bootloader may leave S2MPUs blocking kernel DMA (on gs201 the
	 * first UFS data read hangs). Bypass, or with the hypervisor program,
	 * S2MPUs that have no power domain now. Never touch one behind a power
	 * domain here: by the time this module loads its domain may already
	 * be gated, and a write into a gated block wedges the interconnect.
	 * Those are configured from runtime resume and from the domain's
	 * power-on notification, which genpd only calls with the domain powered.
	 */
	if (!off_at_boot && !data->has_pd) {
		if (!s2mpu_hyp(data) && el1_bypass_match(dev_name(dev)))
			dev_info(dev, "EL1 bypass at probe: CTRL0 0x%x\n",
				 readl_relaxed(data->base + REG_NS_CTRL0));
		__pkvm_s2mpu_resume(dev);
	}
	if (data->has_pd)
		s2mpu_pd_notifier_add(dev);

	pm_runtime_enable(dev);
	if (data->always_on)
		pm_runtime_get_sync(dev);

	return 0;
}

static const struct dev_pm_ops s2mpu_pm_ops = {
	SET_RUNTIME_PM_OPS(__pkvm_s2mpu_suspend, __pkvm_s2mpu_resume, NULL)
	SET_LATE_SYSTEM_SLEEP_PM_OPS(s2mpu_late_suspend, s2mpu_late_resume)
};

static const struct of_device_id s2mpu_of_match[] = {
	{ .compatible = "google," S2MPU_NAME },
	{},
};

static struct platform_driver s2mpu_driver = {
	.probe = s2mpu_probe,
	.driver = {
		.name = "pkvm-" S2MPU_NAME,
		.of_match_table = s2mpu_of_match,
		.pm = &s2mpu_pm_ops,
	},
};

/*
 * Bring-up: dump the main registers of the S2MPUs that are certainly powered
 * (always-on, or runtime-active and held for the read). Never touches gsa.
 */
static int s2mpu_regs_show_one(struct device *dev, void *p)
{
	struct seq_file *m = p;
	struct s2mpu_data *data = s2mpu_dev_data(dev);
	bool held = false;

	if (!data)
		return 0;
	if (!data->always_on) {
		if (!data->has_pd || pm_runtime_get_if_active(dev) <= 0) {
			seq_printf(m, "%-24s id %2d off\n", dev_name(dev), data->hyp_id);
			return 0;
		}
		held = true;
	}
	/*
	 * v1 registers only (gs201: VERSION 0x11000002; NUM_CONTEXT/STATUS
	 * reads SError there). L1 entries of VID 0 for GB 2 (low DRAM) and
	 * GB 43 (pKVM hypervisor carveout): 1G attr or L2 table + address.
	 */
	seq_printf(m, "%-24s id %2d CTRL0 %08x VERSION %08x GB2 %08x/%08x GB43 %08x/%08x\n",
		   dev_name(dev), data->hyp_id,
		   readl_relaxed(data->base + REG_NS_CTRL0),
		   readl_relaxed(data->base + REG_NS_VERSION),
		   readl_relaxed(data->base + REG_NS_L1ENTRY_ATTR(0, 2)),
		   readl_relaxed(data->base + REG_NS_L1ENTRY_L2TABLE_ADDR(0, 2)),
		   readl_relaxed(data->base + REG_NS_L1ENTRY_ATTR(0, 43)),
		   readl_relaxed(data->base + REG_NS_L1ENTRY_L2TABLE_ADDR(0, 43)));
	if (held)
		pm_runtime_put(dev);
	return 0;
}

static int s2mpu_regs_show(struct seq_file *m, void *unused)
{
	return driver_for_each_device(m->private, NULL, m, s2mpu_regs_show_one);
}
DEFINE_SHOW_ATTRIBUTE(s2mpu_regs);

static int s2mpu_driver_register(struct platform_driver *driver)
{
	int ret;

	ret = exynos_usbdrd_set_s2mpu_pm_ops(s2mpu_pm_control);
	if (ret) {
		pr_err("Failed to set S2MPU PM OPS\n");
		return ret;
	}

	/* Failure only means the S2MPUs stay under EL1 control. */
	ret = pkvm_s2mpu_hyp_register();
	if (ret)
		pr_err("pkvm-s2mpu: not handed to the hypervisor: %d\n", ret);

	ret = platform_driver_register(driver);
	if (!ret)
		debugfs_create_file("pkvm_s2mpu_regs", 0400, NULL, &driver->driver,
				    &s2mpu_regs_fops);
	return ret;
}

module_driver(s2mpu_driver, s2mpu_driver_register, platform_driver_unregister);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("David Brazdil <dbrazdil@google.com>");
MODULE_DESCRIPTION("pKVM S2MPU driver");
