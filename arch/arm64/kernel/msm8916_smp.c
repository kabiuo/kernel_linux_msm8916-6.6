// SPDX-License-Identifier: GPL-2.0-only
/*
 * SMP bring-up for MSM8916 devices whose TrustZone firmware does not
 * provide a usable PSCI CPU_ON implementation.
 *
 * Most MSM8916 devices shipped with a 32-bit Android kernel and only have
 * the Qualcomm "arm-cortex-acc" CPU bring-up path.  PSCI CPU_ON returns
 * PSCI_RET_NOT_SUPPORTED on those devices, so all secondary CPUs stay
 * offline with the upstream PSCI enable-method.
 *
 * Instead:
 *   1. Ask the secure monitor (SCM) to set the cold boot address to the
 *      arm64 secondary entry point, with the AARCH64 boot flag.
 *   2. Power up/release each core through its APCS/ACC block, using the
 *      same sequence as the downstream kernel and U-Boot/lk2nd.
 *
 * This is selected by "qcom,msm8916-smp" in the cpu nodes' enable-method.
 */

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/firmware/qcom/qcom_scm.h>

#include <asm/cpu_ops.h>
#include <asm/smp.h>

#define APCS_CPU_PWR_CTL	0x04
#define CORE_PWRD_UP		BIT(7)
#define COREPOR_RST		BIT(5)
#define CORE_RST		BIT(4)
#define CORE_MEM_HS		BIT(3)
#define CORE_MEM_CLAMP		BIT(1)
#define CLAMP			BIT(0)

#define APC_PWR_GATE_CTL	0x14
#define GDHS_CNT_SHIFT		24
#define GDHS_EN			BIT(0)

static int qcom_msm8916_cpu_init(unsigned int cpu)
{
	return 0;
}

static int qcom_msm8916_cpu_prepare(unsigned int cpu)
{
	static bool boot_addr_set;

	if (boot_addr_set)
		return 0;

	if (qcom_scm_set_cold_boot_addr_aarch64(secondary_entry)) {
		pr_err("%s: failed to set CPU boot address\n", __func__);
		return -EOPNOTSUPP;
	}

	boot_addr_set = true;
	return 0;
}

static void qcom_msm8916_release_cpu(void __iomem *reg)
{
	u32 reg_val;

	/* Put the CPU into reset. */
	reg_val = CORE_RST | COREPOR_RST | CLAMP | CORE_MEM_CLAMP;
	writel_relaxed(reg_val, reg + APCS_CPU_PWR_CTL);

	/* Turn on the BHS and set the BHS_CNT to 16 XO clock cycles. */
	writel_relaxed(GDHS_EN | (0x10 << GDHS_CNT_SHIFT),
		       reg + APC_PWR_GATE_CTL);
	udelay(2);

	reg_val &= ~CORE_MEM_CLAMP;
	writel_relaxed(reg_val, reg + APCS_CPU_PWR_CTL);
	reg_val |= CORE_MEM_HS;
	writel_relaxed(reg_val, reg + APCS_CPU_PWR_CTL);
	udelay(2);

	reg_val = (reg_val | BIT(17)) & ~CLAMP;
	writel_relaxed(reg_val, reg + APCS_CPU_PWR_CTL);
	udelay(2);

	/* Release the CPU out of reset. */
	reg_val &= ~(CORE_RST | COREPOR_RST);
	writel_relaxed(reg_val, reg + APCS_CPU_PWR_CTL);
	reg_val |= CORE_PWRD_UP;
	writel_relaxed(reg_val, reg + APCS_CPU_PWR_CTL);

	/* Make sure the writes have reached the APCS block. */
	mb();
}

static int qcom_msm8916_cpu_boot(unsigned int cpu)
{
	struct device_node *cpu_node, *acc_node;
	void __iomem *reg;

	cpu_node = of_get_cpu_node(cpu, NULL);
	if (!cpu_node)
		return -ENODEV;

	acc_node = of_parse_phandle(cpu_node, "qcom,acc", 0);
	of_node_put(cpu_node);
	if (!acc_node)
		return -ENODEV;

	reg = of_iomap(acc_node, 0);
	of_node_put(acc_node);
	if (!reg)
		return -ENOMEM;

	qcom_msm8916_release_cpu(reg);
	iounmap(reg);

	return 0;
}

const struct cpu_operations qcom_msm8916_smp_ops __initconst = {
	.name		= "qcom,msm8916-smp",
	.cpu_init	= qcom_msm8916_cpu_init,
	.cpu_prepare	= qcom_msm8916_cpu_prepare,
	.cpu_boot	= qcom_msm8916_cpu_boot,
};
