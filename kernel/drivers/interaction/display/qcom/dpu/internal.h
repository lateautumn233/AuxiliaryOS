/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_DRIVERS_INTERACTION_DISPLAY_QCOM_DPU_INTERNAL_H
#define KERNEL_DRIVERS_INTERACTION_DISPLAY_QCOM_DPU_INTERNAL_H

#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/fdt.h>
#include<kernel/core/of.h>
#include<kernel/core/log.h>
#include<kernel/mm/mmio.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/core/driver.h>
#include<kernel/task/sync.h>
#include<kernel/soc/clock.h>
#include<kernel/interaction/display/display.h>
#include<kernel/interaction/display/gfx2d.h>
#include<kernel/soc/dma.h>
#include <kernel/soc/dma-handoff.h>
#include<kernel/core/irq.h>
#include<kernel/time/timer.h>
#include"catalog-types.h"
#include "fetch.h"
#include "perf.h"
struct qcom_dpu_perf;
struct qcom_mdss_bus;

#define DPU_TOP_INTR_EN             0x010U
#define DPU_TOP_INTR_STATUS         0x014U
#define DPU_TOP_INTR_CLEAR          0x018U
/* The frame interrupt of a stalled output comes late: 35 to 95 ms were measured at boot on a 120 Hz panel. */
#define DPU_COMMIT_TIMEOUT_MS       300U
#define DPU_TOP_SSPP_SPARE          0x028U
#define DPU_TOP_SPLIT_ENABLE        0x2f4U
#define DPU_TOP_SPLIT_UPPER_CTRL    0x2f8U
#define DPU_TOP_SPLIT_LOWER_CTRL    0x3f0U
#define DPU_TOP_PPB0_CTL             0x330U
#define DPU_TOP_PPB0_CONFIG          0x334U
#define DPU_TOP_PPB1_CTL             0x338U
#define DPU_TOP_PPB1_CONFIG          0x33cU
#define DPU_TOP_VSYNC_SEL            0x414U
#define DPU_TOP_SPLIT_CMD            BIT(1)
#define DPU_TOP_SPLIT_FREE_RUN       BIT(2)
#define DPU_TOP_PPB_SPLIT_ENABLE     BIT(16)
#define DPU_TOP_PPB_HORZ_SPLIT       BIT(5)

#define SSPP_SRC_SIZE               0x000U
#define SSPP_SRC_XY                 0x008U
#define SSPP_OUT_SIZE               0x00cU
#define SSPP_OUT_XY                 0x010U
#define SSPP_SRC0_ADDR              0x014U
#define SSPP_SRC_YSTRIDE0           0x024U
#define SSPP_SRC_FORMAT             0x030U
#define SSPP_SRC_UNPACK_PATTERN     0x034U
#define SSPP_SRC_OP_MODE            0x038U
#define SSPP_SW_PIX_EXT_C0_LR        0x100U
#define SSPP_SW_PIX_EXT_C1C2_LR      0x110U
#define SSPP_SW_PIX_EXT_C3_LR        0x120U
#define SSPP_CDP_CNTL               0x134U
#define SSPP_MULTIRECT_OPMODE        0x170U
#define SSPP_OP_PE_OVERRIDE         BIT(31)
#define SSPP_OP_SRC_SPLIT_ORDER     BIT(4)
#define SSPP_CDP_ENABLE             BIT(0)
#define SSPP_CDP_PRELOAD_AHEAD_64    BIT(3)

#define LM_OP_MODE                  0x000U
#define LM_OUT_SIZE                 0x004U
#define LM_BORDER_COLOR_0           0x008U
#define LM_BORDER_COLOR_1           0x010U
#define LM_BG_SRC_SEL_V12           0x014U
#define LM_BORDER_COLOR_0_V12       0x01cU
#define LM_BORDER_COLOR_1_V12       0x020U
#define LM_BLEND0_BASE              0x020U
#define LM_BLEND0_BASE_V12          0x040U
#define LM_BLEND0_STRIDE_V12        0x030U
#define LM_BLEND_STAGE_COUNT_V12    11U
#define LM_BLEND_OP                 0x000U
#define LM_BLEND_CONST_ALPHA        0x004U
#define LM_BLEND_BG_ALPHA           0x008U
#define LM_BLEND_FG_SRC_SEL_V12     0x004U
#define LM_BLEND_CONST_ALPHA_V12    0x008U
#define LM_SRC_SEL_RESET_V12        0x0000c0c0U
#define LM_BLEND_FG_PIXEL           (2U<<0)
#define LM_BLEND_BG_CONST           BIT(8)
#define LM_BLEND_BG_PIXEL           (2U<<8)
#define LM_BLEND_BG_INV_ALPHA       BIT(10)
#define LM_BLEND_FG_MOD_ALPHA       BIT(3)
#define LM_BLEND_BG_MOD_ALPHA       BIT(11)
#define LM_BLEND_BG_INV_MOD_ALPHA   BIT(12)

