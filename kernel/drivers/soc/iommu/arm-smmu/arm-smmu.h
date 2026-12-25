#ifndef KERNEL_DRIVERS_SOC_IOMMU_ARM_SMMU_H
#define KERNEL_DRIVERS_SOC_IOMMU_ARM_SMMU_H

#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<list.h>
#include<libfdt.h>
#include<kernel/core/fdt.h>
#include<kernel/soc/dma-handoff.h>
#include<kernel/core/of.h>
#include<kernel/core/kernel.h>
#include<kernel/mm/mmio.h>
#include<kernel/core/irq.h>
#include<kernel/core/log.h>
#include<kernel/core/spinlock.h>
#include<kernel/task/task.h>
#include<kernel/task/sync.h>
#include<kernel/task/workqueue.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/core/driver.h>
#include<kernel/soc/dma.h>
#include<kernel/soc/iommu.h>
#include<kernel/soc/qcom/scm.h>
#include<kernel/soc/clock.h>
#include<kernel/power/regulator.h>
#include<platform.h>

#include "../arm-smmu-pgtable.h"

#define SMMU_GR0_SCR0             0x000U
#define SMMU_GR0_ACR              0x010U
#define SMMU_ID0_ATOSNS           BIT(26)
#define SMMU_SCR0_VMID16EN        BIT(31)
#define SMMU_SCR0_PTM             BIT(12)
#define SMMU_SCR0_VMIDPNE         BIT(11)
#define SMMU_SCR0_USFCFG          BIT(10)
#define SMMU_SCR0_GCFGFIE         BIT(5)
#define SMMU_SCR0_GCFGFRE         BIT(4)
#define SMMU_SCR0_EXIDENABLE      BIT(3)
#define SMMU_SCR0_GFIE            BIT(2)
#define SMMU_SCR0_GFRE            BIT(1)
#define SMMU_SCR0_CLIENTPD        BIT(0)
#define SMMU_GR0_ID0              0x020U
#define SMMU_ID0_S1TS             BIT(30)
#define SMMU_ID0_SMS              BIT(27)
#define SMMU_ID0_NUMSIDB          (0xfU<<9)
#define SMMU_ID0_EXIDS            BIT(8)
#define SMMU_ID0_NUMSMRG          0xffU
#define SMMU_GR0_ID1              0x024U
#define SMMU_ID1_PAGESIZE         BIT(31)
#define SMMU_ID1_NUMPAGENDXB      (0x7U<<28)
#define SMMU_ID1_NUMS2CB          (0xffU<<16)
#define SMMU_ID1_NUMCB            0xffU
#define SMMU_GR0_ID2              0x028U
#define SMMU_GR0_ID7              0x03cU
#define SMMU_ID2_VMID16           BIT(15)
#define SMMU_ID2_PTFS_4K          BIT(12)
#define SMMU_ID2_UBS              (0xfU<<8)
#define SMMU_ID2_OAS              (0xfU<<4)
#define SMMU_GR0_GFSR             0x048U
#define SMMU_GR0_GFSYNR0          0x050U
#define SMMU_GR0_GFSYNR1          0x054U
#define SMMU_GR0_GFSYNR2          0x058U
#define SMMU_GR0_TLBIALLNSNH      0x068U
#define SMMU_GR0_TLBIALLH         0x06cU
#define SMMU_GR0_TLBGSYNC         0x070U
#define SMMU_GR0_TLBGSTATUS       0x074U
#define SMMU_TLB_ACTIVE           BIT(0)
#define SMMU_GR0_SMR(n)           (0x800U+((n)*4U))
#define SMMU_SMR_VALID            BIT(31)
#define SMMU_LEGACY_STREAMID_MASK 0x7fffU
#define SMMU_GR0_S2CR(n)          (0xc00U+((n)*4U))
#define SMMU_S2CR_TYPE_MASK       (3U<<16)
#define SMMU_S2CR_TYPE_BYPASS     (1U<<16)
#define SMMU_S2CR_TYPE_FAULT      (2U<<16)
#define SMMU_S2CR_SHCFG_NSH       (3U<<8)
#define SMMU_S2CR_EXIDVALID       BIT(10)
#define SMMU_S2CR_CBNDX_MASK      0xffU

