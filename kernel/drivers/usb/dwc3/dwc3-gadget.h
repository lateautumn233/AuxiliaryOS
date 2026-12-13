/*
 * Copyright (C) 2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: LGPL-3.0-or-later
 * Synopsys DWC3 device-controller integration
 */

#ifndef KERNEL_DRIVERS_USB_DWC3_GADGET_H
#define KERNEL_DRIVERS_USB_DWC3_GADGET_H

#include<defines.h>
#include<stdint.h>
#include<kernel/core/driver.h>

typedef struct dwc3_gadget dwc3_gadget;

/* The caller owns the MMIO mapping and the surrounding clock/reset/PHY state. */
extern dwc3_gadget*dwc3_gadget_create(device*dev,void*base,size_t length);
void dwc3_writel(dwc3_gadget *gadget, unsigned int offset, uint32_t value);
extern int dwc3_gadget_activate(dwc3_gadget*gadget);
extern int dwc3_gadget_activate_retrain(dwc3_gadget*gadget,bool retrain);
extern int dwc3_gadget_deactivate(dwc3_gadget*gadget);
extern int dwc3_gadget_destroy(dwc3_gadget*gadget);
/* Device owning the gadget's DMA buffers; its handoff participant is registered. */
extern device*dwc3_gadget_dma_device(const dwc3_gadget*gadget);
/* Marks a deactivated controller as taken over by a boot debugger, which the machine handoff then leaves alone. */
extern void dwc3_gadget_set_yielded(dwc3_gadget*gadget,bool yielded);
/* Restores a valid TX FIFO allocation for EP1 IN before yielding DWC3 to a boot debugger. */
extern void dwc3_gadget_prepare_debug_fifos(dwc3_gadget*gadget);
/* Halts DWC3 DMA in its current port role; MMIO only, safe with tasks frozen. */
extern int dwc3_handoff_halt(void*base,size_t length);

#endif