#define CTL_TOP                     0x014U
#define CTL_FLUSH                   0x018U
#define CTL_START                   0x01cU
#define CTL_SW_RESET                0x030U
#define CTL_LAYER_EXT_BASE          0x040U
#define CTL_LAYER_EXT2_BASE         0x070U
#define CTL_LAYER_EXT3_BASE         0x0a0U
#define CTL_PREPARE                 0x0d0U
#define CTL_DSC_ACTIVE              0x0e8U
#define CTL_INTF_ACTIVE             0x0f4U
#define CTL_FETCH_PIPE_ACTIVE       0x0fcU
#define CTL_DSC_FLUSH               0x104U
#define CTL_INTF_FLUSH              0x110U
#define CTL_PIPE_ACTIVE             0x12cU
#define CTL_LAYER_ACTIVE            0x130U
#define CTL_INTF_MASTER             0x134U
#define CTL_FLUSH_MASK_CTL          BIT(17)
#define CTL_FLUSH_DSC_GROUP         BIT(22)
#define CTL_FLUSH_INTF_GROUP        BIT(31)

#define PP_DSC_MODE                 0x0a0U
#define PP_DCE_DATA_OUT_SWAP        0x0c8U
#define PP_TEAR_CHECK_EN            0x000U
#define PP_SYNC_CONFIG_VSYNC        0x004U
#define PP_SYNC_CONFIG_HEIGHT       0x008U
#define PP_SYNC_WRCOUNT             0x00cU
#define PP_VSYNC_INIT_VAL           0x010U
#define PP_SYNC_THRESH              0x018U
#define PP_START_POS                0x01cU
#define PP_RD_PTR_IRQ               0x020U
#define PP_AUTOREFRESH_CONFIG       0x030U
/* SDE v10+: shares the offset of the legacy pingpong tear-check START_POS. */
#define PP_PPB_FIFO_SIZE            0x01cU
#define PP_VSYNC_COUNTER_EN         BIT(19)
#define PP_VSYNC_EXTERNAL_TE        BIT(20)

#define DSC_CMN_MAIN_CNF            0x000U
#define DSC_ENC_BASE_EVEN           0x100U
#define DSC_ENC_BASE_ODD            0x200U
#define DSC_CTL_BASE_EVEN           0xf00U
#define DSC_CTL_BASE_ODD            0xf80U
#define DSC_ENC_DF_CTRL             0x000U
#define DSC_MAIN_CONF               0x030U
#define DSC_PICTURE_SIZE            0x034U
#define DSC_SLICE_SIZE              0x038U
#define DSC_MISC_SIZE               0x03cU
#define DSC_HRD_DELAYS              0x040U
#define DSC_RC_SCALE                0x044U
#define DSC_RC_SCALE_INC_DEC        0x048U
#define DSC_RC_OFFSETS_1            0x04cU
#define DSC_RC_OFFSETS_2            0x050U
#define DSC_RC_OFFSETS_3            0x054U
#define DSC_RC_OFFSETS_4            0x058U
#define DSC_FLATNESS_QP             0x05cU
#define DSC_RC_MODEL_SIZE           0x060U
#define DSC_RC_CONFIG               0x064U
#define DSC_RC_BUF_THRESH_0         0x068U
#define DSC_RC_MIN_QP_0             0x078U
#define DSC_RC_MAX_QP_0             0x084U
#define DSC_RC_RANGE_BPG_OFFSETS_0  0x090U
#define DSC_CTL                     0x000U
#define DSC_CFG                     0x004U
#define DSC_4HS_MERGE_EN            0x010U
#define DSC_4HS_MERGE_CFG           0x014U
#define DSC_MODE_SPLIT_PANEL        BIT(0)
#define DSC_MODE_MULTIPLEX          BIT(1)
#define DSC_MODE_VIDEO              BIT(2)

