/* SPDX-License-Identifier: GPL-2.0 */
/* Qualcomm UFS host controller, adapted from Linux mainline UFSHCI. */

#ifndef KERNEL_DRIVERS_STORAGE_UFS_UFS_QCOM_H
#define KERNEL_DRIVERS_STORAGE_UFS_UFS_QCOM_H

#define TAG "ufs-qcom"
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/fdt.h>
#include<kernel/core/of.h>
#include<kernel/core/log.h>
#include<kernel/mm/mmio.h>
#include<kernel/core/kernel.h>
#include<kernel/time/timer.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/core/driver.h>
#include<kernel/soc/clock.h>
#include<kernel/soc/dma.h>
#include<kernel/soc/dma-handoff.h>
#include<kernel/connections/gpio.h>
#include<kernel/connections/pinctrl.h>
#include<kernel/soc/interconnect.h>
#include<kernel/soc/phy.h>
#include<kernel/power/regulator.h>
#include<kernel/soc/reset.h>
#include<kernel/storage/scsi.h>
#include<kernel/storage/rpmb.h>
#include<kernel/storage/ufs-readonly.h>
#include<kernel/soc/qcom/ice.h>
#include<platform.h>

#define UFS_REG_CAPABILITIES             0x00U
#define UFS_REG_MCQ_CAPABILITIES         0x04U
#define UFS_REG_VERSION                  0x08U
#define UFS_REG_INTERRUPT_STATUS         0x20U
#define UFS_REG_INTERRUPT_ENABLE         0x24U
#define UFS_REG_CONTROLLER_STATUS        0x30U
#define UFS_REG_CONTROLLER_ENABLE        0x34U
#define UFS_REG_UTRL_BASE_L              0x50U
#define UFS_REG_UTRL_BASE_H              0x54U
#define UFS_REG_UTRL_DOORBELL            0x58U
#define UFS_REG_UTRL_CLEAR               0x5cU
#define UFS_REG_UTRL_RUN_STOP            0x60U
#define UFS_REG_UTMRL_BASE_L             0x70U
#define UFS_REG_UTMRL_BASE_H             0x74U
#define UFS_REG_UTMRL_DOORBELL           0x78U
#define UFS_REG_UTMRL_RUN_STOP           0x80U
#define UFS_REG_UIC_COMMAND              0x90U
#define UFS_REG_UIC_ARG1                 0x94U
#define UFS_REG_UIC_ARG2                 0x98U
#define UFS_REG_UIC_ARG3                 0x9cU
#define UFS_REG_MEM_CFG                  0x300U
#define UFS_REG_MCQ_CFG                  0x380U
#define UFS_REG_CRYPTO_CAPABILITIES      0x100U
#define UFS_REG_CRYPTO_CAPABILITY        0x104U

static inline bool qcom_ufs_hci_window_valid(size_t length){
	return length>=UFS_REG_UIC_ARG3+sizeof(uint32_t);
}

#define QCOM_UFS_SYS1CLK_1US             0xc0U
#define QCOM_UFS_PARAM0                  0xd0U
#define QCOM_UFS_CFG0                    0xd8U
#define QCOM_UFS_CFG1                    0xdcU
#define QCOM_UFS_CFG2                    0xe0U
#define QCOM_UFS_HW_VERSION              0xe4U
#define QCOM_UFS_DEBUG_SPARE_CFG         0x284cU
#define QCOM_UFS_DEV_VER_MAJOR_MASK      0xf0U
#define QCOM_UFS_DEV_VER_MAJOR_SHIFT     4U

