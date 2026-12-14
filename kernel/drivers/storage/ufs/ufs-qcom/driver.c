/* SPDX-License-Identifier: GPL-2.0 */
#ifdef ACPI_DT_HOST
#include<kernel/firmware/acpi-dt.h>
#else
#include"ufs-qcom.h"
#include<kernel/core/board-serial.h>

static int qcom_ufs_get_core_reset(qcom_ufs*q){
	int r;
	errno=0,q->core_reset=reset_control_get_optional(q->dev,"rst");
	if(q->core_reset)return 0;
	if(errno)return errno;
	errno=0,q->core_reset=reset_control_get_optional(q->dev,"core_reset");
	if(!q->core_reset&&(r=errno)!=0)return r;
	return 0;
}

int qcom_ufs_release(qcom_ufs *q)
{
	int first = 0;
	int r;

	if (!q)
		return 0;
	qcom_ufs_readonly_teardown(q);
	r = rpmb_device_unregister(&q->rpmb);
	if (r != 0)
		return r;
	q->online = false;
	qcom_ufs_irq_release(q);
	if (q->host) {
		if (q->host->registered) {
			r = scsi_remove_host(q->host);
			if (r != 0 && !first)
				first = r;
		}
		if (!q->host->registered) {
			scsi_host_free(q->host);
			q->host = NULL;
		}
	}
	r = qcom_ufs_quiesce(q);
	if (r != 0 && !first)
		first = r;
	if (q->mcq_enabled || q->mcq_inflight) {
		/* Do not leave the queue live for the release assert. */
		if (q->base && q->length >= UFS_REG_MEM_CFG + sizeof(uint32_t))
			qcom_ufs_write(q, UFS_REG_MEM_CFG,
				       qcom_ufs_read(q, UFS_REG_MEM_CFG) &
				       ~UFS_MEM_CFG_MCQ_ENABLE);
		q->mcq_enabled = false;
		q->mcq_inflight = false;
	}
	qcom_ufs_release_mcq(q);
	r = qcom_ufs_crypto_release(q);
	if (r != 0 && !first)
		first = r;
	qcom_ufs_disable_lane_clocks(q);
	if (q->phy_powered) {
		phy_power_off(q->generic_phy);
		q->phy_powered = false;
	}
	if (q->phy_initialized) {
		phy_exit(q->generic_phy);
		q->phy_initialized = false;
	}
	phy_put(q->generic_phy);
	q->generic_phy = NULL;
	if (q->reset_registered) {
		r = reset_controller_unregister(&q->phy_reset);
		if (!r)
			q->reset_registered = false;
		else if (!first)
			first = r;
	}
	q->hs_mode = false;
	q->mcq_enabled = false;
	q->mcq_inflight = false;
	q->mcq_capabilities = 0;
	q->mcq_depth = 0;
	q->mcq_sq_tail = 0;
	q->mcq_cq_head = 0;
	q->mcq_cq_tail = 0;
	qcom_ufs_icc_release(q);
	if (q->mcq_cq) {
		dma_free_coherent(q->dev,
				  sizeof(*q->mcq_cq) * QCOM_UFS_MCQ_DEPTH,
				  q->mcq_cq, q->mcq_cq_dma);
		q->mcq_cq = NULL;
	}
	if (q->mcq_sq) {
		dma_free_coherent(q->dev,
				  sizeof(*q->mcq_sq) * QCOM_UFS_MCQ_DEPTH,
				  q->mcq_sq, q->mcq_sq_dma);
		q->mcq_sq = NULL;
	}
	if (q->bounce) {
		dma_free_coherent(q->dev, QCOM_UFS_BOUNCE_SIZE,
				  q->bounce, q->bounce_dma);
		q->bounce = NULL;
	}
	if (q->descriptors) {
		dma_free_coherent(q->dev, QCOM_UFS_DESC_SIZE,
				  q->descriptors, q->descriptors_dma);
		q->descriptors = NULL;
	}
	if (q->device_reset)
		gpiod_put(q->device_reset), q->device_reset = NULL;
	q->device_reset_pinctrl = false;
	reset_control_put(q->core_reset);
	q->core_reset = NULL;
	qcom_ufs_disable_clocks(q);
	q->mmio_active = false;
	q->core_rate = 0;
	q->unipro_rate = 0;
	for (unsigned int i = 0; i < q->clock_count; i++) {
		clk_put(q->clocks[i]);
		q->clocks[i] = NULL;
	}
	q->clock_count = 0;
	memzero(q->lane_clocks, sizeof(q->lane_clocks));
	r = qcom_ufs_disable_supplies(q);
	if (r != 0 && !first)
		first = r;
	for (unsigned int i = 0; i < QCOM_UFS_MAX_SUPPLIES; i++) {
		regulator_put(q->supplies[i]);
		q->supplies[i] = NULL;
	}
	q->supply_count = 0;
	return first;
}

