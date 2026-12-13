/*
 * Copyright (C) 2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: LGPL-3.0-or-later
 * Synopsys DWC3 gadget controller private definitions
 */

#ifndef KERNEL_DRIVERS_USB_DWC3_DWC3_GADGET_GADGET_CONTROLLER_H
#define KERNEL_DRIVERS_USB_DWC3_DWC3_GADGET_GADGET_CONTROLLER_H

#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<stdio.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/mm/mmio.h>
#include<kernel/core/fdt.h>
#include<kernel/core/of.h>
#include<kernel/core/irq.h>
#include<kernel/soc/dma.h>
#include<kernel/soc/dma-handoff.h>
#include<kernel/task/task.h>
#include<kernel/task/sync.h>
#include<kernel/ipc/ipcbus.h>
#include<kernel/usb/usb.h>
#include<platform.h>
#include"../dwc3-gadget.h"

#define DWC3_GCTL                         0xc110U
#define DWC3_GUCTL1                       0xc11cU
#define DWC3_GSNPSID                      0xc120U
#define DWC3_GUCTL                        0xc12cU
#define DWC3_GHWPARAMS0                   0xc140U
#define DWC3_GHWPARAMS1                   0xc144U
#define DWC3_GHWPARAMS3                   0xc14cU
#define DWC3_GHWPARAMS6                   0xc158U
#define DWC3_GHWPARAMS7                   0xc15cU
#define DWC3_GHWPARAMS9                   0xc6e0U
#define DWC3_GUCTL2                       0xc19cU
#define DWC3_GUSB2PHYCFG(n)               (0xc200U+(n)*4U)
#define DWC3_GEVNTADRLO(n)                (0xc400U+(n)*0x10U)
#define DWC3_GEVNTADRHI(n)                (0xc404U+(n)*0x10U)
#define DWC3_GEVNTSIZ(n)                  (0xc408U+(n)*0x10U)
#define DWC3_GEVNTCOUNT(n)                (0xc40cU+(n)*0x10U)
#define DWC3_DCFG                         0xc700U
#define DWC3_DCTL                         0xc704U
#define DWC3_DEVTEN                       0xc708U
#define DWC3_DSTS                         0xc70cU
#define DWC3_DGCMDPAR                     0xc710U
#define DWC3_DGCMD                        0xc714U
#define DWC3_DALEPENA                     0xc720U
#define DWC3_DCFG1                        0xc740U
#define DWC3_DEV_IMOD(n)                   (0xca00U+(n)*4U)
#define DWC3_GTXFIFOSIZ(n)                (0xc300U+(n)*4U)
#define DWC3_DEP_BASE(n)                  (0xc800U+(n)*0x10U)
#define DWC3_DEPCMDPAR2(n)                (DWC3_DEP_BASE(n)+0x00U)
#define DWC3_DEPCMDPAR1(n)                (DWC3_DEP_BASE(n)+0x04U)
#define DWC3_DEPCMDPAR0(n)                (DWC3_DEP_BASE(n)+0x08U)
#define DWC3_DEPCMD(n)                    (DWC3_DEP_BASE(n)+0x0cU)