#define UFS_CAP_64_ADDRESSING            BIT(24)
#define UFS_CAP_MCQ                      BIT(30)
#define UFS_CAP_LEGACY_REMOVED           BIT(29)
#define UFS_CAP_CRYPTO                   BIT(28)
#define UFS_HCS_DEVICE_PRESENT           BIT(0)
#define UFS_HCS_UTRL_READY               BIT(1)
#define UFS_HCS_UTMRL_READY              BIT(2)
#define UFS_HCS_UIC_READY                BIT(3)
#define UFS_HCE_ENABLE                   BIT(0)
#define UFS_HCE_CRYPTO_GENERAL_ENABLE    BIT(1)
#define UFS_MEM_CFG_MCQ_ENABLE           BIT(0)
#define UFS_INT_UTP_TRANSFER_COMPLETE    BIT(0)
#define UFS_INT_UTP_TASK_COMPLETE        BIT(9)
#define UFS_INT_UIC_ERROR                BIT(2)
#define UFS_INT_UIC_POWER_MODE           BIT(4)
#define UFS_INT_UIC_LINK_LOST            BIT(7)
#define UFS_INT_UIC_LINK_STARTUP         BIT(8)
#define UFS_INT_UIC_COMMAND_COMPLETE     BIT(10)
#define UFS_INT_DEVICE_FATAL             BIT(11)
#define UFS_INT_UTP_ERROR                BIT(12)
#define UFS_INT_CONTROLLER_FATAL         BIT(16)
#define UFS_INT_SYSTEM_BUS_FATAL         BIT(17)
#define UFS_INT_CRYPTO_FATAL             BIT(18)
#define UFS_INT_MCQ_CQ_EVENT             BIT(20)
#define UFS_INT_MCQ_IAG_EVENT            BIT(21)
#define UFS_INT_FATAL_MASK               (UFS_INT_DEVICE_FATAL|UFS_INT_UTP_ERROR|\
	UFS_INT_CONTROLLER_FATAL|UFS_INT_SYSTEM_BUS_FATAL|UFS_INT_CRYPTO_FATAL)
#define QCOM_UFS_IRQ_MASK                (UFS_INT_UTP_TRANSFER_COMPLETE| \
	UFS_INT_UTP_TASK_COMPLETE|UFS_INT_UIC_ERROR|UFS_INT_UIC_LINK_LOST| \
	UFS_INT_FATAL_MASK|UFS_INT_MCQ_CQ_EVENT|UFS_INT_MCQ_IAG_EVENT)

#define UFS_REG_UIC_ERROR_PHY            0x38U
#define UFS_UIC_ERROR_VALID              BIT(31)

#define QCOM_UFS_QUNIPRO_SEL             BIT(0)
#define QCOM_UFS_PHY_SOFT_RESET          BIT(1)
#define QCOM_UFS_QUNIPRO_G4_SEL          BIT(5)
#define QCOM_UFS_DEV_REF_CLK_EN          BIT(26)
#define QCOM_UFS_CFG2_CGC_EN_ALL         0xffU

#define UFS_UIC_DME_GET                  0x01U
#define UFS_UIC_DME_SET                  0x02U
#define UFS_UIC_DME_PEER_GET             0x03U
#define UFS_UIC_DME_LINK_STARTUP         0x16U
#define UFS_UIC_RESULT_MASK              0xffU

#define UFS_HCI_VERSION_10               0x00010000U
#define UFS_HCI_VERSION_11               0x00010100U
#define UFS_HCI_VERSION_20               0x00020000U

#define UFS_MPHY_TX_FSM_STATE            0x41U
#define UFS_TX_FSM_HIBERN8               0x1U
#define QCOM_UFS_HBRN8_POLL_US           100000U

#define QCOM_UFS_QUIRK_BROKEN_HCI_VERSION  BIT(0)
#define QCOM_UFS_QUIRK_REINIT_MAX_GEAR     BIT(1)
#define QCOM_UFS_QUIRK_TX_EQ_EXTENDED      BIT(2)