int qcom_ufs_alloc_dma(qcom_ufs*q){
	q->descriptors=dma_alloc_coherent(q->dev,QCOM_UFS_DESC_SIZE,&q->descriptors_dma);
	if(!q->descriptors)return ENOMEM;
	q->bounce=dma_alloc_coherent(q->dev,QCOM_UFS_BOUNCE_SIZE,&q->bounce_dma);
	if(!q->bounce){
		dma_free_coherent(q->dev,QCOM_UFS_DESC_SIZE,q->descriptors,q->descriptors_dma);
		q->descriptors=NULL;
		return ENOMEM;
	}
	q->utrd=q->descriptors;
	q->request=(uint8_t*)q->descriptors+QCOM_UFS_UCD_OFFSET;
	q->response=q->request+QCOM_UFS_RESPONSE_OFFSET;
	q->prd=(qcom_ufs_prd*)(q->request+QCOM_UFS_PRDT_OFFSET);
	q->mcq_sq=dma_alloc_coherent(
		q->dev,sizeof(*q->mcq_sq)*QCOM_UFS_MCQ_DEPTH,&q->mcq_sq_dma
	);
	if(!q->mcq_sq){
		dma_free_coherent(q->dev,QCOM_UFS_BOUNCE_SIZE,q->bounce,q->bounce_dma);
		q->bounce=NULL;
		dma_free_coherent(q->dev,QCOM_UFS_DESC_SIZE,q->descriptors,q->descriptors_dma);
		q->descriptors=NULL;
		return ENOMEM;
	}
	q->mcq_cq=dma_alloc_coherent(
		q->dev,sizeof(*q->mcq_cq)*QCOM_UFS_MCQ_DEPTH,&q->mcq_cq_dma
	);
	if(!q->mcq_cq){
		dma_free_coherent(q->dev,sizeof(*q->mcq_sq)*QCOM_UFS_MCQ_DEPTH,q->mcq_sq,q->mcq_sq_dma);
		q->mcq_sq=NULL;
		dma_free_coherent(q->dev,QCOM_UFS_BOUNCE_SIZE,q->bounce,q->bounce_dma);
		q->bounce=NULL;
		dma_free_coherent(q->dev,QCOM_UFS_DESC_SIZE,q->descriptors,q->descriptors_dma);
		q->descriptors=NULL;
		return ENOMEM;
	}
	return 0;
}

static int qcom_ufs_scan_reported_luns(scsi_host*host,uint64_t lun_mask){
	int first=0;
	for(unsigned lun=0;lun<host->max_lun;lun++)if(lun_mask&BIT(lun)){
		int r=scsi_scan_target(host,0,lun,NULL);
		if(r==ENODEV||r==ENOMEDIUM||r==EAGAIN||r==EEXIST)continue;
		if(r&&!first)first=r;
	}
	for(unsigned lun=UFS_UPIU_BOOT_WLUN_FIRST;lun<=UFS_UPIU_BOOT_WLUN_LAST;lun++)
		if(lun_mask&SCSI_WLUN_BOOT_MASK(lun)){
			int r=scsi_scan_target(host,0,lun,NULL);
			if(r==ENODEV||r==ENOMEDIUM||r==EAGAIN||r==EEXIST)continue;
			if(r&&!first)first=r;
		}
	return first;
}

/* The unit serial is LUN 0's SCSI VPD page 0x80 payload. */
static void qcom_ufs_propose_unit_serial(qcom_ufs*q){
	/* The read-only firewall admits page 0x80 only with a 255-byte allocation. */
	uint8_t page[255];
	char serial[BOARD_SERIAL_MAX];
	size_t actual=0,length;
	scsi_device*d;
	for(d=q->host->devices;d;d=d->next)
		if(d->lun==0&&!d->boot_lun&&d->type==SCSI_TYPE_DISK)break;
	if(!d||scsi_inquiry_vpd(d,0x80,page,sizeof(page),&actual)||actual<5U)return;
	length=actual-4U;
	if(length!=((size_t)page[2]<<8|page[3]))return;
	{
		size_t bad_offset=0;
		uint8_t bad_value=0;
		int r=scsi_normalize_unit_serial(page+4,length,serial,sizeof(serial),
			&bad_offset,&bad_value);
		if(r){
			if(r==EPROTO)
				dev_warn(q->dev,"unit serial rejected byte %#02x at offset %zu",
					bad_value,bad_offset);
			return;
		}
	}
	board_unit_serial_propose(q->dev->id,serial);
}