#define DWC3_GCTL_PRTCAP(v)               (((v)>>12)&3U)
#define DWC3_GCTL_PRTCAP_HOST             1U
#define DWC3_GCTL_PRTCAP_DEVICE           2U
#define DWC3_GSNPSID_MASK                 0xffff0000U
#define DWC3_GHWPARAMS0_MODE_MASK         0x3U
#define DWC3_GHWPARAMS0_MODE_GADGET       0U
#define DWC3_GHWPARAMS0_MODE_HOST         1U
#define DWC3_GHWPARAMS0_MODE_DRD          2U
#define DWC3_GHWPARAMS0_MDWIDTH(v)        (((v)>>8)&0xffU)
#define DWC3_GHWPARAMS0_AWIDTH(v)         (((v)>>24)&0xffU)
#define DWC3_GHWPARAMS3_SSPHY(v)          ((v)&3U)
#define DWC3_GHWPARAMS3_NUM_EPS(v)        (((v)>>12)&0x3fU)
#define DWC3_GHWPARAMS3_NUM_IN_EPS(v)     (((v)>>18)&0x1fU)
#define DWC3_GHWPARAMS6_MDWIDTH(v)        ((v)&(3U<<8))
#define DWC3_GHWPARAMS1_SPRAM(v)          (((v)>>23)&1U)
#define DWC3_GHWPARAMS6_RAM0_DEPTH(v)     (((v)>>16)&0xffffU)
#define DWC3_GHWPARAMS7_RAM2_DEPTH(v)     (((v)>>16)&0xffffU)
#define DWC3_GHWPARAMS7_RAM1_DEPTH(v)     ((v)&0xffffU)
#define DWC3_GHWPARAMS9_DEV_MST           BIT(1)
#define DWC3_GTXFIFOSIZ_TXFDEP(v)         ((v)&0xffffU)
#define DWC3_GTXFIFOSIZ_TXFSTADDR(v)      ((v)&0xffff0000U)

#define DWC3_GEVNTSIZ_INTMASK             BIT(31)
#define DWC3_GEVNTSIZ_SIZE(v)             ((v)&0xffffU)
#define DWC3_GEVNTCOUNT_MASK              0xfffcU
#define DWC3_GEVNTCOUNT_EHB               BIT(31)
#define DWC3_IMOD_INTERVAL                1U

#define DWC3_DCFG_SPEED_MASK              7U
#define DWC3_DCFG_HIGHSPEED               0U
#define DWC3_DCFG_FULLSPEED               BIT(0)
#define DWC3_DCFG_SUPERSPEED              4U
#define DWC3_DCFG_SUPERSPEED_PLUS         5U
#define DWC3_DCFG_DEVADDR_MASK            (0x7fU<<3)
#define DWC3_DCFG_DEVADDR(v)              (((v)&0x7fU)<<3)
#define DWC3_DCFG_NUMP_MASK               (0x1fU<<17)
#define DWC3_DCFG_NUMP(v)                 (((v)&0x1fU)<<17)
#define DWC3_DCFG_LPM_CAP                 BIT(22)
#define DWC3_DCTL_HIRD_THRES_MASK         (0x1fU << 24)
#define DWC3_DCTL_HIRD_THRES(v)           (((v) & 0x1fU) << 24)
#define DWC3_DCTL_NYET_THRES_MASK         (0xfU << 20)
#define DWC3_DCTL_NYET_THRES(v)           (((v) & 0xfU) << 20)
#define DWC3_DCTL_L1_HIBER_EN             BIT(18)
#define DWC3_DCFG_IGNSTRMPP               BIT(23)
#define DWC3_DCFG1_DIS_MST_ENH            BIT(1)

#define DWC3_DCTL_RUN_STOP                BIT(31)
#define DWC3_DCTL_TSTCTRL_MASK            (0xfU<<1)
#define DWC3_DCTL_TSTCTRL(v)              (((v)&0xfU)<<1)
#define DWC3_DCTL_ULSTCHNGREQ_MASK         (0xfU<<5)
#define DWC3_DCTL_ULSTCHNGREQ(v)           (((v)&0xfU)<<5)
#define DWC3_DCTL_INITU2ENA               BIT(12)
#define DWC3_DCTL_CSFTRST                 BIT(30)
#define DWC3_DCTL_ACCEPTU2ENA             BIT(11)
#define DWC3_DCTL_INITU1ENA               BIT(10)
#define DWC3_DCTL_ACCEPTU1ENA             BIT(9)

#define DWC3_DSTS_DEVCTRLHLT              BIT(22)
#define DWC3_DSTS_USBLNKST(v)             (((v)>>18)&0xfU)
#define DWC3_DSTS_SOFFN(v)                (((v)>>3)&0x3fffU)
#define DWC3_DSTS_CONNECTSPD(v)            ((v)&7U)
#define DWC3_DSTS_HIGHSPEED               0U
#define DWC3_DSTS_FULLSPEED               1U
#define DWC3_DSTS_SUPERSPEED              4U
#define DWC3_DSTS_SUPERSPEED_PLUS         5U