#define SMMU_MMU500_ACR_CACHE_LOCK   BIT(26)
#define SMMU_MMU500_ACR_S2CRB_TLBEN  BIT(10)
#define SMMU_MMU500_ACR_SMTNMB_TLBEN BIT(8)

#define SMMU_GR1_CBAR(n)          ((n)*4U)
#define SMMU_GR1_CBFRSYNRA(n)     (0x400U+((n)*4U))
#define SMMU_CBAR_TYPE_MASK       (3U<<16)
#define SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS (1U<<16)
#define SMMU_CBAR_S1_MEMATTR_WB   (0xfU<<12)
#define SMMU_CBAR_S1_BPSHCFG_NSH  (3U<<8)
#define SMMU_GR1_CBA2R(n)         (0x800U+((n)*4U))
#define SMMU_CBA2R_VA64           BIT(0)

#define SMMU_CB_SCTLR             0x000U
#define SMMU_CB_ACTLR             0x004U
#define SMMU_MMU500_ACTLR_CMTLB   BIT(0)
#define SMMU_MMU500_ACTLR_CPRE    BIT(1)
#define SMMU_QCOM_ACTLR_PREFETCH_DEEP (3U<<8)
#define SMMU_SCTLR_S1_ASIDPNE     BIT(12)
#define SMMU_SCTLR_HUPCF          BIT(8)
#define SMMU_SCTLR_CFCFG          BIT(7)
#define SMMU_SCTLR_CFIE           BIT(6)
#define SMMU_SCTLR_CFRE           BIT(5)
#define SMMU_SCTLR_SHCFG_NSH      (3U<<22)
/* Attributes for a coherent master's transactions while M is clear. */
#define SMMU_SCTLR_WACFG_WA       (2U<<26)
#define SMMU_SCTLR_RACFG_RA       (2U<<24)
#define SMMU_SCTLR_SHCFG_ISH      (2U<<22)
#define SMMU_SCTLR_MTCFG          BIT(20)
#define SMMU_SCTLR_MEMATTR_WB     (0xfU<<16)
#define SMMU_SCTLR_AFE            BIT(2)
#define SMMU_SCTLR_TRE            BIT(1)
#define SMMU_SCTLR_M              BIT(0)
#define SMMU_CB_RESUME            0x008U
#define SMMU_RESUME_TERMINATE     BIT(0)
#define SMMU_CB_TCR2              0x010U
#define SMMU_TCR2_SEP_UPSTREAM    (7U<<15)
#define SMMU_TCR2_AS              BIT(4)
#define SMMU_CB_TTBR0             0x020U
#define SMMU_CB_TTBR1             0x028U
#define SMMU_CB_TCR               0x030U
#define SMMU_TCR_EAE              BIT(31)
#define SMMU_TCR_EPD1             BIT(23)
#define SMMU_TCR_EPD0             BIT(7)
#define SMMU_CB_CONTEXTIDR        0x034U
#define SMMU_CB_MAIR0             0x038U
#define SMMU_CB_MAIR1             0x03cU
#define SMMU_CB_PAR               0x050U
#define SMMU_CB_FSR               0x058U
#define SMMU_CB_ATS1PR            0x800U
#define SMMU_CB_ATSR              0x8f0U
#define SMMU_ATSR_ACTIVE          BIT(0)
#define SMMU_FSR_MULTI            BIT(31)
#define SMMU_FSR_SS               BIT(30)
#define SMMU_FSR_FORMAT_AARCH64   (2U<<9)
#define SMMU_FSR_UUT              BIT(8)
#define SMMU_FSR_ASF              BIT(7)
#define SMMU_FSR_TLBLKF           BIT(6)
#define SMMU_FSR_TLBMCF           BIT(5)
#define SMMU_FSR_EF               BIT(4)
#define SMMU_FSR_PF               BIT(3)
#define SMMU_FSR_AFF              BIT(2)
#define SMMU_FSR_TF               BIT(1)
#define SMMU_FSR_FAULT            (SMMU_FSR_MULTI|SMMU_FSR_SS|SMMU_FSR_UUT|SMMU_FSR_ASF|SMMU_FSR_TLBLKF|\
	SMMU_FSR_TLBMCF|SMMU_FSR_EF|SMMU_FSR_PF|SMMU_FSR_AFF|SMMU_FSR_TF)