#define UFS_PA_LOCAL_TX_LCC_ENABLE       0x155eU
#define UFS_PA_ACTIVE_TX_LANES           0x1560U
#define UFS_PA_CONNECTED_TX_LANES        0x1561U
#define UFS_PA_TX_GEAR                   0x1568U
#define UFS_PA_TX_TERMINATION            0x1569U
#define UFS_PA_HS_SERIES                 0x156aU
#define UFS_PA_POWER_MODE                0x1571U
#define UFS_PA_ACTIVE_RX_LANES           0x1580U
#define UFS_PA_CONNECTED_RX_LANES        0x1581U
#define UFS_PA_RX_GEAR                   0x1583U
#define UFS_PA_RX_TERMINATION            0x1584U
#define UFS_PA_MAX_RX_HS_GEAR            0x1587U
#define UFS_PA_TX_HS_ADAPT_TYPE          0x15d4U
#define UFS_PA_INITIAL_ADAPT            1U
#define UFS_PA_NO_ADAPT                 3U
#define UFS_PA_PWR_USER_DATA0            0x15b0U
#define UFS_PA_PWR_USER_DATA1            0x15b1U
#define UFS_PA_PWR_USER_DATA2            0x15b2U
#define UFS_PA_PWR_USER_DATA3            0x15b3U
#define UFS_PA_PWR_USER_DATA4            0x15b4U
#define UFS_PA_PWR_USER_DATA5            0x15b5U
#define UFS_DME_LOCAL_FC0_TIMEOUT        0xd041U
#define UFS_DME_LOCAL_TC0_TIMEOUT        0xd042U
#define UFS_DME_LOCAL_AFC0_TIMEOUT       0xd043U
#define QCOM_UFS_PA_CORE_CLK_40NS        0x9007U
#define QCOM_UFS_DME_CORE_CLK_CTRL       0xd002U
#define QCOM_UFS_CORE_CLK_DIV_EN         BIT(8)
#define QCOM_UFS_CORE_CLK_MASK           0xffU
#define QCOM_UFS_CORE_CLK_MASK_V4        0x0fff0000U
#define UFS_TIMEOUT_FC0                  8191U
#define UFS_TIMEOUT_TC0                  65535U
#define UFS_TIMEOUT_AFC0                 32767U
#define UFS_HCS_PWR_LOCAL                1U

static inline uint32_t ufs_uic_mib(uint32_t attribute){
	return attribute<<16;
}

#define UFS_UPIU_NOP_OUT                 0x00U
#define UFS_UPIU_COMMAND                 0x01U
#define UFS_UPIU_QUERY_REQ               0x16U
#define UFS_UPIU_NOP_IN                  0x20U
#define UFS_UPIU_RESPONSE                0x21U
#define UFS_UPIU_QUERY_RSP               0x36U
#define UFS_UPIU_TRANSACTION_MASK        0x3fU
#define UFS_UPIU_FLAG_WRITE              0x20U
#define UFS_UPIU_FLAG_READ               0x40U
#define UFS_UPIU_FLAG_UNDERFLOW          0x20U
#define UFS_UPIU_FLAG_OVERFLOW           0x40U
#define UFS_QUERY_FUNC_READ              0x01U
#define UFS_QUERY_FUNC_WRITE             0x81U
#define UFS_QUERY_READ_ATTR              0x03U
#define UFS_QUERY_WRITE_ATTR             0x04U
#define UFS_QUERY_READ_FLAG              0x05U
#define UFS_QUERY_SET_FLAG               0x06U
#define UFS_QUERY_ATTR_IDN_BOOT_LU_EN    0x00U
#define UFS_QUERY_FDEVICEINIT            0x01U
/* Write protection enables: a unit descriptor's bLUWriteProtect takes effect only with its flag set. */
#define UFS_QUERY_FPERMANENTWPEN         0x02U
#define UFS_QUERY_FPOWERONWPEN           0x03U
#define UFS_QUERY_READ_DESC              0x01U
#define UFS_DESC_IDN_DEVICE              0x00U
#define UFS_DESC_IDN_UNIT                0x02U
#define UFS_DESC_IDN_STRING              0x05U
#define UFS_DEVICE_DESC_SERIAL_INDEX     0x16U
#define UFS_QUERY_DATA_OFFSET            32U
#define UFS_DESC_MAX_SIZE                255U
#define UFS_SCSI_STATUS_GOOD             0x00U
#define UFS_SCSI_STATUS_CHECK_CONDITION  0x02U
#define UFS_UPIU_REPORT_LUNS_WLUN        0x81U
#define UFS_UPIU_BOOT_WLUN_FIRST         0xb0U
#define UFS_UPIU_BOOT_WLUN_LAST          0xb7U
#define UFS_UPIU_RPMB_WLUN               0xc4U

#define UFS_UTP_CMD_SCSI                 0U
#define UFS_UTP_CMD_NATIVE               1U
#define UFS_UTP_CMD_DEVICE_MANAGEMENT    2U
#define UFS_UTP_DIR_NONE                 0U
#define UFS_UTP_DIR_HOST_TO_DEVICE       1U
#define UFS_UTP_DIR_DEVICE_TO_HOST       2U
#define UFS_OCS_SUCCESS                  0U
#define UFS_OCS_INVALID                  0x0fU