#define DWC3_DEVTEN_DISCONNECT            BIT(0)
#define DWC3_DEVTEN_RESET                 BIT(1)
#define DWC3_DEVTEN_CONNECT_DONE          BIT(2)
#define DWC3_DEVTEN_LINK_STATUS           BIT(3)
#define DWC3_DEVTEN_WAKEUP                BIT(4)
#define DWC3_DEVTEN_SUSPEND               BIT(6)
#define DWC3_DEVTEN_ERRATIC               BIT(9)
#define DWC3_DEVTEN_COMMAND               BIT(10)
#define DWC3_DEVTEN_OVERFLOW              BIT(11)

#define DWC3_DEPCMD_PARAM(v)              (((v)&0xffffU)<<16)
#define DWC3_DEPCMD_GET_RSC_IDX(v)        (((v)>>16)&0x7fU)
#define DWC3_DEPCMD_STATUS(v)             (((v)>>12)&0xfU)
#define DWC3_DEPCMD_HIPRI_FORCERM         BIT(11)
#define DWC3_DEPCMD_CLEARPENDIN           BIT(11)
#define DWC3_DEPCMD_CMDACT                BIT(10)
#define DWC3_DEPCMD_CMDIOC                BIT(8)
#define DWC3_DEPCMD_SETEPCONFIG           0x01U
#define DWC3_DEPCMD_SETTRANSFRESOURCE     0x02U
#define DWC3_DEPCMD_SETSTALL              0x04U
#define DWC3_DEPCMD_CLEARSTALL            0x05U
#define DWC3_DEPCMD_STARTTRANSFER         0x06U
#define DWC3_DEPCMD_UPDATETRANSFER        0x07U
#define DWC3_DEPCMD_ENDTRANSFER           0x08U
#define DWC3_DEPCMD_DEPSTARTCFG           0x09U

#define DWC3_DEPCFG_EP_TYPE(v)            (((v)&3U)<<1)
#define DWC3_DEPCFG_MAX_PACKET(v)         (((v)&0x7ffU)<<3)
#define DWC3_DEPCFG_FIFO_NUMBER(v)        (((v)&0x1fU)<<17)
#define DWC3_DEPCFG_BURST_SIZE(v)         (((v)&0xfU)<<22)
#define DWC3_DEPCFG_ACTION_INIT           0U
#define DWC3_DEPCFG_ACTION_MODIFY         (2U<<30)
#define DWC3_DEPCFG_XFER_COMPLETE_EN      BIT(8)
#define DWC3_DEPCFG_XFER_IN_PROGRESS_EN   BIT(9)
#define DWC3_DEPCFG_XFER_NOT_READY_EN     BIT(10)
#define DWC3_DEPCFG_STREAM_EVENT_EN       BIT(13)
#define DWC3_DEPCFG_BINTERVAL_M1(v)       (((v)&0xffU)<<16)
#define DWC3_DEPCFG_STREAM_CAPABLE        BIT(24)
#define DWC3_DEPCFG_EP_NUMBER(v)          (((v)&0x1fU)<<25)
#define DWC3_DEPXFERCFG_NUM_XFER_RES(v)   ((v)&0xffffU)
#define DWC3_DALEPENA_EP(v)               BIT(v)

#define DWC3_DGCMD_CMDACT                 BIT(10)
#define DWC3_DGCMD_STATUS(v)              (((v)>>12)&0xfU)
#define DWC3_DGCMD_SET_PERIODIC_PAR       0x02U
#define DWC3_DGCMD_SELECTED_FIFO_FLUSH    0x09U
#define DWC3_DGCMD_ALL_FIFO_FLUSH         0x0aU
#define DWC3_DGCMD_FIFO_NUMBER(v)         ((v)&0x1fU)
#define DWC3_DGCMD_TX_FIFO                BIT(5)

#define DWC3_GUSB2PHYCFG_SUSPHY           BIT(6)
#define DWC3_GUSB2PHYCFG_ENBLSLPM         BIT(8)
#define DWC3_GUCTL2_RST_ACTBITLATER       BIT(14)