int qcom_ufs_start(qcom_ufs*q){
	char serial[BOARD_SERIAL_MAX];
	uint64_t lun_mask;
	int r;
	if(unlikely(!q||!q->dev||!q->cfg||!q->base))return EINVAL;
	if((r=qcom_ufs_hw_init(q))!=0)return r;
	if((r=qcom_ufs_irq_init(q))!=0)return r;
	/* The device answers queries once fDeviceInit completes; the serial is optional. */
	if(qcom_ufs_board_serial(q,serial,sizeof(serial))==0)board_serial_propose(q->dev->id,serial);
	q->host=scsi_host_alloc(&qcom_ufs_scsi_template,0);
	if(!q->host)return errno?:ENOMEM;
	q->host->hostdata=q;
	q->host->readonly_policy=q->readonly.enabled?&q->readonly:NULL;
	q->host->max_id=1;
	q->host->max_lun=SCSI_MAX_LUNS;
	q->host->allow_boot_luns=true;
	q->host->max_sectors=QCOM_UFS_BOUNCE_SIZE/512U;
	q->host->crypto_profile=q->crypto_initialized?&q->crypto_profile:NULL;
	if((r=scsi_add_host(q->host,q->dev))!=0)return r;
	r=qcom_ufs_report_luns(q,&lun_mask);
	if(r==ENOTSUP)r=scsi_scan_host(q->host);
	else if(!r)r=qcom_ufs_scan_reported_luns(q->host,lun_mask);
	if(r&&q->host->device_count)
		dev_warn(q->dev,"some UFS logical units were not scanned: %s",strerror(r));
	else if(r||!q->host->device_count)return r?:ENODEV;
	qcom_ufs_propose_unit_serial(q);
	if(q->readonly.enabled){
		uint64_t mutations[4]={0};
		for(unsigned lun=0;lun<SCSI_MAX_LUNS;lun++)
			for(unsigned i=0;i<ARRAY_SIZE(mutations);i++)mutations[i]+=q->readonly_mutations[lun][i];
		dev_debug(q->dev,"RO discovery queued=%llu issued=%llu completed=%llu refused=%llu WRITE=%llu TO_DEVICE=%llu UNMAP=%llu SYNC=%llu",
			(unsigned long long)q->readonly_queued,(unsigned long long)q->readonly_issued,
			(unsigned long long)q->readonly_completed,(unsigned long long)q->readonly.refused,
			(unsigned long long)mutations[0],(unsigned long long)mutations[1],
			(unsigned long long)mutations[2],(unsigned long long)mutations[3]);
	}
	dev_info(
		q->dev,"UFSHCI %x, controller %x, %u logical unit%s",
		q->hci_version,q->hw_version,q->host->device_count,
		q->host->device_count==1?"":"s"
	);
	return 0;
}

/* Like ufshcd_hba_stop; in-flight work cannot finish with tasks frozen. */
int qcom_ufs_handoff_stop(device*dev){
	qcom_ufs*q=dev->data;
	int r;
	if(unlikely(!q))return EINVAL;
	/* a bound key blocks the stop unless a published view retains it for the next OS */
	if((q->readonly_key&&!q->readonly_retained)||q->readonly_window_open)return EBUSY;
	if(!q->mmio_active)return rpmb_device_unregister(&q->rpmb);
	if(q->mcq_inflight)return EBUSY;
	if(!(qcom_ufs_read(q,UFS_REG_CAPABILITIES)&UFS_CAP_LEGACY_REMOVED)&&
	   qcom_ufs_read(q,UFS_REG_UTRL_DOORBELL))return EBUSY;
	if(qcom_ufs_read(q,UFS_REG_UTMRL_DOORBELL))return EBUSY;
	if((r=rpmb_device_unregister(&q->rpmb))!=0)return r;
	/* Clears run-stop and HCE, polling HCE for up to 100 ms. */
	return qcom_ufs_quiesce(q);
}