#define UFS_CRYPTO_ALGORITHM_AES_XTS     0U
#define UFS_CRYPTO_KEY_SIZE_256          3U
#define UFS_UTRD_CRYPTO_ENABLE           BIT(7)

#define QCOM_UFS_MAX_CLOCKS              16U
#define QCOM_UFS_MAX_LANE_CLOCKS         4U
#define QCOM_UFS_MAX_SUPPLIES            6U
#define QCOM_UFS_MAX_GEAR                5U
#define QCOM_UFS_MAX_LANE                2U
#define QCOM_UFS_DESC_SIZE               4096U
#define QCOM_UFS_UTMRD_OFFSET            1024U
#define QCOM_UFS_UCD_OFFSET              2048U
#define QCOM_UFS_UPIU_SIZE               512U
#define QCOM_UFS_RESPONSE_OFFSET         512U
#define QCOM_UFS_PRDT_OFFSET             1024U
#define QCOM_UFS_RESPONSE_DATA_OFFSET    32U
#define QCOM_UFS_SENSE_DATA_OFFSET       34U
#define QCOM_UFS_SENSE_SIZE              18U
#define QCOM_UFS_REPORT_LUN_SIZE         8U
#define QCOM_UFS_REPORT_LUNS_SIZE        ((SCSI_MAX_LUNS+1U)*QCOM_UFS_REPORT_LUN_SIZE)
#define QCOM_UFS_BOUNCE_SIZE             (256U*1024U)
#define QCOM_UFS_MCQ_DEPTH               8U
#define QCOM_UFS_MCQ_ENTRY_DWORDS        8U
#define QCOM_UFS_MCQ_QCFG_SIZE           0x40U
#define UFS_MCQ_QUEUE_ENABLE              BIT(31)
#define UFS_MCQ_QUEUE_ID_SHIFT            16U
#define UFS_MCQ_QUEUE_SIZE_MASK           0x1ffU
#define UFS_MCQ_CFG_MAC_MASK              0x1ff00U
#define UFS_MCQ_REG_SQATTR                0x00U
#define UFS_MCQ_REG_SQLBA                 0x04U
#define UFS_MCQ_REG_SQUBA                 0x08U
#define UFS_MCQ_REG_SQDAO                 0x0cU
#define UFS_MCQ_REG_SQISAO                0x10U
#define UFS_MCQ_REG_CQATTR                0x20U
#define UFS_MCQ_REG_CQLBA                 0x24U
#define UFS_MCQ_REG_CQUBA                 0x28U
#define UFS_MCQ_REG_CQDAO                 0x2cU
#define UFS_MCQ_REG_CQISAO                0x30U
#define QCOM_UFS_COMMAND_TIMEOUT_MS      30000U
#define QCOM_UFS_QUERY_RETRIES           3U
#define QCOM_UFS_REPORT_LUNS_RETRIES     3U

typedef struct __attribute__((packed)) qcom_ufs_utrd{
	uint8_t header[16];
	uint64_t command_desc_base;
	uint16_t response_upiu_length;
	uint16_t response_upiu_offset;
	uint16_t prdt_length;
	uint16_t prdt_offset;
}qcom_ufs_utrd;

typedef struct __attribute__((packed)) qcom_ufs_prd{
	uint64_t address;
	uint32_t reserved;
	uint32_t size;
}qcom_ufs_prd;

typedef struct __attribute__((packed)) qcom_ufs_cqe{
	uint64_t command_desc_base;
	uint16_t response_upiu_length;
	uint16_t response_upiu_offset;
	uint16_t prdt_length;
	uint16_t prdt_offset;
	uint8_t overall_status;
	uint8_t extended_error_code;
	uint16_t reserved1;
	uint8_t task_tag;
	uint8_t lun;
	uint8_t iid;
	uint8_t reserved2;
	uint32_t reserved3[2];
}qcom_ufs_cqe;

static_assert(sizeof(qcom_ufs_utrd)==32,"UFS UTRD layout mismatch");
static_assert(sizeof(qcom_ufs_prd)==16,"UFS PRDT layout mismatch");
static_assert(sizeof(qcom_ufs_cqe)==32,"UFS MCQ completion layout mismatch");

enum qcom_ufs_mcq_region_id {
	QCOM_UFS_MCQ_CONFIG,
	QCOM_UFS_MCQ_SQD,
	QCOM_UFS_MCQ_SQIS,
	QCOM_UFS_MCQ_CQD,
	QCOM_UFS_MCQ_CQIS,
	QCOM_UFS_MCQ_REGIONS,
};

