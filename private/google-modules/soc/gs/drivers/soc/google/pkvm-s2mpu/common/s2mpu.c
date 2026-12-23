// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2021 - Google LLC
 * Author: David Brazdil <dbrazdil@google.com>
 *
 * EL1 setup of the pKVM S2MPU EL2 driver (android17-6.18 kvm_iommu_ops).
 *
 * The module must be loaded through kvm-arm.protected_modules: the core
 * calls init_driver() from finalize_pkvm(), before the host is deprivileged.
 * The device list is built from the DT, independent of the platform driver's
 * probes, so it does not depend on power-domain providers having probed.
 * If anything fails here the S2MPUs stay under EL1 control (bypass).
 */

#include <linux/kvm_host.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/ktime.h>
#include <linux/slab.h>

#include <asm/kvm_host.h>
#include <asm/kvm_pkvm_module.h>

#include "kvm_s2mpu.h"
#include <soc/google/pkvm-s2mpu.h>

/* Host-HVC power domain ids index a fixed table at EL2 (MAX_POWER_DOMAINS). */
#define S2MPU_MAX_HVC_PD		40

#define ksym_ref_addr_nvhe(x) \
	((typeof(kvm_nvhe_sym(x)) *)(pkvm_el2_mod_va(&kvm_nvhe_sym(x))))

int kvm_nvhe_sym(s2mpu_hyp_init)(const struct pkvm_module_ops *ops);
extern struct kvm_iommu_ops kvm_nvhe_sym(s2mpu_hyp_ops);
extern struct pkvm_s2mpu *kvm_nvhe_sym(kvm_hyp_s2mpus);
extern size_t kvm_nvhe_sym(kvm_hyp_s2mpu_count);
extern phys_addr_t kvm_nvhe_sym(kvm_hyp_s2mpu_smpt_pa)[NR_GIGABYTES];
extern bool kvm_nvhe_sym(kvm_hyp_s2mpu_dry);

/*
 * 0: S2MPUs stay under EL1 control. 1: also load the EL2 module.
 * 2: EL2 builds the MPT and tracks power, registers stay with EL1 (dry).
 * 3: S2MPUs under hypervisor control.
 */
static int hyp_stage = 3;
module_param(hyp_stage, int, 0444);
MODULE_PARM_DESC(hyp_stage, "pKVM S2MPU bring-up stage (needs kvm-arm.protected_modules)");

/* S2MPU MMIO bases in DT order; the index is the EL2 power-domain id. */
static phys_addr_t *s2mpu_pas;
static int s2mpu_count;
static bool s2mpu_hyp_live;

static const struct of_device_id s2mpu_hyp_of_match[] = {
	{ .compatible = "google," S2MPU_NAME },
	{},
};

bool pkvm_s2mpu_hyp_active(void)
{
	/* Paired with smp_store_release() in s2mpu_hyp_init_driver(). */
	return smp_load_acquire(&s2mpu_hyp_live);
}

int pkvm_s2mpu_hyp_id(phys_addr_t pa)
{
	int i;

	for (i = 0; i < s2mpu_count; i++)
		if (s2mpu_pas[i] == pa)
			return i;
	return -ENODEV;
}

static int s2mpu_hyp_fill(struct pkvm_s2mpu *devs)
{
	struct device_node *np;
	struct resource res;
	int i = 0;

	for_each_matching_node(np, s2mpu_hyp_of_match) {
		if (!of_device_is_available(np))
			continue;
		if (i >= s2mpu_count || of_address_to_resource(np, 0, &res) ||
		    res.start != s2mpu_pas[i] || resource_size(&res) != S2MPU_MMIO_SIZE) {
			of_node_put(np);
			return -EINVAL;
		}
		devs[i] = (struct pkvm_s2mpu){
			.pa = res.start,
			.size = resource_size(&res),
			.power_domain = {
				.type = KVM_POWER_DOMAIN_HOST_HVC,
				.device_id = i,
			},
		};
		if (of_property_read_bool(np, "deny-all"))
			devs[i].flags |= S2MPU_DENY_ALL;
		if (of_property_read_bool(np, "built-in-sync"))
			devs[i].flags |= S2MPU_HAS_SYNC;
		i++;
	}
	return i == s2mpu_count ? 0 : -EINVAL;
}