static int qcom_ufs_probe(device*dev){
	qcom_ufs*q;
	int probe_error;
	int release_error;
	int r;
	if(unlikely(!dev||!dev->data||!dev->res||!dev->of.match||!dev->of.match->data))return EINVAL;
	q=dev->data;
	q->cfg=dev->of.match->data;
	q->dev = dev;
	qcom_ufs_readonly_init(q);
	r = qcom_ufs_init_resources(q);
	if (r)
		return r;
	if(!q->cfg->firmware_managed&&(r=qcom_ufs_icc_init(q))!=0)goto fail;
	if((r=qcom_ufs_get_enable_supplies(q))!=0)goto fail;
	if(!q->cfg->firmware_managed&&(r=qcom_ufs_get_enable_clocks(q))!=0)goto fail;
	if((r=qcom_ufs_get_device_reset(q))!=0)goto fail;
	/* Firmware-managed controllers are made accessible by their power domain. */
	if(q->cfg->firmware_managed)q->mmio_active=true;
	if((r=qcom_ufs_get_core_reset(q))!=0)goto fail;
	if((r=qcom_ufs_alloc_dma(q))!=0)goto fail;
	if(!q->cfg->firmware_managed){
		q->phy_reset=(reset_controller){
			.dev=dev,
			.of_fdt=of_node_get_fdt(&dev->of),
			.of_node=dev->of.node,
			.ops=&qcom_ufs_phy_reset_ops,
			.count=1,
			.private=q,
			.of_node_valid=true,
		};
		if((r=reset_controller_register(&q->phy_reset))!=0)goto fail;
		q->reset_registered=true;
		q->generic_phy=phy_get(dev,"ufsphy");
		if(!q->generic_phy){
			r=errno?:EPROBE_DEFER;
			goto fail;
		}
	}
	if((r=qcom_ufs_start(q))!=0)goto fail;
	if((r=rpmb_reader_init(&q->rpmb.reader,qcom_ufs_rpmb_submit,q))!=0)goto fail;
	q->rpmb.get_info=qcom_ufs_rpmb_info;
	if((r=rpmb_device_register(&q->rpmb))!=0)goto fail;
	if((r=device_dma_handoff_register(&q->handoff,dev,qcom_ufs_handoff_stop))!=0)goto fail;
	return 0;
fail:
	probe_error=r;
	release_error=qcom_ufs_release(q);
	if(unlikely(release_error!=0)){
		dev->remove_pending=true;
		return release_error;
	}
	return probe_error;
}

static int qcom_ufs_remove(device*dev){
	qcom_ufs*q=dev?dev->data:NULL;
	int r;
	if(unlikely(!q))return EINVAL;
	if(q->handoff.dev&&(r=device_dma_handoff_unregister(&q->handoff))!=0)return r;
	return qcom_ufs_release(q);
}

static const struct qcom_ufs_mcq_layout qcom_ufs_mcq_layout_data = {
	.offsets = { 0x5000, 0x5040, 0x5080, 0x50c0 },
};

static const qcom_ufs_cfg qcom_ufs_generic_cfg = {
	.mcq_layout = &qcom_ufs_mcq_layout_data,
};
static const qcom_ufs_cfg qcom_ufs_firmware_cfg = {
	.firmware_managed = true,
	.mcq_layout = &qcom_ufs_mcq_layout_data,
};

#endif
static const of_match qcom_ufs_of_match[]={
	OF_MATCH("qcom,ufshc",&qcom_ufs_generic_cfg),
	OF_MATCH("qcom,sm8550-ufshc",&qcom_ufs_generic_cfg),
	OF_MATCH("qcom,sm8650-ufshc",&qcom_ufs_generic_cfg),
	OF_MATCH("qcom,sa8255p-ufshc",&qcom_ufs_firmware_cfg),
	{NULL,NULL},
};

#ifdef ACPI_DT_HOST
ACPI_DRIVER_HOST(qcom_ufs_acpi,qcom_ufs_of_match,false);
#else
extern const struct driver_acpi_ops qcom_ufs_acpi;

static driver qcom_ufs_driver={
	.acpi=&qcom_ufs_acpi,
	.id="ufs-qcom",
	.name="Qualcomm UFS host controller",
	.type=DRIVER_GENERIC,
	.data_size=sizeof(qcom_ufs),
	.probe=qcom_ufs_probe,
	.remove=qcom_ufs_remove,
	.of=(of_match*)qcom_ufs_of_match,
	.features={
		.mmio=true,
		.translatable=true,
	},
};

REGISTER_DRIVER(qcom_ufs_driver);
#endif