struct qcom_ufs_mcq_region {
	uint8_t *base;
	size_t length;
	uint32_t offset;
};

struct qcom_ufs_mcq_layout {
	uint32_t offsets[QCOM_UFS_MCQ_REGIONS - 1];
};

typedef struct qcom_ufs_cfg{
	bool firmware_managed;
	bool generic;
	const struct qcom_ufs_mcq_layout *mcq_layout;
}qcom_ufs_cfg;

typedef enum qcom_ufs_bw_mode{
	QCOM_UFS_BW_MIN,
	QCOM_UFS_BW_PWM,
	QCOM_UFS_BW_HS_RA,
	QCOM_UFS_BW_HS_RB,
	QCOM_UFS_BW_MAX,
}qcom_ufs_bw_mode;

typedef struct qcom_ufs_bw{
	uint32_t mem;
	uint32_t cfg;
}qcom_ufs_bw;

#define QCOM_UFS_READONLY_MAX_FBE_KEYS   3U

typedef struct qcom_ufs{
	device*dev;
	const qcom_ufs_cfg*cfg;
	uint8_t*base;
	size_t length;
	uint64_t physical;
	struct qcom_ufs_mcq_region mcq_regions[QCOM_UFS_MCQ_REGIONS];
	void *mcq_mapping;
	clk*clocks[QCOM_UFS_MAX_CLOCKS];
	unsigned clock_count;
	uint8_t lane_clocks[QCOM_UFS_MAX_LANE_CLOCKS];
	uint32_t enabled_clock_mask;
	uint64_t core_rate;
	uint64_t unipro_rate;
	regulator*supplies[QCOM_UFS_MAX_SUPPLIES];
	unsigned supply_count;
	uint32_t supply_voltage_max[QCOM_UFS_MAX_SUPPLIES];
	uint32_t configured_supply_voltage_mask;
	icc_path*icc_ddr;
	icc_path*icc_cpu;
	uint32_t icc_mem_bw;
	uint32_t icc_cfg_bw;
	bool icc_legacy;
	reset_control*core_reset;
	reset_controller phy_reset;
	phy*generic_phy;
	gpio_desc*device_reset;
	bool device_reset_pinctrl;
	void*descriptors;
	dma_addr_t descriptors_dma;
	qcom_ufs_utrd*mcq_sq;
	dma_addr_t mcq_sq_dma;
	qcom_ufs_cqe*mcq_cq;
	dma_addr_t mcq_cq_dma;
	uint32_t mcq_capabilities;
	unsigned mcq_depth;
	unsigned mcq_sq_tail;
	unsigned mcq_cq_head;
	unsigned mcq_cq_tail;
	void*bounce;
	dma_addr_t bounce_dma;
	qcom_ufs_utrd*utrd;
	uint8_t*request;
	uint8_t*response;
	qcom_ufs_prd*prd;
	scsi_host*host;
	blk_readonly_policy readonly;
	const blk_crypto_key*readonly_key;
	const blk_crypto_key*readonly_fbe_keys[QCOM_UFS_READONLY_MAX_FBE_KEYS];
	unsigned readonly_fbe_slots[QCOM_UFS_READONLY_MAX_FBE_KEYS];
	bool readonly_fbe_programmed[QCOM_UFS_READONLY_MAX_FBE_KEYS];
	bool readonly_fbe_cleared[QCOM_UFS_READONLY_MAX_FBE_KEYS];
	unsigned readonly_fbe_count;
	bool readonly_slot0_programmed,readonly_slot0_cleared;
	uint64_t readonly_start,readonly_sectors;
	unsigned readonly_lun,readonly_block_size;
	unsigned readonly_programs,readonly_clears;
	int readonly_evict_error;
	uint32_t readonly_rpmb_size,readonly_rpmb_count;
	bool readonly_rpmb_sense;
	bool readonly_device_init,readonly_init_set;
	uint64_t readonly_queued,readonly_issued,readonly_completed;
	uint64_t readonly_lun_count[SCSI_MAX_LUNS];
	uint64_t readonly_mutations[SCSI_MAX_LUNS][4];
	qcom_ufs_write_window_stage readonly_window_stage;
	uint64_t readonly_window_start,readonly_window_sectors;
	uint64_t readonly_window_queued,readonly_window_issued,readonly_window_completed;
	uint64_t readonly_window_writes,readonly_window_syncs,readonly_window_refused;
	qcom_ufs_s11_range*readonly_window_ranges;
	qcom_ufs_fs_verified_token*readonly_fs_verified_token;
	qcom_ufs_fs_verifier*readonly_fs_verifier;
	unsigned readonly_window_range_count;
	gendisk*readonly_window_disk,*readonly_window_target;
	gendisk*readonly_window_userdata;
	scsi_device*readonly_window_device;
	gendisk*readonly_window_disk_ref,*readonly_window_userdata_ref;
	scsi_device*readonly_window_device_ref;
	unsigned readonly_window_lun;
	uint64_t readonly_window_diskseq,readonly_window_media_generation;
	uint64_t readonly_window_partition_generation;
	uint64_t readonly_window_userdata_start,readonly_window_userdata_sectors;
	uint32_t readonly_window_sector_size;
	uint64_t readonly_window_token,readonly_window_generation;
	const void*readonly_window_owner_cookie;
	bool readonly_fs_verified,readonly_window_closing;
	bool readonly_s11_used,readonly_policy_finished;
	qcom_ufs_write_window_stage readonly_stage;
	qcom_ufs_write_window_handle*readonly_window_handle;
	qcom_ufs_readonly_reason readonly_last_reason;
	scsi_command readonly_command;
	scsi_device readonly_device;
	bool readonly_pending,readonly_bound,readonly_finished,readonly_window_open;
	uint64_t readonly_raw_refused;      /* unkeyed reads of the bound partition refused without a stop */
	uint64_t readonly_writes_refused;   /* write requests refused without a stop */
	bool readonly_retained;             /* the bound key stays for a view the next OS boots from */
	rpmb_device rpmb;
	bool rpmb_sense_done;
	int rpmb_sense_error;
#ifdef CONFIG_FULL_SELFTEST
	unsigned report_luns_test_fail_alloc;
	unsigned rpmb_test_fail_alloc;
#endif
	qcom_ice*ice;
	blk_crypto_profile crypto_profile;
	device_dma_handoff handoff;
	uint32_t capabilities;
	uint32_t quirks;
	uint32_t boot_spare;
	uint32_t hci_version;
	uint32_t hw_version;
	uint32_t irq_status;
	unsigned irq;
	unsigned irq_esi;
	unsigned irq_completions;
	unsigned irq_errors;
	unsigned lanes;
	unsigned gear;
	unsigned phy_gear;
	unsigned rate;
	uint32_t enabled_supply_mask;
	bool reset_registered;
	bool mmio_active;
	bool phy_initialized;
	bool phy_powered;
	bool hs_mode;
	bool online;
	bool mcq_enabled;
	bool mcq_inflight;
	bool mode_sense_snapshot_valid;
	uint8_t mode_sense_snapshot_response[QCOM_UFS_UPIU_SIZE];
	uint8_t mode_sense_snapshot_ocs;
	uint32_t mode_sense_snapshot_interrupt_status;
	uint32_t mode_sense_snapshot_controller_status;
	uint32_t mode_sense_snapshot_doorbell;
	bool irq_registered;
	bool crypto_initialized;
	spinlock mcq_lock;
}qcom_ufs;