#define SMMU_CB_FAR               0x060U
#define SMMU_CB_FSYNR0            0x068U
#define SMMU_CB_TLBIASID          0x610U
#define SMMU_CB_TLBSYNC           0x7f0U
#define SMMU_CB_TLBSTATUS         0x7f4U

#define SMMU_MAX_IRQS             256U
#define SMMU_MAX_CONTEXTS         256U
#define SMMU_FAULT_LINES          16U
#define SMMU_FAULT_STOP_TRIES     8U
#define SMMU_IRQ_GLOBAL           0xffffU
#define SMMU_MAIR                 ARM_LPAE_MAIR
#define SMMU_QCOM_ACTLR_SHAREABLE (BIT(30)|BIT(29)|BIT(28))

enum arm_smmu_version{ARM_SMMU_V1,ARM_SMMU_V1_64K,ARM_SMMU_V2};

typedef struct arm_smmu_client_actlr{
	const char*compatible;
	uint32_t value;
}arm_smmu_client_actlr;

typedef struct arm_smmu_qcom_config{
	const struct arm_smmu_context_count*context_counts;
	unsigned context_count_count;
	const arm_smmu_client_actlr*client_actlrs;
	unsigned client_actlr_count;
	uint32_t flags;
}arm_smmu_qcom_config;

typedef struct arm_smmu_context_count{
	unsigned reported,usable;
}arm_smmu_context_count;

typedef struct arm_smmu_profile{
	enum arm_smmu_version version;
	const arm_smmu_qcom_config*config;
	bool qcom;
	bool mmu500;
	bool sdm845;
	bool qsmmuv500;
	bool s2cr_shcfg;
	bool preserve_boot_streams;
}arm_smmu_profile;

extern const arm_smmu_profile arm_smmu_profile_qcom_v2;
extern const arm_smmu_profile arm_smmu_profile_msm8998_v2;
extern const arm_smmu_profile arm_smmu_profile_sdm630_v2;
extern const arm_smmu_profile arm_smmu_profile_qcom_500;
extern const arm_smmu_profile arm_smmu_profile_sdm845_500;
extern const arm_smmu_profile arm_smmu_profile_qsmmuv500;

typedef struct arm_smmu_stream{
	uint16_t id;
	uint16_t mask;
	uint32_t saved_s2cr;
	unsigned refs;
	bool valid;
	bool firmware;
	bool boot_preserved;
	/* Left by a previous system, but one qcom,handoff-smrs declares. */
	bool boot_declared;
	/* Found matching already when a device here attached. */
	bool adopted;
	bool direct;
	/* Already given the context the next OS inherits. */
	bool handed_over;
	/* Temporary untranslated context used by a reversible handoff. */
	uint8_t handoff_context;
	bool handoff_context_valid;
	uint8_t context_bank;
}arm_smmu_stream;

typedef struct arm_smmu_attachment arm_smmu_attachment;
struct arm_smmu_attachment{
	device*consumer;
	iommu_domain*domain;
	unsigned*slots;
	unsigned count;
	arm_smmu_attachment*next;
};

