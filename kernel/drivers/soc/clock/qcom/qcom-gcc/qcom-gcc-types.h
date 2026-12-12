#ifndef KERNEL_DRIVERS_SOC_CLOCK_QCOM_QCOM_GCC_QCOM_GCC_TYPES_H
#define KERNEL_DRIVERS_SOC_CLOCK_QCOM_QCOM_GCC_QCOM_GCC_TYPES_H

#include <defines.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define QCOM_RCG_CFG_REG             0x04U
#define QCOM_RCG_M_REG               0x08U
#define QCOM_RCG_N_REG               0x0cU
#define QCOM_RCG_D_REG               0x10U
#define QCOM_RCG_CMD_UPDATE          BIT(0)
#define QCOM_RCG_CMD_ROOT_EN         BIT(1)
#define QCOM_RCG_CMD_ROOT_OFF        BIT(31)
#define QCOM_RCG_CFG_SRC_SEL_MASK    (0x7U<<8)
#define QCOM_RCG_CFG_MODE_MASK       (0x3U<<12)
#define QCOM_RCG_CFG_MODE_DUAL_EDGE  (0x2U<<12)
#define QCOM_RCG_CFG_HW_CLK_CTRL     BIT(20)
#define QCOM_RCG_DFS_CMD_OFFSET      0x14U
#define QCOM_RCG_DFS_ENABLE          BIT(0)
#define QCOM_RCG_DFS_LEVEL_MASK      (0xfU<<1)
#define QCOM_RCG_DFS_LEVEL_SHIFT     1U
#define QCOM_RCG_DFS_LEVELS          8U
#define QCOM_RCG_DFS_CFG_OFFSET(n)   (0x1cU+4U*(n))
#define QCOM_RCG_DFS_M_OFFSET(n)     (0x5cU+4U*(n))
#define QCOM_RCG_DFS_N_OFFSET(n)     (0x9cU+4U*(n))

#define QCOM_BRANCH_VOTED            BIT(7)
#define QCOM_BRANCH_HALT             0U
#define QCOM_BRANCH_HALT_ENABLE      1U
#define QCOM_BRANCH_HALT_DELAY       2U
#define QCOM_BRANCH_HALT_SKIP        3U
#define QCOM_BRANCH_MODE_SIMPLE      0U
#define QCOM_BRANCH_MODE_STATUS      1U
#define QCOM_BRANCH_MODE_STATUS2     2U
#define QCOM_BRANCH_CLK_OFF          BIT(31)
#define QCOM_BRANCH_NOC_FSM_STATUS   (0x7U<<28)
#define QCOM_BRANCH_FSM_STATUS_ON    2U

#define QCOM_PLL_OUTCTRL             BIT(0)
#define QCOM_PLL_BYPASSNL            BIT(1)
#define QCOM_PLL_RESET_N             BIT(2)
#define QCOM_PLL_UPDATE              BIT(22)
#define QCOM_PLL_UPDATE_BYPASS       BIT(23)
#define QCOM_PLL_VOTE_FSM_ENA        BIT(20)
#define QCOM_PLL_ACK_LATCH           BIT(29)
#define QCOM_PLL_ACTIVE_FLAG         BIT(30)
#define QCOM_PLL_LOCK_DET            BIT(31)
#define QCOM_PLL_RUN                 1U
#define QCOM_PLL_STANDBY             0U
#define QCOM_PLL_ALPHA_WIDTH         16U
#define QCOM_PLL_PARENT_RATE         19200000ULL
#define QCOM_PLL_TYPE_FABIA          1U
#define QCOM_PLL_TYPE_LUCID          2U
#define QCOM_PLL_TYPE_ZONDA          3U
#define QCOM_PLL_TYPE_TAYCAN_ELU     4U
#define QCOM_PLL_TYPE_PONGO_ELU      5U
#define QCOM_PLL_TYPE_LUCID_5LPE     6U
#define QCOM_PLL_TYPE_RIVIAN_ELU     7U
#define QCOM_PLL_TYPE_LUCID_OLE      8U
#define QCOM_PLL_TYPE_DEFAULT        9U
#define QCOM_PLL_LUCID_CAL_L         0x44U
#define QCOM_PLL_TAYCAN_CAL_SHIFT    16U
#define QCOM_PLL_OLE_RING_CAL_SHIFT  24U
#define QCOM_PLL_TAYCAN_VOTE_RUN     BIT(25)
#define QCOM_PLL_LUCID_VOTE_RUN      BIT(25)
#define QCOM_PLL_TAYCAN_PCAL_NEEDED  BIT(8)
#define QCOM_PLL_5LPE_PCAL_DONE      BIT(11)
#define QCOM_PLL_5LPE_LATCH_INPUT    BIT(14)
#define QCOM_PLL_5LPE_LATCH_ACK      BIT(13)
#define QCOM_PLL_5LPE_VOTE_RUN       BIT(21)
#define QCOM_PLL_PONGO_XO_PRESENT    BIT(10)
#define QCOM_PLL_PONGO_CLOCK_SELECT  BIT(12)
#define QCOM_GCC_MAX_GDSCS           64U
#define QCOM_GDSC_MAX_CXCS           16U
#define QCOM_GDSC_MAX_RESETS         16U

