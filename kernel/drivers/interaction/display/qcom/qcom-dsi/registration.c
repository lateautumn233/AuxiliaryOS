/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Qualcomm MSM MIPI-DSI device registration and component lifetime. */

#define TAG "qcom-dsi"
#include"qcom-dsi-host.h"
#include"../../bridge/novatek-vis.h"
#include<errno.h>
#include<limits.h>
#include<kernel/core/driver.h>
#include<kernel/core/initdata.h>
#include<kernel/core/irq.h>
#include<kernel/core/log.h>
#include<kernel/core/of.h>
#include<kernel/soc/dma.h>
#include<kernel/task/task.h>
#include<kernel/soc/iommu.h>

#define DSI_PANEL_WAIT_MS 5000U
#define DSI_FLUSH_WAIT_MS 1000U

static int dsi_unregister_locked(qcom_dsi *d)
{
	int r;

	if (dsi_panel_owns_link(d))
		return EBUSY;
	d->retiring = true;
	r = dsi_power_off_pair_locked(d, dsi_bond_peer_get(d));
	if (r)
		return r;
	dsi_bond_disconnect(d);
	if (d->dpu_bound) {
		r = qcom_dpu_unbind_output(d->dpu, d->dev, &d->encoder);
		if (r)
			return r;
		d->dpu_bound = false;
	}
	if (d->connector_registered) {
		r = display_connector_unregister(&d->connector);
		if (r)
			return r;
		d->connector_registered = false;
	}
	if (d->bridge_registered) {
		r = display_bridge_unregister(&d->bridge);
		if (r)
			return r;
		d->bridge_registered = false;
		d->host.bridge = NULL;
	}
	if (d->encoder_registered) {
		r = display_encoder_unregister(&d->encoder);
		if (r)
			return r;
		d->encoder_registered = false;
	}
	if (d->host_registered) {
		r = display_mipi_dsi_host_unregister(&d->host);
		if (r)
			return r;
		d->host_registered = false;
	}
	if (d->irq_enabled) {
		irq_disable(d->irq);
		d->irq_enabled = false;
	}
	if (d->irq_registered) {
		r = irq_unregister_handler(d->irq, dsi_irq_handler, d);
		if (r)
			return r;
		d->irq_registered = false;
	}
	return 0;
}

static int dsi_unregister_components(qcom_dsi *d)
{
	bool restore_irq = false;
	int r;

	if (unlikely(!d))
		return EINVAL;
	r = dsi_bond_remove_check(d);
	if (r)
		return r;
	if (d->output_initialized) {
		if (d->irq_enabled) {
			irq_disable(d->irq);
			d->irq_enabled = false;
			restore_irq = true;
		}
		r = display_output_deinit(&d->output);
		if (r) {
			if (restore_irq) {
				irq_enable(d->irq);
				d->irq_enabled = true;
			}
			return r;
		}
		r = dsi_link_lock();
		if (r)
			return r;
		d->output_initialized = false;
		dsi_link_unlock();
	}
	if (dsi_panel_owns_link(d)) {
		r = dsi_bridge_cleanup(d);
		if (r)
			return r;
	}
	/* Output deinit may invoke panel transfers and must precede this lock. */
	r = dsi_downstream_backlight_release(d);
	if (r)
		return r;
	r = dsi_link_lock();
	if (r)
		return r;
	r = dsi_unregister_locked(d);
	dsi_link_unlock();
	return r;
}

static int dsi_output_start(qcom_dsi*d);

/*
 * The host itself reads memory only while a command is sent; the video
 * stream comes from the DPU, which hands its own scanout over. Leave the link
 * up for the next owner, but with no interrupt enabled or latched for a
 * handler it does not have.
 */
static int dsi_dma_handoff_stop(device*dev){
	qcom_dsi*d=dev?dev->data:NULL;
	if(!d||!d->powered)return 0;
	if(d->transfer_active)return EBUSY;
	dsi_write(d,DSI_INTR_CTRL,dsi_read(d,DSI_INTR_CTRL)&DSI_IRQ_STATUS_ALL);
	return 0;
}