extern void qcom_ufs_readonly_init(qcom_ufs*q);
extern bool qcom_ufs_readonly_userdata(const gendisk*disk,const char*partuuid);
extern void qcom_ufs_readonly_teardown(qcom_ufs*q);
extern qcom_ufs*qcom_ufs_crypto_owner(blk_crypto_profile*profile);
extern int qcom_ufs_crypto_evict(blk_crypto_profile*profile,const blk_crypto_key*key,unsigned slot);
extern int qcom_ufs_readonly_queue(qcom_ufs*q,const scsi_command*cmd);
extern int qcom_ufs_readonly_queue_locked(qcom_ufs*q,const scsi_command*cmd);
extern int qcom_ufs_readonly_issue(qcom_ufs*q,unsigned type,unsigned direction,size_t bytes,
	blk_crypto_keyslot*slot,const uint64_t*dun);
extern int qcom_ufs_readonly_issue_locked(qcom_ufs*q,unsigned type,unsigned direction,size_t bytes,
	blk_crypto_keyslot*slot,const uint64_t*dun);
extern void qcom_ufs_readonly_complete(qcom_ufs*q,const scsi_command*cmd,int result);
extern void qcom_ufs_readonly_complete_locked(qcom_ufs*q,const scsi_command*cmd,int result);