#define DWC3_TRB_SIZE_MASK                0x00ffffffU
#define DWC3_TRB_SIZE_PCM1(v)             (((v)&3U)<<24)
#define DWC3_TRB_SIZE_STATUS(v)           (((v)>>28)&0xfU)
#define DWC3_TRBSTS_OK                    0U
#define DWC3_TRBSTS_MISSED_ISOC           1U
#define DWC3_TRBSTS_SETUP_PENDING         2U
#define DWC3_TRB_CTRL_HWO                 BIT(0)
#define DWC3_TRB_CTRL_LST                 BIT(1)
#define DWC3_TRB_CTRL_CHN                 BIT(2)
#define DWC3_TRB_CTRL_CSP                 BIT(3)
#define DWC3_TRB_CTRL_TRBCTL(v)           (((v)&0x3fU)<<4)
#define DWC3_TRB_CTRL_ISP_IMI             BIT(10)
#define DWC3_TRB_CTRL_IOC                 BIT(11)
#define DWC3_TRB_CTRL_SID_SOFN(v)         (((v)&0xffffU)<<14)
#define DWC3_TRBCTL_NORMAL                DWC3_TRB_CTRL_TRBCTL(1)
#define DWC3_TRBCTL_CONTROL_SETUP         DWC3_TRB_CTRL_TRBCTL(2)
#define DWC3_TRBCTL_CONTROL_STATUS2       DWC3_TRB_CTRL_TRBCTL(3)
#define DWC3_TRBCTL_CONTROL_STATUS3       DWC3_TRB_CTRL_TRBCTL(4)
#define DWC3_TRBCTL_CONTROL_DATA          DWC3_TRB_CTRL_TRBCTL(5)
#define DWC3_TRBCTL_ISOCHRONOUS_FIRST     DWC3_TRB_CTRL_TRBCTL(6)
#define DWC3_TRBCTL_ISOCHRONOUS           DWC3_TRB_CTRL_TRBCTL(7)
#define DWC3_TRBCTL_LINK                  DWC3_TRB_CTRL_TRBCTL(8)

#define DWC3_DEPEVT_XFERCOMPLETE          0x01U
#define DWC3_DEPEVT_XFERINPROGRESS        0x02U
#define DWC3_DEPEVT_XFERNOTREADY          0x03U
#define DWC3_DEPEVT_RXTXFIFOEVT           0x04U
#define DWC3_DEPEVT_STREAMEVT             0x06U
#define DWC3_DEPEVT_EPCMDCMPLT            0x07U
#define DWC3_DEPEVT_STATUS_BUSERR         BIT(0)
#define DWC3_DEPEVT_STATUS_SHORT          BIT(1)
#define DWC3_DEPEVT_STATUS_IOC            BIT(2)
#define DWC3_DEPEVT_STATUS_MISSED_ISOC    BIT(3)
#define DWC3_DEPEVT_CTRL_DATA             1U
#define DWC3_DEPEVT_CTRL_STATUS           2U
#define DWC3_DEPEVT_STREAM_FOUND          1U
#define DWC3_DEPEVT_STREAM_NOTFOUND       2U

#define DWC3_DEVICE_EVENT_DISCONNECT      0U
#define DWC3_DEVICE_EVENT_RESET           1U
#define DWC3_DEVICE_EVENT_CONNECT_DONE    2U
#define DWC3_DEVICE_EVENT_LINK_STATUS     3U
#define DWC3_DEVICE_EVENT_WAKEUP          4U
#define DWC3_DEVICE_EVENT_HIBER_REQ       5U
#define DWC3_DEVICE_EVENT_SUSPEND         6U
#define DWC3_DEVICE_EVENT_SOF             7U
#define DWC3_DEVICE_EVENT_ERRATIC         9U
#define DWC3_DEVICE_EVENT_CMD_CMPL        10U
#define DWC3_DEVICE_EVENT_OVERFLOW        11U