static int qcom_dsi_probe(device *dev)
{
	qcom_dsi *d;
	display_safe_area downstream_safe_area;
	device_mem *resource;
	of_node peer_node;
	qcom_dsi *peer;
	const char *stage = "resources";
	irq_type type;
	unsigned irq;
	int cleanup;
	int r;
	if (!dev || !dev->data || !dev->of.match || !dev->of.match->data || !dev->res)
		return ENODEV;
	d = dev->data;
	d->variant = dev->of.match->data;
	resource = dev->res;
	if (resource->length > SIZE_MAX ||
	    resource->length < DSI_VERSION + DSI_6G_REG_SHIFT + sizeof(uint32_t))
		return ENODEV;
	d->dev = dev;
	if((r=dma_set_mask_and_coherent(dev,UINT32_MAX))!=0)return r;
	d->raw_base=(uint8_t*)(uintptr_t)resource->base;
	d->raw_length=(size_t)resource->length;
	d->tx_dma=UINT64_MAX;
	d->format=0;
	d->mode_flags=MIPI_DSI_MODE_VIDEO|MIPI_DSI_MODE_VIDEO_SYNC_PULSE;
	d->dma_trigger=DSI_TRIG_DMA_SW;
	d->channel=0;
	d->bonded=dsi_property_present(&dev->of,"qcom,dual-dsi-mode");
	d->bond_master=dsi_property_present(&dev->of,"qcom,master-dsi");
	d->sync_dual = dsi_property_present(&dev->of, "qcom,sync-dual-dsi");
	if ((d->bond_master || d->sync_dual) && !d->bonded)
		return EINVAL;
	if (!novatek_vis_display_ready(of_node_get_fdt(&dev->of)))
		return EPROBE_DEFER;
	if(d->variant->downstream&&(r=dsi_downstream_resolve(d))!=0){
		if(r!=ENODEV&&r!=EPROBE_DEFER)
			dev_err(dev,"cannot resolve the downstream display: %s",strerror(r));
		return r;
	}
	spinlock_init(&d->irq_lock);
	completion_init(&d->transfer_done,"qcom-dsi-command");
	if(d->downstream&&!d->downstream_active)return 0;
	d->mdss = qcom_mdss_from_child(dev);
	if (!d->mdss)
		return EPROBE_DEFER;
	d->dpu = qcom_dpu_from_mdss(d->mdss);
	if (!d->dpu)
		return EPROBE_DEFER;
	if(!d->bonded||d->bond_master){
		d->pipeline=qcom_mdss_pipeline(d->mdss);
		if(!d->pipeline)return EPROBE_DEFER;
	}
	if((r=dsi_acquire_resources(d))!=0)goto fail_resources;
	if((r=of_irq_get(&dev->of,0,&irq,&type))!=0)goto fail_resources;
	r = dsi_alloc_command_buffer(d);
	if (r)
		goto fail_resources;
	r = device_dma_handoff_register_after(&d->handoff, dev, dsi_dma_handoff_stop,
					      qcom_dpu_dma_handoff(d->dpu));
	if (r)
		goto fail_resources;
	d->dma_handoff_registered=true;
	if((r=irq_register(irq,dsi_irq_handler,d,"qcom-dsi"))!=0)goto fail_resources;
	d->irq=irq;
	d->irq_registered=true;
	if(type!=IRQ_TYPE_NONE&&(r=irq_set_type(irq,type))!=0&&r!=ENOTSUP)goto fail_components;
	dsi_write(d,DSI_INTR_CTRL,UINT32_MAX);
	dsi_write(d,DSI_INTR_CTRL,DSI_IRQ_MASK_ERROR);
	irq_enable(irq);
	d->irq_enabled=true;
	d->host=(display_mipi_dsi_host){
		.dev=dev,
		.ops=&qcom_dsi_host_ops,
		.private=d,
	};
	if((r=display_mipi_dsi_host_register(&d->host))!=0)goto fail_components;
	d->host_registered=true;
	if(d->bonded&&!d->bond_master){
		dev_info(dev,"%s bonded DSI slave host, version 0x%08x, IRQ %u",d->variant->name,d->hw_version,irq);
		/* No panel attaches downstream: this host showing up is what the master waits for. */
		if(d->downstream&&!dsi_resolve_bond(d,&peer))dsi_output_kick(peer);
		return 0;
	}
	d->encoder=(display_encoder){
		.dev=dev,
		.name="DSI-1",
		.ops=&qcom_dsi_encoder_ops,
		.type=DISPLAY_ENCODER_DSI,
		.private=d,
	};
	if((r=display_encoder_register(d->pipeline,&d->encoder))!=0)goto fail_components;
	d->encoder_registered=true;
	stage="DPU binding";
	if(d->bonded&&d->downstream){
		uint32_t peer_cell=0;
		if((r=dsi_bond_peer_node(d,&peer_node))!=0)goto fail_components;
		(void)of_read_u32(&peer_node,"cell-index",&peer_cell);
		r=qcom_dpu_bind_bonded_output(
			d->dpu,dev,QCOM_DPU_INTF_DSI,d->downstream_intf_id,peer_cell+1U,&d->encoder,&d->plane,&d->crtc
		);
		if(r)goto fail_components;
	}else if(d->bonded){
		if((r=dsi_bond_peer_node(d,&peer_node))!=0)goto fail_components;
		r=qcom_dpu_bind_bonded_output_graph(
			d->dpu,
			dev,
			&peer_node,
			0,
			QCOM_DPU_INTF_DSI,
			&d->encoder,
			&d->plane,
			&d->crtc
		);
		if(r)goto fail_components;
	}else if(d->downstream){
		r=qcom_dpu_bind_output_topology(
			d->dpu,dev,QCOM_DPU_INTF_DSI,d->downstream_intf_id,d->downstream_mixers,&d->encoder,&d->plane,&d->crtc
		);
		if(r)goto fail_components;
	}else{
		r=qcom_dpu_bind_output_graph(d->dpu,dev,0,QCOM_DPU_INTF_DSI,&d->encoder,&d->plane,&d->crtc);
		if(r)goto fail_components;
	}
	d->dpu_bound=true;
	stage="DPU output mode";
	r=qcom_dpu_configure_output_mode(d->dpu,dev,&d->encoder,!!(d->mode_flags&MIPI_DSI_MODE_VIDEO));
	if(r)goto fail_components;
	if(d->downstream_dsc_valid){
		stage="DPU DSC";
		r=qcom_dpu_configure_output_dsc(d->dpu,dev,&d->encoder,&d->downstream_dsc,!!(d->mode_flags&MIPI_DSI_MODE_VIDEO));
		if(r)goto fail_components;
	}
	stage="output";
	d->bridge=(display_bridge){
		.dev=dev,
		.name="qcom-dsi",
		.ops=&qcom_dsi_bridge_ops,
		.private=d,
	};
	if((r=display_bridge_register(d->pipeline,&d->bridge))!=0)goto fail_components;
	d->bridge_registered=true;
	d->host.bridge=&d->bridge;
	downstream_safe_area=d->connector.safe_area;
	d->connector=(display_connector){
		.dev=dev,
		.name="DSI-1",
		.ops=&qcom_dsi_connector_ops,
		.type=DISPLAY_CONNECTOR_DSI,
		.bridge=&d->bridge,
		.private=d,
	};
	d->connector.safe_area=downstream_safe_area;
	if((r=display_connector_register(d->pipeline,&d->connector))!=0)goto fail_components;
	d->connector_registered=true;
	/*
	 * A bonded master's panel is its own child node, so it can only probe
	 * once this host is started. As Linux binds the DSI component when the
	 * panel attaches, the output then starts from dsi_output_kick().
	 */
	if(d->bonded&&!d->downstream&&!dsi_find_panel(d)){
		d->output_pending=true;
		dev_info(
			dev,"%s DSI%u bonded master host, version 0x%08x, IRQ %u, waiting for the panel",
			d->variant->name,(unsigned)((resource->base>>13)&1U),d->hw_version,irq
		);
		return 0;
	}
	/* Pending first, so a slave host registering meanwhile still finds something to kick. */
	if(d->bonded&&d->downstream){
		d->output_pending=true;
		if(!dsi_resolve_bond(d,&peer))dsi_output_kick(d);
		else dev_info(
			dev,"%s DSI%u bonded master host, version 0x%08x, IRQ %u, waiting for its slave",
			d->variant->name,(unsigned)((resource->base>>13)&1U),d->hw_version,irq
		);
		return 0;
	}
	if((r=dsi_output_start(d))!=0)goto fail_components;
	return 0;
fail_components:
	if(r!=EPROBE_DEFER)dev_err(dev,"%s failed: %s",stage,strerror(r));
	cleanup=dsi_unregister_components(d);
	if(cleanup){
		dev->remove_pending=true;
		return cleanup;
	}
	cleanup = dsi_release_resources(d);
	if (cleanup)
		dev->remove_pending = true;
	return cleanup ? cleanup : r;
fail_resources:
	if(r!=EPROBE_DEFER)dev_err(dev,"%s failed: %s",stage,strerror(r));
	cleanup = dsi_release_resources(d);
	if (cleanup)
		dev->remove_pending = true;
	return cleanup ? cleanup : r;
}