#define INTF_TIMING_ENGINE_EN       0x000U
#define INTF_CONFIG                 0x004U
#define INTF_HSYNC_CTL              0x008U
#define INTF_VSYNC_PERIOD_F0        0x00cU
#define INTF_VSYNC_PULSE_WIDTH_F0   0x014U
#define INTF_DISPLAY_V_START_F0     0x01cU
#define INTF_DISPLAY_V_END_F0       0x024U
#define INTF_ACTIVE_V_START_F0      0x02cU
#define INTF_ACTIVE_V_END_F0        0x034U
#define INTF_DISPLAY_HCTL           0x03cU
#define INTF_ACTIVE_HCTL            0x040U
#define INTF_BORDER_COLOR           0x044U
#define INTF_UNDERFLOW_COLOR        0x048U
#define INTF_HSYNC_SKEW             0x04cU
#define INTF_POLARITY_CTL           0x050U
#define INTF_CONFIG2                0x060U
#define INTF_DISPLAY_DATA_HCTL      0x064U
#define INTF_ACTIVE_DATA_HCTL       0x068U
#define INTF_PANEL_FORMAT           0x090U
#define INTF_FRAME_LINE_COUNT_EN    0x0a8U
#define INTF_FRAME_COUNT            0x0acU
#define INTF_LINE_COUNT             0x0b0U
#define INTF_MUX                    0x25cU
#define INTF_WD_TIMER_CTL            0x230U
#define INTF_WD_TIMER_CTL2           0x234U
#define INTF_WD_TIMER_LOAD           0x238U
#define INTF_TE_SOURCE              0x280U
#define INTF_TE_ENABLE              0x284U
#define INTF_TE_SYNC_CONFIG         0x288U
#define INTF_TE_SYNC_HEIGHT         0x28cU
#define INTF_TE_WRCOUNT             0x290U
#define INTF_TE_INIT                0x294U
#define INTF_TE_THRESHOLD           0x29cU
#define INTF_TE_START               0x2a0U
#define INTF_TE_RDPTR               0x2a4U
#define INTF_TE_AUTOREFRESH         0x2b4U
#define INTF_CFG_ACTIVE_H_EN        BIT(29)
#define INTF_CFG_ACTIVE_V_EN        BIT(30)
#define INTF_CFG2_DATABUS_WIDEN     BIT(0)
#define INTF_CFG2_DATA_HCTL_EN      BIT(4)
#define INTF_CFG2_DCE_DATA_COMPRESS BIT(12)

#define DPU_BGRA8888_FORMAT         0x000237ffU
#define DPU_BGRA8888_UNPACK         0x03020001U
#define DPU_PANEL_RGB888            0x0000213fU
#define DPU_MAX_WIDTH               8192U
#define DPU_MAX_HEIGHT              8192U

struct qcom_dpu_buffer {
	void *cpu;
	gfx_bo *bo;
	const void *scanout_owner;
	dma_addr_t dma;
	size_t size;
	bool direct;
	bool retiring;
};

struct qcom_dpu_scanout {
	struct qcom_dpu_buffer buffers[DPU_MAX_SOURCES];
};

typedef struct dpu_plane_part{
	uint32_t sx,sy,x,y,width,height,stride,format,unpack;
	uint8_t source,stage,mixer,opacity,layer;
	bool pixel_alpha;
}dpu_plane_part;

typedef struct dpu_plane_plan{
	dpu_plane_part parts[DPU_MAX_SOURCES];
	size_t sizes[DPU_MAX_SOURCES],size;
	uint32_t mask;
	uint8_t count,layers;
}dpu_plane_plan;

#define DPU_HANDOFF_SSPP_REGS 18U

/* Scanout state a handoff rebinding replaces, restored on rollback. */
typedef struct qcom_dpu_handoff_saved{
	uint32_t sspp[2][DPU_HANDOFF_SSPP_REGS];
	unsigned int slot;
	size_t size;
	bool multi;
}qcom_dpu_handoff_saved;