#define DWC3_LINK_STATE_U0                0x00U
#define DWC3_LINK_STATE_U1                0x01U
#define DWC3_LINK_STATE_U2                0x02U
#define DWC3_LINK_STATE_U3                0x03U
#define DWC3_LINK_STATE_RX_DET            0x05U
#define DWC3_LINK_STATE_SS_INACTIVE       0x06U
#define DWC3_LINK_STATE_POLLING           0x07U
#define DWC3_LINK_STATE_COMPLIANCE        0x0aU
#define DWC3_LINK_STATE_RECOVERY          0x08U
#define DWC3_LINK_STATE_RESET             0x0eU
#define DWC3_LINK_STATE_RESUME            0x0fU

#define DWC3_MAX_ENDPOINTS                32U
#define DWC3_TRB_COUNT                    256U
#define DWC3_TRB_USABLE                   (DWC3_TRB_COUNT-1U)
#define DWC3_TRB_ALIGNMENT                16U
#define DWC3_EVENT_BUFFER_SIZE            4096U
#define DWC3_SETUP_BUFFER_SIZE            512U
#define DWC3_SETUP_RESPONSE_OFFSET        64U
#define DWC3_BOUNCE_SIZE                  1024U
#define DWC3_COMMAND_RETRIES              5000U
#define DWC3_COMMAND_LOG_LIMIT            4U
#define DWC3_COMMAND_LOG_INTERVAL         100U
#define DWC3_RUN_STOP_TIMEOUT_US          2000U

typedef struct dwc3_trb{
	uint32_t bpl;
	uint32_t bph;
	uint32_t size;
	uint32_t ctrl;
}cdecl_attr_packed __attribute__((aligned(4))) dwc3_trb;

typedef enum dwc3_ep0_state{
	DWC3_EP0_UNCONNECTED,
	DWC3_EP0_SETUP,
	DWC3_EP0_DATA,
	DWC3_EP0_STATUS,
}dwc3_ep0_state;

typedef struct dwc3_ep dwc3_ep;
typedef struct dwc3_request dwc3_request;

extern bool dwc3_finite_transfer(uint8_t type, bool streams);

typedef struct dwc3_setup_result{
	size_t response_length;
	bool internal;
	bool receive_sel;
	bool dispatch;
}dwc3_setup_result;

typedef struct dwc3_command_failure{
	uint32_t command;
	uint32_t parameter0;
	uint32_t parameter1;
	uint32_t parameter2;
	uint32_t command_register;
	uint32_t dctl;
	uint32_t dsts;
	uint32_t gctl;
	uint32_t usb2phycfg;
	uint32_t guctl;
	uint32_t guctl1;
	uint32_t guctl2;
	uint8_t endpoint;
	int status;
	bool valid;
}dwc3_command_failure;

struct dwc3_request{
	usb_request request;
	dwc3_ep*dep;
	dwc3_request*next;
	dwc3_request*complete_next;
	dwc3_request*deferred_next;
	void*dma_bounce;
	uintptr_t bounce_source;
	dma_addr_t bounce_dma;
	size_t bounce_size;
	size_t transfer_length;
	unsigned data_trbs;
	unsigned total_trbs;
	unsigned first_trb;
	int completion_status;
	bool direction_in;
	bool mapped_owned;
	bool using_bounce;
	bool dma_deferred;
	bool dma_retiring;
	bool retiring_bounce;
	bool started;
};

struct dwc3_ep{
	usb_ep ep;
	struct dwc3_gadget*gadget;
	dwc3_trb*trbs;
	dma_addr_t trbs_dma;
	dwc3_request*pending_head;
	dwc3_request*pending_tail;
	dwc3_request*active;
	char name[24];
	uint16_t desired_packet;
	uint8_t physical;
	uint8_t type;
	uint8_t desired_burst;
	uint8_t desired_mult;
	unsigned interval;
	unsigned stream_bits;
	unsigned resource_index;
	unsigned next_trb;
	unsigned frame_number;
	bool direction_in;
	bool configured;
	bool hw_enabled;
	bool transfer_started;
	bool transfer_fault;
	bool restart_pending;
	bool resource_allocated;
	bool stream_capable;
	bool not_ready;
	bool fifo_resized;
};