static int dsi_output_start(qcom_dsi*d){
	device*dev=d->dev;
	display_panel*panel;
	screen*output;
	int r;
	/* The panel attaches after the connector exists; it alone knows the active area. */
	if((panel=dsi_find_panel(d))!=NULL){
		d->connector.width_mm=panel->width_mm;
		d->connector.height_mm=panel->height_mm;
		d->connector.safe_area=panel->safe_area;
	}else dsi_downstream_physical_size(d,&d->connector.width_mm,&d->connector.height_mm);
	r=display_output_init(
		&d->output,
		dev,
		d->pipeline,
		d->plane,
		d->crtc,
		&d->encoder,
		&d->connector,
		NULL,
		0
	);
	if(r)return r;
	d->output_initialized=true;
	r=qcom_dsi_refresh_init(d);
	if(r&&r!=ENOTSUP&&r!=ENOENT)return r;
	if(!(output=display_get_screen(dev)))r=ENODEV;
	else{
		/* The boot logo may be flushing this screen already, which takes up to a frame. */
		for(unsigned waited=0;;waited++){
			r=screen_flush(output);
			if(r!=EBUSY||!sched_is_enabled()||waited>=DSI_FLUSH_WAIT_MS)break;
			msleep(1);
		}
		display_put_screen(output);
	}
	if(r!=0){
		dev_warn(dev,"initial display flush failed: %s",strerror(r));
		return r;
	}
	dev_info(
		dev,
		"%s DSI%u %s%s host, version 0x%08x, IRQ %u",
		d->variant->name,
		(unsigned)((dev->res->base>>13)&1U),
		d->is_6g?"6G":"v2",
		d->bonded?" bonded master":"",
		d->hw_version,
		d->irq
	);
	return 0;
}