typedef struct arm_smmu_impl_def{
	uint32_t offset;
	uint32_t value;
}arm_smmu_impl_def;

typedef struct arm_smmu_actlr_def{
	uint16_t id;
	uint16_t mask;
	uint32_t value;
}arm_smmu_actlr_def;

typedef struct arm_smmu_hw arm_smmu_hw;
typedef struct arm_smmu_fault{
	unsigned context;
	uint32_t fsr,sid,synr;
	uint64_t far;
}arm_smmu_fault;

/* One context's faults since its last quiet period. */
typedef struct arm_smmu_fault_storm{
	unsigned reported,quiet,total;
	bool active;
	uint32_t last_sid;
	uint64_t last_far;
}arm_smmu_fault_storm;

/* The storm state and its summary timer, allocated by the first report. */
typedef struct arm_smmu_fault_storms{
	delayed_work flush;
	arm_smmu_hw*hw;
	arm_smmu_fault_storm context[SMMU_MAX_CONTEXTS];
}arm_smmu_fault_storms;

typedef struct arm_smmu_domain{
	iommu_domain core;
	arm_smmu_hw*hw;
	arm_lpae_pgtable table;
	uint32_t actlr;
	unsigned allocation_refs;
	unsigned attach_refs;
	uint16_t asid;
	uint8_t context_bank;
	uint64_t unmap_iova;
	size_t unmap_size;
	size_t unmap_done;
	uint64_t remap_iova,remap_physical;
	size_t remap_size;
	unsigned remap_old_prot,remap_new_prot;
	bool remap_pending,remap_restored;
#ifdef CONFIG_SELFTEST
	unsigned test_remap_sync_failures,test_remap_rollback_failures;
	unsigned test_unmap_sync_failures;
#endif
	bool owns_context;
	bool reclaimed;
	bool handoff_context;
	bool shared;
	bool has_actlr;
}arm_smmu_domain;

#ifdef CONFIG_FULL_SELFTEST
struct smmu_test_mmio{
	uint32_t(*read)(void*data,uint32_t offset);
	void(*write)(void*data,uint32_t offset,uint64_t value,size_t size);
};

extern int smmu_test_probe_config(arm_smmu_hw*hw);
extern int smmu_test_handoff_stop(arm_smmu_hw*hw);
#endif