struct dwc3_gadget{
	device*dev;
	device*dma_dev;
	device_dma_handoff handoff;
	struct dwc3_gadget*handoff_next;
	uint8_t*base;
	void(*write_reg)(struct dwc3_gadget*g,unsigned offset,uint32_t value);
	size_t length;
	usb_gadget gadget;
	dwc3_ep eps[DWC3_MAX_ENDPOINTS];
	char name[USB_NAME_SIZE];
	spinlock lock;
	spinlock event_lock;
	uint32_t snpsid;
	uint32_t revision;
	uint32_t hwparams0;
	uint32_t hwparams1;
	uint32_t hwparams3;
	uint32_t hwparams6;
	uint32_t hwparams7;
	unsigned num_eps;
	unsigned num_in_eps;
	unsigned address_width;
	unsigned last_fifo_depth;
	unsigned fifo_resized;
	bool event_fault;
	bool tx_fifo_resize;
	usb_speed hardware_max_speed;

	uint8_t*event_buffer;
	uint8_t*event_cache;
	dma_addr_t event_dma;
	unsigned event_pos;
	unsigned event_count;
	unsigned event_overflow;
	unsigned expected_event_overflow;
	unsigned event_trace_count;
	unsigned setup_trace_count;
	unsigned stale_setup_count;
	uint64_t irq_count;
	uint64_t event_count_total;
	uint64_t request_completion_count;
	uint64_t bounce_bytes;
	uint64_t bounce_transfers;
	uint64_t bulk_completions[2];
	uint64_t bulk_map_failures[2];
	uint64_t bulk_bounces[2];
	ipcbus_kproperty*counters_property;
	char counters_path[IPCBUS_PATH_MAX];
	dwc3_trb*ep0_trbs;
	dma_addr_t ep0_trbs_dma;
	usb_ctrlrequest*control;
	dma_addr_t control_dma;
	dwc3_trb*endpoint_trb_pool;
	dma_addr_t endpoint_trb_pool_dma;
	size_t endpoint_trb_pool_size;
	usb_ctrlrequest*setup_request;
	dma_addr_t setup_request_dma;
	uint8_t*setup_buffer;
	uint8_t*bounce;
	dma_addr_t setup_dma;
	dma_addr_t bounce_dma;

	unsigned irq;
	irq_type irq_type;
	completion event_ready;
	task*event_worker;
	dwc3_ep0_state ep0_state;
	dwc3_request*ep0_request;
	dwc3_request*dma_deferred;
	size_t ep0_host_length;
	size_t ep0_internal_length;
	uint16_t isoch_delay;
	uint8_t link_state;
	uint8_t pending_test_mode;
	uint8_t protocol_halt_address;
	unsigned setup_generation;
	dwc3_command_failure command_failure;
	unsigned command_log_count;
	unsigned command_log_suppressed;
	bool irq_registered;
	bool event_pending;
	bool event_stopping;
	bool active;
	bool activating;
	bool stopping;
	/* Left to a boot debugger: the handoff leaves the controller alone. */
	bool yielded;
	bool destroying;
	bool bound;
	bool pullup_wanted;
	bool running;
	bool needs_restart;
	bool connected;
	bool suspended;
	bool vbus_active;
	bool vbus_reported;
	bool disconnecting;
	bool ss_fallback;
	uint64_t ss_training_started;
	bool ep0_expect_in;
	bool ep0_three_stage;
	bool ep0_delayed_status;
	bool ep0_completing_delayed;
	bool ep0_internal;
	bool ep0_internal_out;
	bool protocol_halt;
	bool protocol_halt_value;
	bool pending_test_mode_valid;
	bool dis_u1_entry;
	bool dis_u2_entry;
	bool usb2_lpm_disabled;
	bool dis_metastability;
	bool dis_enblslpm;
	bool dis_u2_susphy;
	bool mst_capable;
	bool command_fault;
	bool command_recovering;
	bool command_recovery_failed;
};

extern const usb_ep_ops dwc3_ep_ops;
extern const usb_ep_ops dwc3_ep0_ops;
extern const usb_gadget_ops dwc3_gadget_ops;