static int dsi_output_worker(void*arg){
	qcom_dsi*d=arg;
	qcom_dsi*peer=NULL;
	int r=ETIMEDOUT;
	/* The panel registers right after attaching both hosts. */
	for(unsigned waited=0;waited<DSI_PANEL_WAIT_MS;waited+=10U){
		if(__atomic_load_n(&d->retiring,__ATOMIC_ACQUIRE)){
			r=ENODEV;
			break;
		}
		if((d->downstream||dsi_find_panel(d))&&!dsi_resolve_bond(d,&peer)&&peer->attached){
			r=0;
			break;
		}
		task_msleep(10);
	}
	if(!r)r=dsi_output_start(d);
	if(r)dev_warn(d->dev,"panel output start failed: %s",strerror(r));
	else d->output_pending=false;
	d->output_worker=false;
	return r;
}

void dsi_output_kick(qcom_dsi*d){
	task*worker;
	if(!d||!d->output_pending||d->output_worker)return;
	d->output_worker=true;
	if(!(worker=task_create_kernel("qcom-dsi-output",dsi_output_worker,d))){
		dev_warn(d->dev,"panel output task creation failed: %s",strerr);
		d->output_worker=false;
		return;
	}
	if(task_start(worker)!=0){
		task_free(worker);
		d->output_worker=false;
	}
}

static int qcom_dsi_remove(device*dev){
	qcom_dsi*d=dev?dev->data:NULL;
	int r;
	if(unlikely(!d))return EINVAL;
	if((r=dsi_unregister_components(d))!=0)return r;
	return dsi_release_resources(d);
}