typedef struct qcom_dpu_pipe{
	struct qcom_dpu*dpu;
	struct qcom_dpu_pipe*split_peer;
	struct qcom_dpu_pipe*split_owner;
	display_plane plane;
	display_crtc crtc;
	display_encoder*encoder;
	device*output_dev;
	display_timing timing;
	spinlock frame_lock;
	completion frame_done;
	dma_addr_t active_dma;
	size_t active_size;
	struct qcom_dpu_scanout scanout[2];
	struct qcom_dpu_scanout deferred_scanout;
	bool deferred_scanout_valid;
	unsigned int active_slot;
	unsigned int staged_slot;
	unsigned int pending_slot;
	size_t staged_size;
	size_t pending_size;
	uint64_t frame_events;
	uint64_t underruns;
	uint64_t frame_timeouts;
	uint64_t command_kicks;
	uint32_t first_kick_flush;
	uint64_t perf_failures;
	uint64_t frame_start[2];
	uint64_t commit_started,commit_prepared,commit_wait,commit_prepare;
	unsigned int frame_required;
	uint8_t te_source;
	display_dsc_config dsc;
	unsigned intf_id;
	qcom_dpu_intf_type intf_type;
	uint8_t pixels_per_clock;
	bool bound;
	bool mode_on;
	bool firmware_adopted;
	bool firmware_video_compat;
	bool firmware_reject_logged;
	bool firmware_completed;
	bool firmware_fallback;
	/* Video timing is programmed but starts after the first flush. */
	bool timing_engine_pending;
	bool video_mode;
	bool dsc_configured;
	bool dsc_video;
	bool dsc_hw_on;
	bool single_intf_split;
	/* This pipe's SSPP and mixer are staged in its CTL. */
	bool dma_routed;
	bool frame_pending;
	/* A retired frame whose completion the display core has not been told about yet. */
	bool frame_done_undelivered;
	bool commit_nonblocking;
	bool staged_valid;
	bool staged_direct;
	bool scanout_cleanup_pending;
	bool stop_pending;
	bool commit_logged;
	bool frame_logged;
	bool plane_registered;
	bool crtc_registered;
	/* Scans a retained framebuffer; handoff stop leaves it running. */
	bool handoff_bound;
	dpu_plane_plan planes;
	uint32_t source_mask,source_retired,source_flush;
	uint32_t plane_signature;
	bool multi;
	bool planes_fallback_reported;
	bool planes_logged;
}qcom_dpu_pipe;

typedef struct qcom_dpu_tearcheck{
	uint32_t sync_config;
	uint32_t sync_height;
	uint32_t write_count;
	uint32_t vsync_init;
	uint32_t sync_threshold;
	uint32_t start_position;
	uint32_t read_pointer_irq;
}qcom_dpu_tearcheck;

struct qcom_dpu{
	device*dev;
	device *dma_dev;
	qcom_mdss*mdss;
	const qcom_dpu_variant*variant;
	uint8_t*base;
	clk*clocks[QCOM_DISPLAY_MAX_CLOCKS];
	qcom_dpu_pipe pipes[QCOM_DPU_MAX_PIPES];
	struct qcom_dpu_perf *perf;
	struct qcom_dpu_fetch *fetch;
	device_dma_handoff handoff;
	unsigned clock_count;
	unsigned int clocks_enabled;
	unsigned irq;
	unsigned int irq_trace_count;
	uint64_t vsync_rate;
	spinlock irq_lock;
#ifdef CONFIG_FULL_SELFTEST
	void(*test_irq_notify)(struct qcom_dpu*,void*);
	void*test_irq_data;
#endif
	/* A submit cleared a raised frame-done whose interrupt may already be on its way. */
	bool irq_consumed;
	bool irq_registered;
	bool dma_handoff_registered;
	bool clocks_on;
	bool perf_required;
	bool fetch_required;
};

static inline device *dpu_dma_device(qcom_dpu *dpu)
{
	return dpu->dma_dev ?: dpu->dev;
}

extern int dpu_configure_dma(qcom_dpu *dpu, device *mdss_dev);
extern uint32_t dpu_commit_timing;
extern int dpu_unconfigure_dma(qcom_dpu *dpu);

