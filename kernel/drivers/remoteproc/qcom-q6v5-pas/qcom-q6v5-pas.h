/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KERNEL_DRIVERS_REMOTEPROC_QCOM_Q6V5_PAS_H
#define KERNEL_DRIVERS_REMOTEPROC_QCOM_Q6V5_PAS_H

#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stddef.h>
#include<stdint.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<list.h>
#include<libfdt.h>
#include<kernel/core/fdt.h>
#include<kernel/core/of.h>
#include<kernel/core/log.h>
#include<kernel/core/kernel.h>
#include<kernel/core/spinlock.h>
#include<kernel/task/task.h>
#include<kernel/task/sync.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/core/driver.h>
#include<kernel/firmware/firmware.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/fault.h>
#include<kernel/soc/iommu.h>
#include<kernel/power/regulator.h>
#include<kernel/power/power_domain.h>
#include<kernel/soc/clock.h>
#include<kernel/remoteproc/remoteproc.h>
#include<kernel/soc/qcom/mdt-loader.h>
#include<kernel/soc/qcom/pil-info.h>
#include<kernel/soc/qcom/scm.h>
#include<kernel/soc/qcom/smem.h>
#include<kernel/soc/qcom/glink.h>
#include<kernel/soc/qcom/smd.h>
#include<platform.h>
#include "../qcom-q6v5.h"

#define QCOM_PAS_MAX_PROXY_PDS             3U
#define QCOM_PAS_MAX_PROXY_CLOCKS          8U
#define QCOM_PAS_MAX_PROXY_REGULATORS      4U
#define QCOM_PAS_MAX_ASSIGN_COUNT          3U
#define QCOM_PAS_START_TIMEOUT_MS          5000U
#define QCOM_PAS_STOP_TIMEOUT_MS           5000U
#define QCOM_PAS_DECRYPT_RETRIES           50U
#define QCOM_PAS_DECRYPT_RETRY_MS          100U

typedef struct qcom_pas_data{
	unsigned crash_reason_smem;
	const char*firmware_name;
	const char*dtb_firmware_name;
	uint32_t pas_id;
	uint32_t dtb_pas_id;
	uint32_t lite_pas_id;
	uint32_t lite_dtb_pas_id;
	unsigned minidump_id;
	bool auto_boot;
	bool decrypt_shutdown;
	const char*const*proxy_pd_names;
	const char*load_state;
	const char*ssr_name;
	const char*sysmon_name;
	const char*const*boot_dependency_compatibles;
	unsigned ssctl_id;
	unsigned smem_host_id;
	unsigned region_assign_idx;
	unsigned region_assign_count;
	bool region_assign_shared;
	uint32_t region_assign_vmid;
	bool early_boot;
	bool no_q6v5;
}qcom_pas_data;

typedef struct qcom_pas{
	device*dev;
	const qcom_pas_data*desc;
	qcom_pas_data legacy_desc;
	remoteproc rproc;
	qcom_rproc_glink glink;
	qcom_rproc_smd smd;
	qcom_q6v5 q6v5;
	qcom_scm_pas_context pas_context;
	qcom_scm_pas_context dtb_context;
	clk*xo;
	clk*aggre2;
	regulator*cx;
	regulator*px;
	power_domain_handle*proxy_pds[QCOM_PAS_MAX_PROXY_PDS];
	clk*proxy_clocks[QCOM_PAS_MAX_PROXY_CLOCKS];
	regulator*proxy_regulators[QCOM_PAS_MAX_PROXY_REGULATORS];
	uint32_t proxy_regulator_voltages[QCOM_PAS_MAX_PROXY_REGULATORS];
	uint32_t proxy_regulator_loads[QCOM_PAS_MAX_PROXY_REGULATORS];
	unsigned proxy_pd_count;
	unsigned proxy_clock_count;
	unsigned proxy_regulator_count;
	uint32_t proxy_clock_enabled_mask;
	uint32_t proxy_regulator_enabled_mask;
	const firmware*firmware;
	char*firmware_override;
	char*dtb_firmware_override;
	const char*firmware_name;
	const char*dtb_firmware_name;
	void*mem_region;
	void*dtb_mem_region;
	uint64_t mem_phys;
	uint64_t dtb_mem_phys;
	uint64_t mem_reloc;
	uint64_t dtb_mem_reloc;
	size_t mem_size;
	size_t dtb_mem_size;
	uint64_t region_assign_phys[QCOM_PAS_MAX_ASSIGN_COUNT];
	size_t region_assign_size[QCOM_PAS_MAX_ASSIGN_COUNT];
	uint64_t region_assign_owners[QCOM_PAS_MAX_ASSIGN_COUNT];
	unsigned assigned_count;
	bool resources_on;
	bool mem_iommu_mapped;
	bool dtb_iommu_mapped;
	bool main_started;
	bool dtb_started;
	bool q6_initialized;
	bool rproc_registered;
	bool legacy_binding;
	bool supply_binding;
	bool keep_proxy_regulators_on;
	bool boot_lock_held;
	bool inherited_checked;
}qcom_pas;

extern int qcom_pas_init_memory(qcom_pas*pas);
extern int qcom_pas_map_memory(qcom_pas*pas);
extern void qcom_pas_unmap_memory(qcom_pas*pas);
extern int qcom_pas_unassign_memory(qcom_pas*pas);
extern int qcom_pas_assign_memory(qcom_pas*pas);
extern int qcom_pas_get_clocks(qcom_pas*pas);
extern int qcom_pas_get_regulators(qcom_pas*pas);
extern int qcom_pas_get_power_domains(qcom_pas*pas);
extern int qcom_pas_enable_resources(qcom_pas*pas);
extern void qcom_pas_disable_resources(qcom_pas*pas);
extern void qcom_pas_handover(qcom_q6v5*q6);
extern void qcom_pas_iommu_unmap(qcom_pas*pas,uint64_t physical,size_t size,bool*mapped);
extern void qcom_pas_release_metadata(remoteproc*rproc);
extern int qcom_pas_load(remoteproc*rproc,const firmware*fw);
extern int qcom_pas_start(remoteproc*rproc);
extern of_match qcom_pas_matches[];

#endif