static const qcom_dsi_variant dsi_generic={.name="Qualcomm MDSS",.force_6g=false};
static const qcom_dsi_variant dsi_6g={.name="Qualcomm MDSS",.force_6g=true};
static const qcom_dsi_variant dsi_downstream={.name="Qualcomm downstream MDSS",.downstream=true};

/* Linux matches the generic fallbacks; aliases keep standalone DT matching. */
static const of_match qcom_dsi_of_match[]={
	{"qcom,dsi-ctrl-hw-v2.2",&dsi_downstream},
	{"qcom,dsi-ctrl-hw-v2.7",&dsi_downstream},
	{"qcom,dsi-ctrl-hw-v2.9",&dsi_downstream},
	{"qcom,dsi-ctrl-hw-v2.10",&dsi_downstream},
	{"qcom,mdss-dsi-ctrl",&dsi_generic},
	{"qcom,dsi-ctrl-6g-qcm2290",&dsi_6g},
	{"qcom,apq8064-dsi-ctrl",&dsi_generic},
	{"qcom,eliza-dsi-ctrl",&dsi_6g},
	{"qcom,kaanapali-dsi-ctrl",&dsi_6g},
	{"qcom,msm8226-dsi-ctrl",&dsi_6g},
	{"qcom,msm8916-dsi-ctrl",&dsi_6g},
	{"qcom,msm8953-dsi-ctrl",&dsi_6g},
	{"qcom,msm8974-dsi-ctrl",&dsi_6g},
	{"qcom,msm8976-dsi-ctrl",&dsi_6g},
	{"qcom,msm8996-dsi-ctrl",&dsi_6g},
	{"qcom,msm8998-dsi-ctrl",&dsi_6g},
	{"qcom,qcm2290-dsi-ctrl",&dsi_6g},
	{"qcom,qcs8300-dsi-ctrl",&dsi_6g},
	{"qcom,sa8775p-dsi-ctrl",&dsi_6g},
	{"qcom,sar2130p-dsi-ctrl",&dsi_6g},
	{"qcom,sc7180-dsi-ctrl",&dsi_6g},
	{"qcom,sc7280-dsi-ctrl",&dsi_6g},
	{"qcom,sc8180x-dsi-ctrl",&dsi_6g},
	{"qcom,sc8280xp-dsi-ctrl",&dsi_6g},
	{"qcom,sdm660-dsi-ctrl",&dsi_6g},
	{"qcom,sdm670-dsi-ctrl",&dsi_6g},
	{"qcom,sdm845-dsi-ctrl",&dsi_6g},
	{"qcom,sm6115-dsi-ctrl",&dsi_6g},
	{"qcom,sm6125-dsi-ctrl",&dsi_6g},
	{"qcom,sm6150-dsi-ctrl",&dsi_6g},
	{"qcom,sm6350-dsi-ctrl",&dsi_6g},
	{"qcom,sm6375-dsi-ctrl",&dsi_6g},
	{"qcom,sm7150-dsi-ctrl",&dsi_6g},
	{"qcom,sm8150-dsi-ctrl",&dsi_6g},
	{"qcom,sm8250-dsi-ctrl",&dsi_6g},
	{"qcom,sm8350-dsi-ctrl",&dsi_6g},
	{"qcom,sm8450-dsi-ctrl",&dsi_6g},
	{"qcom,sm8550-dsi-ctrl",&dsi_6g},
	{"qcom,sm8650-dsi-ctrl",&dsi_6g},
	{"qcom,sm8750-dsi-ctrl",&dsi_6g},
	{NULL,NULL},
};

static display_driver qcom_dsi_driver={
	.driver={
		.id="qcom-dsi",
		.name="Qualcomm MSM MIPI-DSI",
		.type=DRIVER_DISPLAY,
		.data_size=sizeof(qcom_dsi),
		.probe=qcom_dsi_probe,
		.remove=qcom_dsi_remove,
		.of=(of_match*)qcom_dsi_of_match,
		.features={
			.mmio=true,
			.translatable=true,
			.irq=true,
			.console=true,
		},
	},
	.ops=&display_pipeline_ops,
};

REGISTER_DRIVER(qcom_dsi_driver);