#define QCOM_GDSC_POWER_ON           BIT(31)
#define QCOM_GDSC_POWER_UP_COMPLETE  BIT(16)
#define QCOM_GDSC_POWER_DOWN_COMPLETE BIT(15)
#define QCOM_GDSC_RETAIN_FF_ENABLE   BIT(11)
#define QCOM_GDSC_CFG_OFFSET         0x04U
#define QCOM_GDSC_HW_CONTROL         BIT(1)
#define QCOM_GDSC_SW_OVERRIDE        BIT(2)
#define QCOM_GDSC_SW_COLLAPSE        BIT(0)
#define QCOM_GDSC_CLAMP_IO_MASK      BIT(0)
#define QCOM_GDSC_AON_RESET_MASK     BIT(4)
#define QCOM_GDSC_RETAIN_MEM         BIT(14)
#define QCOM_GDSC_RETAIN_PERIPH      BIT(13)
#define QCOM_GDSC_EN_REST_WAIT_MASK  (0xfU<<20)
#define QCOM_GDSC_EN_FEW_WAIT_MASK   (0xfU<<16)
#define QCOM_GDSC_CLK_DIS_WAIT_MASK  (0xfU<<12)
#define QCOM_GDSC_PWRSTS_OFF         BIT(0)
#define QCOM_GDSC_PWRSTS_RET         BIT(1)
#define QCOM_GDSC_PWRSTS_ON          BIT(2)

#define QCOM_CLK_NO_DISABLE          BIT(0)
#define QCOM_CLK_RATE_PARENT         BIT(1)
#define QCOM_CLK_DFS                 BIT(2)
#define QCOM_CLK_RCG_SHARED          BIT(3)
#define QCOM_CLK_RCG_NO_INIT_PARK    BIT(4)
#define QCOM_CLK_PLL_FIXED           BIT(5)
#define QCOM_CLK_RCG_FLOOR           BIT(6)
#define QCOM_CLK_PLL_RESET           BIT(7)
#define QCOM_GDSC_VOTABLE            BIT(0)
#define QCOM_GDSC_ALWAYS_ON          BIT(1)
#define QCOM_GDSC_RETAIN_FF          BIT(2)
#define QCOM_GDSC_POLL_CFG           BIT(3)
#define QCOM_GDSC_HW_CTRL            BIT(4)
#define QCOM_GDSC_HW_TRIGGER         BIT(5)
#define QCOM_GDSC_CLAMP_IO           BIT(6)
#define QCOM_GDSC_SW_RESET           BIT(7)
#define QCOM_GDSC_AON_RESET          BIT(8)
#define QCOM_GDSC_NO_RET_PERIPH      BIT(9)
#define QCOM_GDSC_CLEAR_BOOT_RETENTION BIT(10)

enum qcom_gcc_clock_type{
	QCOM_CLK_FIRMWARE,
	QCOM_CLK_BRANCH,
	QCOM_CLK_RCG2,
	QCOM_CLK_RCG2_GP,
	QCOM_CLK_RCG2_BYTE,
	QCOM_CLK_RCG2_PIXEL,
	QCOM_CLK_RCG2_DP,
	QCOM_CLK_DIV_RO,
	QCOM_CLK_DIV,
	QCOM_CLK_PHY_MUX,
	QCOM_CLK_MUX_RO,
	QCOM_CLK_MUX,
	QCOM_CLK_FIXED_DIV,
	QCOM_CLK_PLL,
	QCOM_CLK_PLL_POSTDIV,
	QCOM_CLK_PLL_LN,
};

typedef struct qcom_gcc_rate{
	uint32_t rate;
	uint8_t source;
	uint8_t hid;
	uint32_t m;
	uint32_t n;
}qcom_gcc_rate;

typedef struct qcom_gcc_divider{
	uint16_t value;
	uint16_t divisor;
}qcom_gcc_divider;

typedef struct qcom_gcc_parent_desc{
	const char*name;
	int16_t internal;
	int16_t input;
	uint8_t config;
}qcom_gcc_parent_desc;

typedef struct qcom_gcc_clock_desc{
	const char*name;
	uint8_t type;
	uint8_t flags;
	uint8_t bank;
	uint32_t reg;
	uint32_t mask;
	uint32_t halt_reg;
	uint32_t hwcg_reg;
	uint32_t vote_reg;
	uint8_t shift;
	uint8_t width;
	uint8_t halt_bit;
	uint8_t halt_check;
	uint8_t hwcg_bit;
	uint8_t branch_mode;
	uint8_t safe_src;
	uint16_t rate_start;
	uint16_t rate_count;
	uint16_t parent_start;
	uint8_t parent_count;
}qcom_gcc_clock_desc;

typedef struct qcom_gcc_reset_desc{
	uint32_t reg;
	uint8_t bit;
	uint32_t bitmask;
	uint16_t delay_us;
	uint8_t bank;
	bool valid;
}qcom_gcc_reset_desc;