extern bool dwc3_offset_valid(const dwc3_gadget*g,unsigned offset);
extern uint32_t dwc3_readl(const dwc3_gadget*g,unsigned offset);
extern bool dwc3_valid_id(uint32_t id);
extern bool dwc3_classic(const dwc3_gadget*g);
extern void dwc3_setup_event_moderation(dwc3_gadget*g);
extern bool dwc3_revision_at_least(const dwc3_gadget*g,uint32_t revision);
extern bool dwc3_gadget_of_bool(device*dev,const char*name);
extern bool dwc3_gadget_qcom_glue(device*dev);
extern void dwc3_clear_tx_fifos_locked(dwc3_gadget*g);
extern int dwc3_resize_tx_fifo_locked(dwc3_ep*ep,const usb_endpoint_descriptor*desc);
extern bool dwc3_dma_fits(const dwc3_gadget*g,dma_addr_t dma,size_t size);
extern uint32_t dwc3_dma_low(dma_addr_t dma);
extern uint32_t dwc3_dma_high(dma_addr_t dma);
extern dwc3_ep*dwc3_ep_from_usb(usb_ep*ep);
extern dwc3_request*dwc3_request_from_usb(usb_request*request);
extern dwc3_gadget*dwc3_from_usb_gadget(usb_gadget*gadget);
extern int dwc3_counters_publish(dwc3_gadget*g);
extern void dwc3_counters_destroy(dwc3_gadget*g);
extern void dwc3_pending_append(dwc3_ep*ep,dwc3_request*request);
extern void dwc3_pending_remove(dwc3_ep*ep,dwc3_request*request);
extern void dwc3_complete_append(dwc3_request**head,dwc3_request**tail,dwc3_request*request,int status,size_t actual);
extern void dwc3_unmap_request(dwc3_gadget*g,dwc3_request*request);
extern int dwc3_free_request_bounce(dwc3_gadget*g,dwc3_request*request);
extern void dwc3_defer_request_dma(dwc3_gadget*g,dwc3_request*request);
extern int dwc3_retry_deferred_dma(dwc3_gadget*g);
extern void dwc3_finish_requests(dwc3_gadget*g,dwc3_request*head);
extern int dwc3_map_request(dwc3_ep*ep,dwc3_request*request,bool direction_in);
extern int dwc3_dep_command_locked(dwc3_ep*ep,uint32_t command,uint32_t parameter0,uint32_t parameter1,uint32_t parameter2);
extern int dwc3_generic_command_locked(dwc3_gadget*g,uint32_t command,uint32_t parameter);
extern void dwc3_report_command_failure(dwc3_gadget*g);
extern void dwc3_report_command_recovery(dwc3_gadget*g,int status,unsigned suppressed);
extern const char*dwc3_dep_command_name(unsigned opcode);
extern const char*dwc3_generic_command_name(unsigned opcode);
extern bool dwc3_failure_log_allowed(dwc3_gadget*g);
extern unsigned dwc3_failure_log_take_suppressed(dwc3_gadget*g);
extern int dwc3_start_configuration_locked(dwc3_gadget*g,unsigned index);
extern void dwc3_init_trb_ring(dwc3_ep*ep);
extern int dwc3_set_transfer_resource_locked(dwc3_ep*ep);
extern int dwc3_hw_enable_ep_locked(dwc3_ep*ep,const usb_endpoint_descriptor*desc,const usb_ss_endpoint_comp_descriptor*comp_desc,uint32_t action);
extern int dwc3_end_transfer_locked(dwc3_ep*ep,bool force);
extern int dwc3_prepare_request_trbs_locked(dwc3_ep*ep,dwc3_request*request,unsigned frame);
extern int dwc3_start_request_locked(dwc3_ep*ep,dwc3_request*request);
extern int dwc3_start_next_locked(dwc3_ep*ep);
extern size_t dwc3_request_actual_locked(dwc3_ep*ep,dwc3_request*request);
extern int dwc3_detach_endpoint_locked(dwc3_ep*ep,int status,dwc3_request**head,dwc3_request**tail);
extern int dwc3_detach_all_locked(dwc3_gadget*g,int status,dwc3_request**head,dwc3_request**tail);
extern int dwc3_detach_non_ep0_locked(dwc3_gadget*g,int status,dwc3_request**head,dwc3_request**tail);
extern void dwc3_force_detach_all_locked(dwc3_gadget*g,dwc3_request**head,dwc3_request**tail);
extern void dwc3_kick_pending_locked(dwc3_ep*ep,dwc3_request**head,dwc3_request**tail);
extern int dwc3_validate_endpoint_config(dwc3_ep*ep,const usb_endpoint_descriptor*desc,const usb_ss_endpoint_comp_descriptor*comp_desc);
extern void dwc3_cache_endpoint_config(dwc3_ep*ep,const usb_endpoint_descriptor*desc,const usb_ss_endpoint_comp_descriptor*comp_desc);
extern int dwc3_ep_enable_op(usb_ep*usb_ep,const usb_endpoint_descriptor*desc,const usb_ss_endpoint_comp_descriptor*comp_desc);
extern int dwc3_ep_disable_op(usb_ep*usb_ep);
extern usb_request*dwc3_ep_alloc_request_op(usb_ep*usb_ep);
extern void dwc3_ep_free_request_op(usb_ep*usb_ep,usb_request*usb_request);
extern int dwc3_ep0_arm_setup_locked(dwc3_gadget*g);
extern size_t dwc3_ep0_request_actual_locked(dwc3_gadget*g,dwc3_request*request);
extern int dwc3_ep0_prepare_data_locked(dwc3_gadget*g,dwc3_request*request,bool internal);
extern int dwc3_ep0_prepare_data_trbs_locked(
	dwc3_gadget*g,dwc3_request*request,bool internal,
	bool direction_in,size_t length,dma_addr_t dma
);
extern bool dwc3_ep0_status_direction(const dwc3_gadget*g);
extern int dwc3_ep0_start_status_locked(dwc3_gadget*g);
extern int dwc3_ep0_cancel_request_locked(dwc3_gadget*g,int status,dwc3_request**head,dwc3_request**tail);
extern int dwc3_ep0_stall_and_restart_locked(dwc3_gadget*g,dwc3_request**head,dwc3_request**tail);
extern int dwc3_ep0_reset_locked(dwc3_gadget*g,bool preserve_setup,dwc3_request**head,dwc3_request**tail);
extern int dwc3_ep0_handle_special_locked(dwc3_gadget*g,const usb_ctrlrequest*control,dwc3_setup_result*result);
extern void dwc3_device_event(dwc3_gadget*g,unsigned event,unsigned info);
extern bool dwc3_irq_handler(unsigned irq,void*arg);
extern int dwc3_start_event_worker(dwc3_gadget*g);
extern int dwc3_stop_event_worker(dwc3_gadget*g);
extern int dwc3_quiesce_locked(dwc3_gadget*g,uintn_t*flags);
extern int dwc3_run_stop_locked(dwc3_gadget*g,bool run);
extern int dwc3_sync_speed_locked(dwc3_gadget*g,usb_speed speed);
extern int dwc3_rearm_superspeed_locked(dwc3_gadget*g);
extern uint32_t dwc3_event_enable_mask(const dwc3_gadget*g);
extern void dwc3_program_dcfg_locked(dwc3_gadget*g);
extern usb_speed dwc3_parse_maximum_speed(dwc3_gadget *g);
extern usb_speed dwc3_maximum_speed(dwc3_gadget *g);
extern void dwc3_program_lpm_locked(dwc3_gadget *g);
extern int dwc3_configure_endpoints_locked(dwc3_gadget*g);
extern int dwc3_recover_command_engine_locked(dwc3_gadget*g,dwc3_request**head,dwc3_request**tail);
extern void dwc3_free_resources(dwc3_gadget*g);
extern int dwc3_gadget_handoff_register(dwc3_gadget*g);
extern int dwc3_gadget_handoff_unregister(dwc3_gadget*g);

#endif