struct arm_smmu_hw{
	device*dev;
	device_dma_handoff handoff;
	const arm_smmu_profile*profile;
	uint8_t*base;
	size_t size;
#ifdef CONFIG_FULL_SELFTEST
	const struct smmu_test_mmio*test_mmio;
	void*test_data;
#endif
	unsigned pgshift;
	unsigned numpage;
	unsigned iova_bits;
	unsigned num_context_banks;
	unsigned num_s2_context_banks;
	unsigned num_mapping_groups;
	uint32_t streamid_mask;
	uint32_t smr_mask_mask;
	uint64_t pa_mask;
	uint8_t oas_encoding;
	bool stream_match;
	bool extended_ids_supported;
	bool extended_ids;
	bool vmid16;
	bool qcom_bypass_quirk;
	bool skip_init;
	bool previous_system;
	bool three_level;
	bool disable_atos;
	uint8_t bypass_context_bank;
	arm_smmu_stream*streams;
	arm_smmu_attachment*attachments;
	arm_smmu_impl_def*impl_defs;
	unsigned impl_def_count;
	arm_smmu_actlr_def*actlr_defs;
	unsigned actlr_count;
	regulator**regulators;
	unsigned regulator_count;
	unsigned regulator_enabled;
	clk**clocks;
	unsigned clock_count;
	unsigned irqs[SMMU_MAX_IRQS];
	uint16_t irq_owner[SMMU_MAX_IRQS];
	uint8_t irq_claims[SMMU_MAX_IRQS];
	unsigned irq_count;
	unsigned context_irq_base;
	unsigned irq_dt_count;
	bool context_irqs;
	bool context_owned[SMMU_MAX_CONTEXTS];
	bool context_programmed[SMMU_MAX_CONTEXTS];
	bool context_fault_owner[SMMU_MAX_CONTEXTS];
	uint32_t context_firmware[(SMMU_MAX_CONTEXTS+31U)/32U];
	/* Banks a previous system left on that no domain has taken over. */
	uint32_t context_previous[(SMMU_MAX_CONTEXTS+31U)/32U];
	/* Streams given an untranslated context at handoff, and how many of them coherent. */
	unsigned handoff_streams;
	unsigned handoff_coherent;
	/* Streams of consumers that stopped mastering, left without a mapping. */
	unsigned handoff_unmapped;
	bool context_active[SMMU_MAX_CONTEXTS];
	bool context_direct[SMMU_MAX_CONTEXTS];
	iommu_provider provider;
	arm_smmu_domain*shared_domain;
	mutex lock;
	bool configured;
	bool failed;
	spinlock fault_lock;
	work_struct fault_work;
	workqueue*fault_queue;
	arm_smmu_fault faults[8];
	unsigned fault_count,fault_dropped;
	uint32_t global_fault,global_syn[3];
	bool fault_masked[SMMU_MAX_CONTEXTS];
	bool global_fault_masked,fault_stopping;
	/*
	 * A fault storm on one context: SMMU_FAULT_LINES faults in full, then a
	 * count per context every fault_period_ms (0: the caller runs
	 * smmu_fault_flush()), and a total when it stops. A line the console
	 * refuses stays counted until a later one gets through. fault_write is
	 * the console (ramoops_write_atomic() when NULL); selftests observe it.
	 */
	unsigned fault_period_ms;
	bool(*fault_write)(const char*line,size_t length);
	arm_smmu_fault_storms*fault_storms;
};

extern void smmu_fault_init(arm_smmu_hw*hw);
extern int smmu_setup_irqs(arm_smmu_hw*hw);
extern int smmu_request_context_irq(arm_smmu_hw*hw,unsigned context);
extern int smmu_request_handoff_irq(arm_smmu_hw*hw,unsigned context);
extern bool smmu_context_irq_owned(arm_smmu_hw*hw,unsigned context);
extern void smmu_release_context_irq(arm_smmu_hw*hw,unsigned context);
extern void smmu_release_irqs(arm_smmu_hw*hw);
extern void smmu_fault_stop(arm_smmu_hw*hw);
extern void smmu_fault_flush(arm_smmu_hw*hw);
extern bool smmu_fault_irq(unsigned irq,void*arg);
extern int smmu_fault_check_global(arm_smmu_hw*hw,const char*event,bool now);

extern unsigned smmu_size_bits(unsigned value);
extern unsigned smmu_limit_iova_bits(unsigned bits,bool three_level);
extern uint32_t smmu_fault_status(uint32_t fsr);
extern int smmu_check(arm_smmu_hw*hw,uint32_t offset,size_t bytes);
extern uint32_t smmu_read(arm_smmu_hw*hw,uint32_t offset);
extern void smmu_write(arm_smmu_hw*hw,uint32_t offset,uint32_t value);
extern int smmu_write_checked(arm_smmu_hw*hw,uint32_t offset,uint32_t value,uint32_t mask);
extern int smmu_fail_closed(arm_smmu_hw*hw);
extern void smmu_mark_failed(arm_smmu_hw*hw);
extern uint32_t smmu_context_base(arm_smmu_hw*hw,unsigned context);
extern int smmu_write_bypass(arm_smmu_hw*hw,unsigned index);
extern int smmu_write_fault(arm_smmu_hw *hw, unsigned int index);
extern int smmu_write_default_s2cr(arm_smmu_hw *hw, unsigned int index, bool valid);
extern int smmu_write_smr(arm_smmu_hw *hw, unsigned int index,
			   uint16_t sid, uint16_t mask, bool valid);