typedef struct qcom_gcc_gdsc_desc{
	const char*name;
	uint32_t gdscr;
	uint32_t collapse_ctrl;
	uint32_t collapse_mask;
	uint32_t hw_ctrl;
	uint32_t clamp_io;
	const char*supply;
	uint32_t flags;
	uint8_t bank;
	uint8_t pwrsts;
	uint8_t en_rest_wait;
	uint8_t en_few_wait;
	uint8_t clk_dis_wait;
	int16_t parent;
	uint16_t cxc_start;
	uint16_t cxc_count;
	uint16_t reset_start;
	uint16_t reset_count;
	bool dummy_on;
}qcom_gcc_gdsc_desc;

typedef struct qcom_gcc_pll_config{
	uint8_t bank;
	uint8_t type;
	uint32_t offset;
	uint32_t l;
	uint32_t cal_l;
	uint32_t alpha;
	uint32_t config_ctl;
	uint32_t config_ctl_hi;
	uint32_t config_ctl_hi1;
	uint32_t config_ctl_hi2;
	uint32_t user_ctl;
	uint32_t user_ctl_hi;
	uint32_t user_ctl_hi1;
	uint32_t test_ctl;
	uint32_t test_ctl_hi;
	uint32_t test_ctl_hi1;
	uint32_t test_ctl_hi2;
	uint32_t test_ctl_hi3;
	uint32_t post_div;
	uint32_t post_div_mask;
}qcom_gcc_pll_config;

typedef struct qcom_gcc_reg_init{
	uint8_t bank;
	uint32_t reg;
	uint32_t mask;
	uint32_t value;
}qcom_gcc_reg_init;

typedef struct qcom_gcc_profile{
	const char*compatible;
	const qcom_gcc_clock_desc*clocks;
	unsigned num_clocks;
	const qcom_gcc_parent_desc*parents;
	unsigned num_parents;
	const qcom_gcc_rate*rates;
	unsigned num_rates;
	const qcom_gcc_divider*dividers;
	unsigned num_dividers;
	const qcom_gcc_reset_desc*resets;
	unsigned num_resets;
	const qcom_gcc_gdsc_desc*gdscs;
	unsigned num_gdscs;
	const uint32_t*gdsc_cxcs;
	unsigned num_gdsc_cxcs;
	const uint16_t*gdsc_resets;
	unsigned num_gdsc_resets;
	const qcom_gcc_pll_config*pll_configs;
	unsigned num_pll_configs;
	const qcom_gcc_reg_init*inits;
	unsigned num_inits;
	unsigned num_banks;
	/* Preserve firmware state until a consumer claims clocks and domains. */
	bool hold_boot_handoff;
}qcom_gcc_profile;

/*
 * Another binding of a profile's hardware: the clock-names entry for each
 * input position, and the reset, clock and power domain each of its own
 * numbers means.
 */
typedef struct qcom_gcc_binding{
	const char*compatible;
	const qcom_gcc_profile*profile;
	const char*const*input_names;
	unsigned num_input_names;
	const uint16_t*reset_ids;
	unsigned num_reset_ids;
	const uint16_t*clock_ids;
	unsigned num_clock_ids;
	const uint16_t*domain_ids;
	unsigned num_domain_ids;
}qcom_gcc_binding;

#define QCOM_GDSC_OBSERVE_MAX_REGS 8U

struct qcom_gcc_observe_reg {
	const char *name;
	uint32_t reg;
	uint8_t bank;
};

struct qcom_gcc_gdsc_observation {
	const qcom_gcc_profile *profile;
	uint32_t domain_id;
	const struct qcom_gcc_observe_reg *regs;
	unsigned int num_regs;
	int16_t cache_clock;
};

typedef struct qcom_gcc_supply{
	const char*name;
	unsigned min_uV;
}qcom_gcc_supply;

typedef struct qcom_gcc_profile_group{
	const qcom_gcc_profile*const*profiles;
	unsigned count;
	const struct qcom_gcc_gdsc_observation *observations;
	unsigned int num_observations;
	const qcom_gcc_binding*bindings;
	unsigned num_bindings;
	const qcom_gcc_supply*supplies;
	unsigned num_supplies;
}qcom_gcc_profile_group;

extern const qcom_gcc_profile_group qcom_gcc_sdm670_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sdm660_profiles;
extern const qcom_gcc_profile_group qcom_gcc_msm8916_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sdm845_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sdm845_gpu_legacy_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sc7280_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sc8280xp_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sm8250_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sm8550_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sm8550_camera_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sm8750_profiles;
extern const qcom_gcc_profile_group qcom_gcc_kaanapali_profiles;
extern const qcom_gcc_profile_group qcom_gcc_eliza_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sm8650_profiles;
extern const qcom_gcc_profile_group qcom_gcc_sm8750_gpu_profiles;
extern const qcom_gcc_profile_group qcom_gcc_display_profiles;
extern const qcom_gcc_profile_group qcom_gcc_display_sm8550_profiles;
extern const qcom_gcc_profile_group qcom_gcc_display_eliza_profiles;

#endif