static inline uint16_t ufs_le16(uint16_t value){
#if __BYTE_ORDER__==__ORDER_BIG_ENDIAN__
	return __builtin_bswap16(value);
#else
	return value;
#endif
}

static inline uint32_t ufs_le32(uint32_t value){
#if __BYTE_ORDER__==__ORDER_BIG_ENDIAN__
	return __builtin_bswap32(value);
#else
	return value;
#endif
}

static inline uint64_t ufs_le64(uint64_t value){
#if __BYTE_ORDER__==__ORDER_BIG_ENDIAN__
	return __builtin_bswap64(value);
#else
	return value;
#endif
}

static inline uint16_t ufs_be16(uint16_t value){
#if __BYTE_ORDER__==__ORDER_BIG_ENDIAN__
	return value;
#else
	return __builtin_bswap16(value);
#endif
}

static inline uint32_t ufs_be32(uint32_t value){
#if __BYTE_ORDER__==__ORDER_BIG_ENDIAN__
	return value;
#else
	return __builtin_bswap32(value);
#endif
}

extern const qcom_ufs_bw qcom_ufs_bw_table[QCOM_UFS_BW_MAX+1][QCOM_UFS_MAX_GEAR+1][QCOM_UFS_MAX_LANE+1];
extern uint32_t qcom_ufs_read(qcom_ufs*q,unsigned offset);
extern void qcom_ufs_write(qcom_ufs*q,unsigned offset,uint32_t value);
extern int qcom_ufs_update(qcom_ufs*q,unsigned offset,uint32_t mask,uint32_t value);
extern int qcom_ufs_crypto_init(qcom_ufs*q);
extern int qcom_ufs_detect_hardware(qcom_ufs*q);
extern unsigned qcom_ufs_hs_gear(qcom_ufs*q);
extern int qcom_ufs_set_gear_limits(qcom_ufs*q);
extern unsigned qcom_ufs_phy_gear(qcom_ufs*q);
extern int qcom_ufs_hibern8_result(int result,uint32_t fsm);
extern int qcom_ufs_check_hibern8(qcom_ufs*q);
extern bool qcom_ufs_dev_init_retry(unsigned attempts_left,int result);
extern int qcom_ufs_crypto_release(qcom_ufs*q);
extern int qcom_ufs_wait(qcom_ufs*q,unsigned offset,uint32_t mask,uint32_t expected,unsigned timeout_ms);
extern int qcom_ufs_check_errors(qcom_ufs*q,uint32_t status,bool line_reset_expected);
static inline int qcom_ufs_check_uic_errors(qcom_ufs*q,uint32_t status,uint32_t command,uint32_t arg1){
	bool power_mode=command==UFS_UIC_DME_SET&&arg1==ufs_uic_mib(UFS_PA_POWER_MODE);
	return qcom_ufs_check_errors(q,status,power_mode||command==UFS_UIC_DME_LINK_STARTUP);
}
extern int qcom_ufs_icc_set_bw(qcom_ufs*q,uint32_t mem_bw,uint32_t cfg_bw);
extern int qcom_ufs_icc_update_bw(qcom_ufs*q);
extern void qcom_ufs_icc_release(qcom_ufs*q);
extern int qcom_ufs_icc_init(qcom_ufs*q);
extern const reset_controller_ops qcom_ufs_phy_reset_ops;
extern void qcom_ufs_disable_clocks(qcom_ufs*q);
extern void qcom_ufs_disable_lane_clocks(qcom_ufs*q);
extern int qcom_ufs_enable_lane_clocks(qcom_ufs*q);
extern int qcom_ufs_get_enable_clocks(qcom_ufs*q);
extern int qcom_ufs_validate_freq_table_count(int table_count,unsigned clock_count);
extern int qcom_ufs_disable_supplies(qcom_ufs*q);
extern int qcom_ufs_get_enable_supplies(qcom_ufs*q);
extern int qcom_ufs_get_device_reset(qcom_ufs*q);
extern int qcom_ufs_device_reset(qcom_ufs*q);
extern int qcom_ufs_validate_dma(qcom_ufs*q);
extern int qcom_ufs_alloc_dma(qcom_ufs*q);
extern int qcom_ufs_uic(qcom_ufs*q,uint32_t command,uint32_t arg1,uint32_t arg2,uint32_t arg3,uint32_t*out);
extern int qcom_ufs_configure_unipro_clock(qcom_ufs*q);
extern int qcom_ufs_unipro_clock_values(
	uint32_t version,uint64_t rate,uint32_t*cycles,uint32_t*cycles_40ns
);
extern int qcom_ufs_init_resources(qcom_ufs *q);
extern void qcom_ufs_release_mcq(qcom_ufs *q);
extern int qcom_ufs_setup_mcq(qcom_ufs *q);
extern int qcom_ufs_irq_register(qcom_ufs *q, unsigned int irq);
extern void qcom_ufs_irq_release(qcom_ufs *q);
extern void qcom_ufs_irq_update_mask(qcom_ufs *q);
extern int qcom_ufs_irq_init(qcom_ufs *q);
extern uint32_t qcom_ufs_mcq_read(qcom_ufs *q, unsigned int region, unsigned int offset);
extern void qcom_ufs_mcq_write(qcom_ufs *q, unsigned int region, unsigned int offset,
			       uint32_t value);