extern const char*const dpu_plane_names[QCOM_DPU_MAX_PIPES];
extern const char*const dpu_crtc_names[QCOM_DPU_MAX_PIPES];
extern const display_plane_ops dpu_plane_ops;
extern const display_crtc_ops dpu_crtc_ops;
extern const display_crtc_handoff_ops dpu_crtc_handoff_ops;
extern bool dpu_firmware_route_valid(qcom_dpu_pipe *pipe);
extern uint32_t dpu_firmware_preserve_mask(const qcom_dpu_variant *variant, uint32_t running,
					  uint32_t panels);
extern int dpu_complete_firmware(qcom_dpu_pipe *pipe);
extern bool dpu_handoff_can_refresh(const qcom_dpu_pipe *pipe);
extern int dpu_handoff_bind(qcom_dpu_pipe *pipe, uint32_t address, uint32_t stride,
			    qcom_dpu_handoff_saved *saved);
extern int dpu_handoff_unbind(qcom_dpu_pipe *pipe, const qcom_dpu_handoff_saved *saved);
extern uint32_t dpu_read(qcom_dpu*dpu,unsigned reg);
extern void dpu_write(qcom_dpu*dpu,unsigned reg,uint32_t value);
extern void dpu_block_write(qcom_dpu*dpu,uint32_t base,unsigned reg,uint32_t value);
extern uint32_t dpu_size(uint32_t width,uint32_t height);
extern unsigned dpu_dsc_id(qcom_dpu_pipe*pipe);
extern unsigned int dpu_pipe_ctl_index(const qcom_dpu_pipe *pipe);
extern unsigned dpu_dsc_initial_lines(const qcom_dpu_pipe*pipe,const display_dsc_config*config);
extern void dpu_dsc_test_set_overflow_hooks(
	bool (*add_overflow)(uint64_t, uint64_t, uint64_t *),
	bool (*mul_overflow)(uint64_t, uint64_t, uint64_t *));
extern int dpu_intf_for_graph_port(
	const qcom_dpu_variant *variant, qcom_dpu_intf_type type,
	unsigned int port, unsigned int stream, uint32_t *intf_id
);
extern uint32_t dpu_ctl_top_config(unsigned intf_id,bool video);
extern int dpu_command_tearcheck_values(const display_timing*mode,uint64_t vsync_rate,qcom_dpu_tearcheck*values);
extern void dpu_dsc_enable(qcom_dpu_pipe*pipe);
extern bool dpu_dsc_firmware_valid(qcom_dpu_pipe*pipe);
extern bool dpu_firmware_value_valid(qcom_dpu_pipe *pipe, const char *field,
	uint32_t offset, uint32_t mask, uint32_t expected);
extern void dpu_dsc_disable(qcom_dpu_pipe*pipe);
extern unsigned dpu_ctl_layer_offset(unsigned lm_id);
extern int dpu_stop_firmware_fetch(const qcom_dpu_variant *v, uint8_t *mdp, uint8_t *vbif, uint32_t running);
/* The VBIF fetch clients dpu_stop_firmware_fetch() halted, for the fetch setup to release. */
extern uint32_t dpu_takeover_halted_xins;
extern void dpu_lm_v12_route(qcom_dpu_pipe*pipe,bool enable);
extern uint32_t dpu_sspp_flush_bit(unsigned id);
extern unsigned dpu_vsync_bit(unsigned intf);
extern bool dpu_irq_handler(unsigned irq,void*arg);
extern int dpu_scanout_stage(qcom_dpu_pipe *pipe, const display_layer_view *layer);
extern int dpu_perf_check_layers(qcom_dpu_pipe *pipe, const display_timing *mode,
	const display_layer_view *layers, size_t count, struct dpu_perf_demand *demand);
extern int dpu_scanout_stage_layers(qcom_dpu_pipe*pipe,const display_layer_view*layers,
	size_t count,const dpu_plane_plan*plan);
extern int dpu_scanout_bind_layers(qcom_dpu_pipe*pipe,const display_layer_view*layers,
	size_t count,const dpu_plane_plan*plan);