static int s2mpu_hyp_setup(void)
{
	const int smpt_order = SMPT_ORDER(MPT_PROT_BITS);
	int arr_order = get_order(s2mpu_count * sizeof(struct pkvm_s2mpu));
	unsigned long smpt[NR_GIGABYTES] = {};
	struct pkvm_s2mpu *devs;
	pkvm_handle_t drv_id;
	unsigned int gb;
	ktime_t t0;
	int ret;

	devs = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO, arr_order);
	if (!devs)
		return -ENOMEM;

	ret = s2mpu_hyp_fill(devs);
	if (ret)
		goto err_free;

	for_each_gb(gb) {
		smpt[gb] = __get_free_pages(GFP_KERNEL, smpt_order);
		if (!smpt[gb]) {
			ret = -ENOMEM;
			goto err_free;
		}
	}

	ret = pkvm_load_el2_module(kvm_nvhe_sym(s2mpu_hyp_init));
	if (ret) {
		pr_err("pkvm-s2mpu: failed to load the EL2 module: %d\n", ret);
		goto err_free;
	}
	pr_info("pkvm-s2mpu: EL2 module loaded, stage %d\n", hyp_stage);
	if (hyp_stage < 2)
		return 0;

	/*
	 * These live in the EL2 module image and become inaccessible once the
	 * host is deprivileged. The array and the SMPTs are donated to EL2.
	 */
	kvm_nvhe_sym(kvm_hyp_s2mpus) = devs;
	kvm_nvhe_sym(kvm_hyp_s2mpu_count) = s2mpu_count;
	for_each_gb(gb)
		kvm_nvhe_sym(kvm_hyp_s2mpu_smpt_pa)[gb] = __pa(smpt[gb]);
	kvm_nvhe_sym(kvm_hyp_s2mpu_dry) = hyp_stage < 3;

	t0 = ktime_get();
	ret = kvm_iommu_register_hyp_ops(ksym_ref_addr_nvhe(s2mpu_hyp_ops), &drv_id);
	pr_info("pkvm-s2mpu: EL2 init + host stage-2 snapshot: %d, %lld us\n", ret,
		ktime_us_delta(ktime_get(), t0));
	if (ret) {
		/*
		 * EL2 init returns everything it took on failure, but keep the
		 * memory anyway: freeing pages EL2 still owned would be fatal.
		 */
		return ret;
	}

	if (hyp_stage < 3) {
		pr_info("pkvm-s2mpu: dry run, S2MPUs stay under EL1 control\n");
		return 0;
	}
	smp_store_release(&s2mpu_hyp_live, true);
	pr_info("pkvm-s2mpu: %d S2MPUs under hypervisor control\n", s2mpu_count);
	return 0;

err_free:
	for_each_gb(gb)
		if (smpt[gb])
			free_pages(smpt[gb], smpt_order);
	free_pages((unsigned long)devs, arr_order);
	return ret;
}

/*
 * Never fails: on gs201 any IOMMU driver error makes finalize_pkvm() clear the
 * pKVM guest firmware carveout, which hangs the SoC silently (APC watchdog,
 * no pstore). Without the hypervisor the S2MPUs simply stay under EL1.
 */
static int s2mpu_hyp_init_driver(void)
{
	int ret;

	if (hyp_stage < 1 || !s2mpu_count) {
		pr_info("pkvm-s2mpu: S2MPUs under EL1 control\n");
		return 0;
	}

	ret = s2mpu_hyp_setup();
	if (ret)
		pr_err("pkvm-s2mpu: EL2 setup failed, S2MPUs stay under EL1 control: %d\n",
		       ret);
	return 0;
}

static struct kvm_iommu_driver s2mpu_kvm_iommu_driver = {
	.init_driver = s2mpu_hyp_init_driver,
};

int pkvm_s2mpu_hyp_register(void)
{
	struct device_node *np;
	struct resource res;
	int n = 0, ret;

	if (!is_protected_kvm_enabled())
		return 0;

	for_each_matching_node(np, s2mpu_hyp_of_match)
		if (of_device_is_available(np))
			n++;
	if (n > S2MPU_MAX_HVC_PD) {
		pr_err("pkvm-s2mpu: %d S2MPUs, EL2 supports %d\n", n, S2MPU_MAX_HVC_PD);
		n = 0;
	}

	s2mpu_pas = n ? kcalloc(n, sizeof(*s2mpu_pas), GFP_KERNEL) : NULL;
	for_each_matching_node(np, s2mpu_hyp_of_match) {
		if (!s2mpu_pas)
			break;
		if (!of_device_is_available(np))
			continue;
		if (of_address_to_resource(np, 0, &res)) {
			of_node_put(np);
			kfree(s2mpu_pas);
			s2mpu_pas = NULL;
			s2mpu_count = 0;
			break;
		}
		s2mpu_pas[s2mpu_count++] = res.start;
	}

	/*
	 * Registered even without usable S2MPUs: the core treats "no IOMMU
	 * driver" as an error (see s2mpu_hyp_init_driver()). Too late if the
	 * host is already deprivileged (module not loaded through
	 * kvm-arm.protected_modules): init_driver is then never called and the
	 * S2MPUs stay under EL1 control.
	 */
	ret = kvm_iommu_register_driver(&s2mpu_kvm_iommu_driver, 0);
	if (ret) {
		kfree(s2mpu_pas);
		s2mpu_pas = NULL;
		s2mpu_count = 0;
	}
	return ret;
}