extern int qcom_ufs_setup_lists(qcom_ufs*q);
extern int qcom_ufs_prepare_utrd(
	qcom_ufs*q,unsigned command_type,unsigned direction,size_t length,
	blk_crypto_keyslot*keyslot,const uint64_t dun[BLK_CRYPTO_DUN_ARRAY_SIZE]
);
extern int qcom_ufs_prepare_query_flag(uint8_t request[QCOM_UFS_UPIU_SIZE],uint8_t opcode);
extern int qcom_ufs_prepare_query_flag_idn(uint8_t request[QCOM_UFS_UPIU_SIZE],uint8_t opcode,uint8_t idn);
extern int qcom_ufs_parse_query_flag(const uint8_t response[QCOM_UFS_UPIU_SIZE],uint8_t opcode,bool*value);
extern int qcom_ufs_prepare_query_attr(uint8_t request[QCOM_UFS_UPIU_SIZE],
	uint8_t opcode,uint8_t idn,uint8_t index,uint8_t selector,uint8_t value);
extern int qcom_ufs_parse_query_attr(const uint8_t response[QCOM_UFS_UPIU_SIZE],
	uint8_t opcode,uint8_t idn,uint8_t index,uint8_t selector,uint8_t *value);
extern int qcom_ufs_boot_lun_read(qcom_ufs*q,uint8_t *value);
extern int qcom_ufs_boot_lun_write(qcom_ufs*q,uint8_t value);
/* The serial ABL reports for this UFS device: CRC32 of its serial string descriptor, in hex. */
extern int qcom_ufs_board_serial(qcom_ufs*q,char*serial,size_t capacity);
extern int qcom_ufs_scsi_complete(qcom_ufs*q,scsi_command*cmd);
extern bool qcom_ufs_decode_sense(const scsi_command*cmd,unsigned*key,unsigned*asc,unsigned*ascq);
extern int qcom_ufs_rpmb_validate(const scsi_command*cmd);
extern int qcom_ufs_parse_report_luns(const uint8_t*data,size_t received,unsigned max_lun,uint64_t*lun_mask);
extern int qcom_ufs_report_luns(qcom_ufs*q,uint64_t*lun_mask);
extern int qcom_ufs_rpmb_submit(void*data,bool send,void*buffer,size_t size);
extern int qcom_ufs_rpmb_info(void*data,rpmb_info*info);
extern int qcom_ufs_protection(
	qcom_ufs *q, uint8_t lun, bool *write_protected, bool *boot_enabled,
	uint8_t *boot_lun, uint32_t *device_descriptor_crc,
	uint32_t *unit_descriptor_crc
);
extern int qcom_ufs_quiesce(qcom_ufs*q);
extern int qcom_ufs_handoff_stop(device*dev);
extern int qcom_ufs_hw_init(qcom_ufs*q);
extern int qcom_ufs_start(qcom_ufs*q);
extern int qcom_ufs_release(qcom_ufs*q);
extern const scsi_host_template qcom_ufs_scsi_template;

#endif