extern int dpu_scanout_abort_direct(qcom_dpu_pipe*pipe);
extern int dpu_scanout_defer_slot(qcom_dpu_pipe *pipe, unsigned int slot);
extern int dpu_scanout_release_deferred(qcom_dpu_pipe *pipe);
extern int dpu_planes_check(qcom_dpu_pipe*pipe,const display_timing*mode,
	const display_layer_view*layers,size_t count,dpu_plane_plan*plan,bool reserve);
extern int dpu_planes_commit(qcom_dpu_pipe*pipe,const display_timing*mode,
	const display_layer_view*layers,size_t count);
extern void dpu_planes_program(qcom_dpu_pipe*pipe,const display_timing*mode,
	const struct qcom_dpu_scanout*frame);
extern bool dpu_scanout_present(const qcom_dpu_pipe*pipe);
extern uint32_t dpu_sources_active(qcom_dpu_pipe*pipe,uint32_t mask);
extern uint32_t dpu_sources_flush(qcom_dpu_pipe*pipe,uint32_t mask);
extern void dpu_sources_legacy(qcom_dpu_pipe*pipe);
extern bool dpu_source_available(qcom_dpu*dpu,unsigned index);
extern int dpu_perf_prepare_layers(qcom_dpu_pipe*pipe,const display_timing*mode,
	const display_layer_view*layers,size_t count);
extern int dpu_scanout_release(qcom_dpu_pipe *pipe);
extern const struct dpu_irq_regs *dpu_irq_bank(qcom_dpu *dpu, unsigned int bank);
extern bool dpu_irq_valid(qcom_dpu *dpu, struct dpu_irq irq);
extern struct dpu_irq dpu_frame_irq(qcom_dpu_pipe *pipe);
extern struct dpu_irq dpu_vblank_irq(qcom_dpu_pipe *pipe);
extern struct dpu_irq dpu_underrun_irq(qcom_dpu_pipe *pipe);
extern int dpu_irq_collect(qcom_dpu_pipe *pipe, bool frame_only,
			   uint32_t masks[DPU_IRQ_BANK_COUNT]);
extern void dpu_irq_handoff_from_firmware(qcom_dpu *dpu);
extern void dpu_irq_clear(qcom_dpu *dpu, const uint32_t masks[DPU_IRQ_BANK_COUNT]);
extern bool dpu_irq_raised(qcom_dpu *dpu, const uint32_t masks[DPU_IRQ_BANK_COUNT]);
extern void dpu_irq_update(qcom_dpu *dpu, const uint32_t masks[DPU_IRQ_BANK_COUNT], bool enable);
extern int dpu_parse_te_source(qcom_dpu *dpu, device *output, uint8_t *source);
extern int dpu_command_supported(qcom_dpu_pipe *pipe, uint8_t source);
extern int dpu_te_check(qcom_dpu_pipe *pipe, const display_timing *mode);
extern int dpu_output_bus_configure(qcom_dpu_pipe *pipe, unsigned int pixels_per_clock);
extern int dpu_te_configure(qcom_dpu_pipe *pipe, const display_timing *mode);
extern void dpu_te_disable(qcom_dpu_pipe *pipe);
extern int dpu_perf_init(qcom_dpu *dpu, struct qcom_mdss_bus *bus);
extern int dpu_perf_retire_firmware(qcom_dpu *dpu);
extern int dpu_perf_complete_firmware(qcom_dpu *dpu);
extern int dpu_queue_firmware_fallback_retire(qcom_dpu_pipe *pipe);
extern int dpu_perf_check_firmware(qcom_dpu_pipe *pipe, const display_timing *mode);
extern int dpu_perf_release(qcom_dpu *dpu);
extern bool dpu_perf_manages_clock(qcom_dpu *dpu, clk *clock);
extern bool dpu_perf_busy(qcom_dpu_pipe *pipe);
extern int dpu_perf_check(qcom_dpu_pipe *pipe, const display_timing *mode,
			   const display_layer_view *layer, struct dpu_perf_demand *demand);
extern int dpu_perf_prepare(qcom_dpu_pipe *pipe, const display_timing *mode,
			     const display_layer_view *layer);
extern int dpu_perf_stop(qcom_dpu_pipe *pipe);
extern int dpu_handoff_stop(qcom_dpu *dpu);

#endif