extern int smmu_qcom_configure_bypass(arm_smmu_hw*hw);
extern int smmu_qcom_bypass_probe_result(
	arm_smmu_hw*hw,unsigned index,uint32_t saved_s2cr,uint32_t value
);
extern int smmu_qcom_limit_context_banks(arm_smmu_hw*hw);
extern int smmu_apply_impl_reset(arm_smmu_hw*hw);
extern int smmu_parse_impl_defs(arm_smmu_hw*hw);
extern int smmu_apply_impl_defs(arm_smmu_hw*hw);
extern void smmu_release_impl_defs(arm_smmu_hw*hw);
extern int smmu_qcom_parse_actlr(arm_smmu_hw*hw);
extern void smmu_qcom_release_actlr(arm_smmu_hw*hw);
extern bool smmu_qcom_private_context(arm_smmu_hw*hw,device*consumer);
extern int smmu_qcom_select_actlr(arm_smmu_domain*domain,device*consumer,
	const iommu_fwspec*specs,unsigned count);
extern int smmu_prepare_regulators(arm_smmu_hw*hw);
extern int smmu_release_regulators(arm_smmu_hw*hw);
extern int smmu_global_flush(arm_smmu_hw*hw);
extern int smmu_remap_recover(arm_smmu_domain*domain);
extern void smmu_global_invalidate(arm_smmu_hw *hw);
extern int smmu_global_sync(arm_smmu_hw *hw);
int smmu_context_flush(arm_smmu_domain *domain);
extern void smmu_flush_all(iommu_domain*core);
extern int smmu_lock(arm_smmu_hw*hw);
extern const iommu_ops smmu_ops;
extern iommu_domain*smmu_domain_alloc(iommu_provider*provider,device*consumer,const iommu_fwspec*specs,unsigned int count);
extern bool smmu_specs_overlap(iommu_provider*provider,const iommu_fwspec*a,const iommu_fwspec*b);
extern void smmu_domain_free(iommu_domain*core);
extern bool smmu_context_mode_valid(uint32_t cbar,uint32_t sctlr,bool direct);
extern int smmu_program_context(arm_smmu_domain*domain);
extern int smmu_firmware_translates(iommu_provider*provider,const iommu_fwspec*specs,unsigned count,bool*translates);
extern uint32_t smmu_gr1_base(arm_smmu_hw*hw);
extern bool smmu_consumer_dma_direct(device*consumer);
extern int smmu_complete_fault(arm_smmu_hw*hw,unsigned context,uint32_t fsr,int result);
/* The live stream matches a previous system left translating. */
typedef struct smmu_previous_system {
	unsigned int streams;
	unsigned int contexts;
	char sids[96];
} smmu_previous_system;
extern bool smmu_previous_system_translating(arm_smmu_hw *hw, smmu_previous_system *found);
extern unsigned int smmu_preserve_firmware_streams(arm_smmu_hw *hw);
/* Turns off the walks of a previous system's bank that reach a page it had freed. */
extern int smmu_fence_previous_tables(arm_smmu_hw*hw);
extern int smmu_release_previous_contexts(arm_smmu_hw *hw);
extern int smmu_drop_previous(iommu_provider*provider,bool look);
extern int smmu_find_handoff_context(arm_smmu_hw*hw,arm_smmu_domain*domain,
	const iommu_fwspec*specs,unsigned count);
extern int smmu_get_stream(arm_smmu_domain*domain,const iommu_fwspec*spec,unsigned*slot);
extern int smmu_put_stream(arm_smmu_hw*hw,unsigned slot);
/* Writes the stream as firmware left it; the host record is kept. */
extern int smmu_firmware_stream(arm_smmu_hw*hw,unsigned slot,bool coherent);
extern int smmu_handoff_relocate_stream(arm_smmu_hw*hw,unsigned slot);
extern void smmu_unmap_stream(arm_smmu_hw*hw,unsigned slot);

#endif
