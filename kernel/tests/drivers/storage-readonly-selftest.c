/* SPDX-License-Identifier: GPL-2.0-only */
#include<kernel/storage/scsi-readonly.h>
#include<kernel/storage/crypto-readonly.h>
#include<kernel/crypt/crypto.h>
#include<kernel/tests/selftest.h>
#include<kernel/soc/cpu.h>
#include<kernel/time/timer.h>
#include"../../drivers/storage/ufs/ufs-qcom/ufs-qcom.h"

extern int crypto_software_aes_submit(crypto_request*r);

static int submit_xts_from_bio(const bio_crypt_ctx*ctx,const uint8_t*src,uint8_t*dst){
	uint8_t iv[16];
	crypto_request request;
	if(!ctx||!ctx->bc_key)return EINVAL;
	memcpy(iv,ctx->bc_dun,sizeof(iv));
	request=(crypto_request){
		.algorithm=CRYPTO_ALGORITHM_AES_XTS,.encrypt=true,
		.key=ctx->bc_key->bytes,.key_length=ctx->bc_key->size,
		.iv=iv,.iv_length=sizeof(iv),.src=src,.dst=dst,.length=16,
	};
	return crypto_software_aes_submit(&request);
}

typedef struct readonly_fake{
	gendisk parent,part;
	scsi_device device;
	request_queue queue;
	blk_crypto_profile profile;
	blk_readonly_policy policy;
	blk_crypto_readonly view;
	unsigned programs,clears,reads,bad;
	int program_error,clear_error;
	uint64_t expected_sector,expected_dun;
	uint8_t key[100],buffer[8192];
}readonly_fake;

static void set_write10(uint8_t*cdb,uint32_t lba,uint16_t blocks){
	memzero(cdb,10),cdb[0]=SCSI_OP_WRITE_10;
	cdb[2]=(uint8_t)(lba>>24),cdb[3]=(uint8_t)(lba>>16),cdb[4]=(uint8_t)(lba>>8),
		cdb[5]=(uint8_t)lba;
	cdb[7]=(uint8_t)(blocks>>8),cdb[8]=(uint8_t)blocks;
}

static int block_submit_write(gendisk*disk,bio*bio){
	(void)disk;bio_endio(bio,0);return 0;
}

static const block_device_operations write_block_ops={.submit=block_submit_write};

static int program(blk_crypto_profile*p,const blk_crypto_key*key,unsigned slot){
	readonly_fake*f=p->private;f->programs++;
	if(slot||key!=&f->view.key||key->size!=100||memcmp(key->bytes,f->key,100))f->bad++;
	return f->program_error;
}

static int evict(blk_crypto_profile*p,const blk_crypto_key*key,unsigned slot){
	readonly_fake*f=p->private;f->clears++;
	if(slot||key!=&f->view.key||
		(key->bytes[0]&&memcmp(key->bytes,f->key,100)))f->bad++;
	return f->clear_error;
}

static int submit(gendisk*d,bio*b){
	readonly_fake*f=d->private;f->reads++;
	if(b->op!=BIO_READ||!b->crypt_ctx||b->crypt_ctx->bc_key!=&f->view.key||
		!b->crypt_keyslot||blk_crypto_keyslot_index(b->crypt_keyslot)||
		b->sector!=f->expected_sector||b->crypt_ctx->bc_dun[0]!=f->expected_dun)f->bad++;
	for(size_t i=0;i<b->vec_count;i++)memset(b->vecs[i].data,0x35,b->vecs[i].len);
	bio_endio(b,0);
	return 0;
}

static const block_device_operations block_ops={.submit=submit};

static int init(readonly_fake*f){
	int r;
	memzero(f,sizeof(*f));memset(f->key,0x59,sizeof(f->key));
	f->device.sector_size=4096;
	blk_readonly_init(&f->policy);
	blk_queue_init(&f->queue);
	if((r=blk_crypto_profile_init(&f->profile,4)))return r;
	f->profile.private=f;
	f->profile.ll_ops=(blk_crypto_ll_ops){.keyslot_program=program,.keyslot_evict=evict};
	f->profile.key_types_supported=BLK_CRYPTO_KEY_TYPE_HW_WRAPPED;
	f->profile.max_dun_bytes_supported=8;
	f->profile.modes_supported[BLK_ENCRYPTION_MODE_AES_256_XTS]=4096;
	f->queue.crypto_profile=&f->profile;
	f->parent=(gendisk){.capacity=1024,.logical_block_size=4096,.readonly_policy=&f->policy,.registered=true};
	f->part=(gendisk){.parent=&f->parent,.start_sector=128,.capacity=129,.logical_block_size=4096,
		.queue=&f->queue,.ops=&block_ops,.private=f,.registered=true};
	spinlock_init(&f->parent.claim_lock);spinlock_init(&f->part.lifetime_lock);
	spinlock_init(&f->parent.stat_lock);spinlock_init(&f->part.stat_lock);
	return blk_crypto_readonly_init(&f->view,&f->part,f->key,sizeof(f->key));
}

typedef struct mcq_fake{
	qcom_ufs q;
	device controller;
	scsi_device device;
	fdt tree;
	uint8_t tree_buffer[512];
	uint8_t registers[0x1000];
	unsigned submitted,bad;
	bool stop;
}mcq_fake;

static int mcq_controller(void*data){
	mcq_fake*f=data;
	qcom_ufs*q=&f->q;
	unsigned head=0,tail=0;
	while(!__atomic_load_n(&f->stop,__ATOMIC_ACQUIRE)){
		uint32_t next=qcom_ufs_mcq_read(q,QCOM_UFS_MCQ_SQD,4);
		if(next==head*sizeof(*q->mcq_sq)){task_yield();continue;}
		mem_barrier();
		if(next>=q->mcq_depth*sizeof(*q->mcq_sq)||next%sizeof(*q->mcq_sq))return EPROTO;
		qcom_ufs_utrd*sq=&q->mcq_sq[head];
		if(!q->mcq_inflight||memcmp(sq,q->utrd,sizeof(*sq))||
			sq->command_desc_base!=ufs_le64(q->descriptors_dma+QCOM_UFS_UCD_OFFSET))f->bad++;
		if(q->request[0]==UFS_UPIU_COMMAND){
			if(q->readonly.enabled&&(q->readonly_pending||q->readonly_issued!=q->readonly_queued))f->bad++;
			q->response[0]=UFS_UPIU_RESPONSE;
			memset(q->bounce,0x35,4096);
		}else if(q->request[0]==UFS_UPIU_QUERY_REQ&&q->request[12]==UFS_QUERY_READ_DESC){
			q->response[0]=UFS_UPIU_QUERY_RSP;
			if(q->request[13]==UFS_DESC_IDN_DEVICE){
				q->response[11]=32;q->response[32]=32;
				q->response[32+UFS_DEVICE_DESC_SERIAL_INDEX]=1;
			}else{
				q->response[11]=4;q->response[32]=4;q->response[33]=UFS_DESC_IDN_STRING;q->response[35]='A';
			}
		}else f->bad++;
		q->mcq_cq[tail].command_desc_base=sq->command_desc_base;
		q->mcq_cq[tail].overall_status=UFS_OCS_SUCCESS;
		qcom_ufs_write(q,UFS_REG_INTERRUPT_STATUS,0);
		head=next/sizeof(*q->mcq_sq);tail=(tail+1U)%q->mcq_depth;
		f->submitted++;
		/* Publish the fake device's writes before its CQ tail. */
		dma_sync_single_for_device(q->dev,q->descriptors_dma,QCOM_UFS_DESC_SIZE,DMA_TO_DEVICE);
		dma_sync_single_for_device(q->dev,q->mcq_cq_dma,2*sizeof(*q->mcq_cq),DMA_TO_DEVICE);
		dma_sync_single_for_device(q->dev,q->bounce_dma,4096,DMA_TO_DEVICE);
		mem_barrier();
		qcom_ufs_mcq_write(q,QCOM_UFS_MCQ_CQD,4,tail*sizeof(*q->mcq_cq));
	}
	return 0;
}

static int mcq_submission_test(bool coherent){
	const unsigned reads=100000;
	mcq_fake*f=zalloc(sizeof(*f));
	qcom_ufs*q=f?&f->q:NULL;
	task*worker=NULL;
	scsi_device*d=f?&f->device:NULL;
	uint8_t*buffer=malloc(4096),cdb[10]={SCSI_OP_WRITE_10};
	char serial[16];
	unsigned passed=0,failed=0;
	int result=0;
	bool started=false;
	#define check(c,w) do{if(c)passed++;else{failed++;log_error("FAIL: MCQ %s",w);}}while(0)
	if(!f||!buffer){free(f);free(buffer);return ENOMEM;}
	q->dev=&f->controller;memcpy(q->dev->id,"ufs-mcq-model",sizeof("ufs-mcq-model"));
	f->tree=f->tree_buffer;
	if(fdt_create_empty_tree(f->tree_buffer,sizeof(f->tree_buffer))||
		(coherent&&fdt_setprop(f->tree_buffer,0,"dma-coherent",NULL,0))){result=EINVAL;goto out;}
	q->dev->of.fdt=&f->tree;
	q->base=f->registers;q->length=sizeof(f->registers);q->hci_version=0x400;
	q->capabilities=UFS_CAP_MCQ|UFS_CAP_LEGACY_REMOVED;q->mcq_depth=2;
	q->descriptors=dma_alloc_coherent(q->dev,QCOM_UFS_DESC_SIZE,&q->descriptors_dma);
	q->bounce=dma_alloc_coherent(q->dev,4096,&q->bounce_dma);
	q->mcq_sq=dma_alloc_coherent(q->dev,2*sizeof(*q->mcq_sq),&q->mcq_sq_dma);
	q->mcq_cq=dma_alloc_coherent(q->dev,2*sizeof(*q->mcq_cq),&q->mcq_cq_dma);
	q->host=scsi_host_alloc(&qcom_ufs_scsi_template,0);
	if(!q->descriptors||!q->bounce||!q->mcq_sq||!q->mcq_cq||!q->host){result=ENOMEM;goto out;}
	check(dma_is_coherent(q->dev)==coherent,"use the requested coherent or uncached DMA mapping");
	q->utrd=q->descriptors;q->request=(uint8_t*)q->descriptors+QCOM_UFS_UCD_OFFSET;
	q->response=q->request+QCOM_UFS_RESPONSE_OFFSET;q->prd=(void*)(q->request+QCOM_UFS_PRDT_OFFSET);
	for(unsigned i=0;i<QCOM_UFS_MCQ_REGIONS;i++)
		q->mcq_regions[i]=(struct qcom_ufs_mcq_region){.base=f->registers+0x100+i*16,.length=16};
	q->host->hostdata=q;
	if((result=scsi_add_host(q->host,NULL)))goto out;
	d->host=q->host;d->sector_size=4096;d->logical_blocks=1024;d->online=true;
	q->online=true;q->mcq_enabled=true;
	worker=task_create_kernel_ex("ufs-mcq-model",mcq_controller,f,TASK_PRIORITY_DEFAULT,false);
	if(!worker){result=ENOMEM;goto out;}
	if((result=task_start(worker)))goto out;
	started=true;
	check(!cpu_get_current()->atomic_depth&&!cpu_get_current()->irq_frame,"submission begins outside spinlocks and IRQ context");
	check(!scsi_read_blocks(d,0,1,buffer)&&!q->mcq_inflight,"unguarded real queue and completion return");
	blk_readonly_init(&q->readonly),q->readonly.enabled=true;
	check(!qcom_ufs_board_serial(q,serial,sizeof(serial)),"guarded descriptor queries use the real MCQ path");
	uint64_t started_ms=timer_read_milliseconds(),log_start=log_stored_bytes();
	for(unsigned i=0;i<reads;i++){
		u8 read16[16]={SCSI_OP_READ_16};
		unsigned sector=i%d->logical_blocks;
		read16[8]=sector>>8;read16[9]=sector;read16[13]=1;
		memzero(buffer,4096);
		int r=i&1?scsi_execute(d,read16,sizeof(read16),SCSI_DATA_FROM_DEVICE,buffer,4096,NULL):
			scsi_read_blocks(d,sector,1,buffer);
		if(r||buffer[0]!=0x35||buffer[4095]!=0x35||q->mcq_inflight||q->readonly_pending||
		   cpu_get_current()->atomic_depth){
			failed++;
			log_error("FAIL: MCQ host mutex queue guard SQ wrap and CQ completion return");
			break;
		}
		passed++;
	}
	log_debug("UFS MCQ read rate coherent=%u reads=%u ms=%llu log_bytes=%llu",coherent,reads,
		(unsigned long long)(timer_read_milliseconds()-started_ms),
		(unsigned long long)(log_stored_bytes()-log_start));
	check(f->submitted==reads+3&&!f->bad&&q->readonly_queued==reads&&q->readonly_issued==reads&&
		q->readonly_completed==reads,"only guarded submitted reads reach and complete the fake controller");
	cdb[8]=1;
	check(scsi_execute(d,cdb,sizeof(cdb),SCSI_DATA_TO_DEVICE,buffer,4096,NULL)==EROFS&&
		!blk_readonly_stopped(&q->readonly)&&q->readonly_writes_refused==1&&!q->mcq_inflight&&
		!q->readonly_pending&&f->submitted==reads+3,
		"refused write returns without a pending SQ, a completion wait or a firewall stop");
	check(!scsi_read_blocks(d,0,1,buffer)&&f->submitted==reads+4,
		"a read after the refused write still reaches the controller");
	result=mutex_trylock(&q->host->lock);
	check(!result,"refusal releases the real SCSI host mutex");
	if(!result)mutex_unlock(&q->host->lock);
	result=0;
out:
	__atomic_store_n(&f->stop,true,__ATOMIC_RELEASE);
	if(started){int status=0;check(!task_join(worker,&status)&&!status,"controller task joins without a lock cycle");}
	if(q->host){
		if(q->host->registered)scsi_remove_host(q->host);
		scsi_host_free(q->host);
	}
	if(q->mcq_cq)dma_free_coherent(q->dev,2*sizeof(*q->mcq_cq),q->mcq_cq,q->mcq_cq_dma);
	if(q->mcq_sq)dma_free_coherent(q->dev,2*sizeof(*q->mcq_sq),q->mcq_sq,q->mcq_sq_dma);
	if(q->bounce)dma_free_coherent(q->dev,4096,q->bounce,q->bounce_dma);
	if(q->descriptors)dma_free_coherent(q->dev,QCOM_UFS_DESC_SIZE,q->descriptors,q->descriptors_dma);
	free(buffer);free(f);
	log_debug("=== UFS MCQ submission model: %u passed, %u failed ===",passed,failed);
	#undef check
	return result?:failed?EIO:0;
}

static int storage_readonly_selftest(void){
	readonly_fake*f=zalloc(sizeof(*f));
	qcom_ufs*q=zalloc(sizeof(*q));
	uint8_t*descriptors=zalloc(QCOM_UFS_DESC_SIZE);
	uint8_t cdb[16]={0};
	uint64_t lba;
	uint32_t blocks;
	unsigned passed=0,failed=0;
	int r;
	if(!f||!q||!descriptors){free(f);free(q);free(descriptors);return ENOMEM;}
	#define check(c,w) do{if(c)passed++;else{failed++;log_error("FAIL: %s",w);}}while(0)
	{
		static qcom_ufs staged;
		memzero(&staged,sizeof(staged));
		static scsi_host host={.template=&qcom_ufs_scsi_template,.hostdata=&staged,
			.max_lun=SCSI_MAX_LUNS};
		static scsi_device device={.host=&host,.lun=4,.sector_size=512,.online=true,.users=1};
		static gendisk userdata={.start_sector=1000,.capacity=100000,
			.logical_block_size=512,.part_label="userdata",.private=&device,
			.partition={.scheme=BLK_PARTITION_GPT,.unique_guid={1}}};
		static uint8_t data[512],cdb[10]={SCSI_OP_WRITE_10};
		static qcom_ufs_write_window_handle*window_handle;
		device.disk=(gendisk){.capacity=200000,.logical_block_size=512,.private=&device,
			.diskseq=0x4004,.media_generation=0x5004};
		userdata.parent=&device.disk,device.disk.partitions[0]=&userdata;
		staged.host=&host,mutex_init(&host.lock,"ufs-test");
		blk_readonly_init(&staged.readonly),staged.readonly.enabled=true;
		device.disk.readonly_policy=&staged.readonly,device.disk.queue=&device.queue;
		userdata.readonly_policy=&staged.readonly,userdata.queue=&device.queue;
		host.devices=&device;
		check(qcom_ufs_readonly_open_window(&userdata,&staged,QCOM_UFS_WRITE_WINDOW_USERDATA,
			0,8,&window_handle)==EOPNOTSUPP&&!window_handle,
			"legacy userdata pre-S11 window is disabled");
		static scsi_command write={.device=&device,.cdb_len=10,.data=data,.data_len=512,
			.direction=SCSI_DATA_TO_DEVICE};
		memcpy(write.cdb,cdb,sizeof(cdb));
		check(qcom_ufs_readonly_queue(&staged,&write)==EROFS,
			"Writes remain denied without an S11 window");
	}
	{
		static qcom_ufs staged;
		memzero(&staged,sizeof(staged));
		static scsi_host host={.template=&qcom_ufs_scsi_template,.hostdata=&staged};
		static scsi_device device={.host=&host,.lun=0xc4,.sector_size=512};
		static gendisk root={.capacity=200000,.logical_block_size=512,.private=&device};
		static gendisk userdata={.parent=&root,.start_sector=1000,.capacity=100000,
			.logical_block_size=512,.part_label="userdata",.private=&device,
			.partition.scheme=BLK_PARTITION_GPT};
		static uint8_t data[512]={0};
		static scsi_command write={.device=&device,.cdb_len=12,.data=data,.data_len=512,
			.direction=SCSI_DATA_TO_DEVICE};
		staged.host=&host,host.devices=&device,device.disk=userdata,mutex_init(&host.lock,"ufs-test");
		blk_readonly_init(&staged.readonly),staged.readonly.enabled=true;
		root.readonly_policy=&staged.readonly,userdata.readonly_policy=&staged.readonly;
		write.cdb[0]=0xb5,write.cdb[1]=0xec,write.cdb[3]=1,write.cdb[8]=2;
		data[507]=1,data[511]=1;
		check(qcom_ufs_readonly_queue(&staged,&write)==EROFS,
			"RPMB writes remain refused without a write window");
	}
	{
		static qcom_ufs staged;
		memzero(&staged,sizeof(staged));
		static scsi_host host={.template=&qcom_ufs_scsi_template,.hostdata=&staged};
		static scsi_device device={.host=&host,.lun=0,.sector_size=512};
		static gendisk root={.capacity=200000,.logical_block_size=512,.private=&device};
		static gendisk userdata={.parent=&root,.start_sector=1000,.capacity=100000,
			.logical_block_size=512,.part_label="userdata",.private=&device,
			.partition.scheme=BLK_PARTITION_GPT};
		static uint8_t data[512]={0};
		static scsi_command write={.device=&device,.cdb_len=10,.data=data,.data_len=512,
			.direction=SCSI_DATA_TO_DEVICE};
		staged.host=&host,host.devices=&device,device.disk=userdata,mutex_init(&host.lock,"ufs-test");
		blk_readonly_init(&staged.readonly),staged.readonly.enabled=true;
		root.readonly_policy=&staged.readonly,userdata.readonly_policy=&staged.readonly;
		write.cdb[0]=0x42;
		check(qcom_ufs_readonly_queue(&staged,&write)==EROFS,
			"UNMAP is refused before the UPIU doorbell");
	}
	{
		static qcom_ufs staged;
		memzero(&staged,sizeof(staged));
		static scsi_host host={.template=&qcom_ufs_scsi_template,.hostdata=&staged};
		static scsi_device device={.host=&host,.lun=0,.sector_size=512};
		static gendisk root={.capacity=200000,.logical_block_size=512,.private=&device};
		static gendisk userdata={.parent=&root,.start_sector=1000,.capacity=100000,
			.logical_block_size=512,.part_label="userdata",.private=&device,
			.partition.scheme=BLK_PARTITION_GPT};
		static uint8_t data[512]={0};
		static scsi_command write={.device=&device,.cdb_len=10,.data=data,.data_len=512,
			.direction=SCSI_DATA_TO_DEVICE};
		staged.host=&host,host.devices=&device,device.disk=userdata,mutex_init(&host.lock,"ufs-test");
		blk_readonly_init(&staged.readonly),staged.readonly.enabled=true;
		root.readonly_policy=&staged.readonly,userdata.readonly_policy=&staged.readonly;
		write.cdb[0]=SCSI_OP_WRITE_10,write.cdb[3]=3,write.cdb[4]=232,write.cdb[8]=1;
		check(qcom_ufs_readonly_queue(&staged,&write)==EROFS,
			"writes are refused before a window is opened");
	}
	{
		static qcom_ufs staged;
		memzero(&staged,sizeof(staged));
		static scsi_host host={.template=&qcom_ufs_scsi_template,.hostdata=&staged,
			.max_lun=SCSI_MAX_LUNS};
		static scsi_device device={.host=&host,.lun=4,.sector_size=512,.online=true,.users=1};
		static gendisk userdata={.start_sector=50000,.capacity=10000,
			.logical_block_size=512,.part_label="userdata",
			.partition={.scheme=BLK_PARTITION_GPT,.unique_guid={1}}};
		static uint8_t data[512]={0};
		static blk_crypto_key key;
		static uint8_t owner;
		static qcom_ufs_fs_verifier*fs_verifier;
		static qcom_ufs_s11_window window={.new_end=50001,.old_end=60000,.target_lun=4,.range_count=4,
			.ranges={{51000,8},{52000,8},{53000,8},{54000,16}}};
		static scsi_command write={.device=&device,.cdb_len=10,.data=data,.data_len=512,
			.direction=SCSI_DATA_TO_DEVICE};
		device.disk=(gendisk){.capacity=200000,.logical_block_size=512,.private=&device,
			.diskseq=0x4004,.media_generation=0x5004,.registered=true};
		device.users=1,userdata.registered=true;
		userdata.parent=&device.disk,device.disk.partitions[0]=&userdata;
		staged.host=&host,host.devices=&device,mutex_init(&host.lock,"ufs-test");
		blk_readonly_init(&staged.readonly),staged.readonly.enabled=true;
		device.disk.readonly_policy=&staged.readonly;
		static qcom_ufs_fs_verified_info info={.fs_end=50001,.target_lun=4,
			.userdata_name_len=8,.userdata_name="userdata",.userdata_guid={1}};
		static qcom_ufs_fs_verified_token*fs_token;
		staged.readonly_bound=true,staged.readonly_key=&key;
		staged.readonly_lun=device.lun,staged.readonly_start=userdata.start_sector;
		staged.readonly_sectors=userdata.capacity;
		check(!qcom_ufs_readonly_arm_fs_verified(&device.disk,&key,&owner,&fs_verifier),"trusted verifier arms S10");
		check(!qcom_ufs_readonly_begin_fs_verified(&device.disk,fs_verifier,&info,&fs_token),"trusted S10 transition starts");
		check(!qcom_ufs_readonly_commit_fs_verified(&device.disk,fs_token),"trusted S10 transition commits");
		check(!qcom_ufs_readonly_open_s11_window(&device.disk,fs_token,&window,&staged.readonly_window_handle),
			"S11 host window accepts multiple tail ranges");
		set_write10(write.cdb,51000,1);
		check(!qcom_ufs_readonly_queue(&staged,&write),"S11 window permits a listed staging range");
		staged.readonly_pending=false,staged.readonly_window_issued=staged.readonly_window_queued;
		staged.readonly_window_completed=staged.readonly_window_issued;
		set_write10(write.cdb,0,1);
		check(qcom_ufs_readonly_queue(&staged,&write)==EROFS,
			"S11 keeps the primary GPT read-only");
	}
	{
		static blk_readonly_policy policy;
		static request_queue queue;
		static gendisk disk={.capacity=200000,.logical_block_size=512,.queue=&queue,
			.ops=&write_block_ops,.registered=true};
		static uint8_t data[512];
		static bio_vec vec={.data=data,.len=sizeof(data)};
		static bio bio;
		static blk_readonly_range ranges[2]={{51000,8},{52000,8}};
		blk_readonly_init(&policy),disk.readonly_policy=&policy;
		memzero(&bio,sizeof(bio));
		bio.disk=&disk,bio.sector=51000,bio.op=BIO_WRITE,bio.vecs=&vec,bio.vec_count=1,
			bio.bytes=sizeof(data);
		check(blk_readonly_window_begin_ranges(&policy,&disk,ranges,2)==0,
			"block policy accepts multiple exact ranges");
		check(blk_readonly_window_contains(&policy,&disk,51000,1)&&
			blk_readonly_window_contains(&policy,&disk,52000,1)&&
			blk_readonly_window_contains(&policy,&disk,51007,1)&&
			!blk_readonly_window_contains(&policy,&disk,51008,1),
			"block policy admits only whole listed ranges");
		check(!submit_bio(&bio),"direct BIO write is admitted only inside the exact block window");
		memzero(&bio,sizeof(bio));
		bio.disk=&disk,bio.sector=53000,bio.op=BIO_WRITE,bio.vecs=&vec,bio.vec_count=1,
			bio.bytes=sizeof(data);
		check(submit_bio(&bio)==EROFS,"direct BIO write outside the exact block window is refused");
	}
	static const struct{uint8_t op,size;unsigned bytes;} cases[]={
		{0,6,0},{3,6,18},{0x1a,6,4},{0x5a,10,8},{0x12,6,36},{0x25,10,8},{0x9e,16,32},{0xa0,12,(SCSI_MAX_LUNS+1)*8},
		{0x28,10,8192},{0x88,16,8192},
	};
	for(unsigned i=0;i<ARRAY_SIZE(cases);i++){
		memzero(cdb,sizeof(cdb));cdb[0]=cases[i].op;
		if(cdb[0]==3)cdb[4]=18;
		if(cdb[0]==0x1a)cdb[1]=0x08,cdb[2]=0x3f,cdb[4]=4;
		if(cdb[0]==0x5a)cdb[1]=0x08,cdb[2]=0x3f,cdb[8]=8;
		if(cdb[0]==0x12)cdb[4]=36;
		if(cdb[0]==0x9e)cdb[1]=0x10,cdb[13]=32;
		if(cdb[0]==0xa0){unsigned n=cases[i].bytes;cdb[6]=n>>24;cdb[7]=n>>16;cdb[8]=n>>8;cdb[9]=n;}
		if(cdb[0]==0x28)cdb[5]=9,cdb[8]=2;
		if(cdb[0]==0x88)cdb[9]=9,cdb[13]=2;
		unsigned direction=cases[i].bytes?SCSI_DATA_FROM_DEVICE:SCSI_DATA_NONE;
		check(!scsi_readonly_validate(cdb,cases[i].size,direction,cases[i].bytes,4096,&lba,&blocks),"exact discovery and read CDB shape");
		check(scsi_readonly_validate(cdb,cases[i].size,SCSI_DATA_TO_DEVICE,
			cases[i].bytes,4096,&lba,&blocks)==ENOTSUP,
			"a read CDB cannot forge an output direction");
		check(scsi_readonly_validate(cdb,cases[i].size,direction,cases[i].bytes+1,4096,&lba,&blocks)==ENOTSUP,"allocation mismatch refused");
		cdb[cases[i].size-1]=1;
		check(scsi_readonly_validate(cdb,cases[i].size,direction,cases[i].bytes,4096,&lba,&blocks)==ENOTSUP,"CDB control bytes refused");
	}
	static const uint8_t write_opcodes[]={
		0x0a,0x2a,0xaa,0x8a,0x41,0x93,0x42,0x04,0x15,0x55,0xa1,0x85,
	};
	for(unsigned i=0;i<ARRAY_SIZE(write_opcodes);i++){
		memzero(cdb,sizeof(cdb));
		cdb[0]=write_opcodes[i];
		check(scsi_readonly_is_write_opcode(cdb[0])&&
			scsi_readonly_validate(cdb,16,SCSI_DATA_FROM_DEVICE,0,4096,&lba,&blocks)==EROFS,
			"recognized write CDB is write protected independent of its forged direction");
	}
	for(unsigned op=0;op<256;op++){
		bool allowed=false;
		for(unsigned i=0;i<ARRAY_SIZE(cases);i++)allowed|=op==cases[i].op;
		if(allowed)continue;
		memzero(cdb,sizeof(cdb));cdb[0]=op;
		for(unsigned dir=0;dir<3;dir++){
			int expected=scsi_readonly_is_write_opcode((uint8_t)op)?EROFS:ENOTSUP;
			check(scsi_readonly_validate(cdb,10,dir,0,4096,&lba,&blocks)==expected,
				"write opcodes are protected and other opcodes are unsupported");
		}
	}
	for(unsigned op=BIO_WRITE;op<=BIO_RESET;op++){
		check(!init(f),"initialize isolated RO crypto view");
		check(!blk_crypto_readonly_start(&f->view)&&f->programs==1,"fresh slot zero installed once");
		f->expected_sector=128,f->expected_dun=0;
		check(!blk_read(&f->view.disk,0,f->buffer,4096)&&!f->bad&&f->programs==1&&f->buffer[0]==0x35,"partition offset applies once and first DUN is zero");
		f->expected_sector=136,f->expected_dun=1;
		check(!blk_read(&f->view.disk,8,f->buffer,sizeof(f->buffer))&&!f->bad&&f->programs==1,"relative DUN and multi-unit read reuse held slot");
		check(blk_read(&f->view.disk,1,f->buffer,4096)==EINVAL&&f->reads==2,"misaligned sector reaches no lower command");
		/* An alignment refusal is terminal; use a fresh fixture below. */
		check(!blk_crypto_readonly_destroy(&f->view)&&f->clears==1&&!f->bad,"evict owned slot once after synchronous children drain");
		check(!blk_crypto_profile_destroy(&f->profile),"destroy emptied profile");
		check(!init(f)&&!blk_crypto_readonly_start(&f->view),"new fixture for mutation refusal");
		bio b={.disk=&f->view.disk,.op=op};
		check(submit_bio(&b)==EROFS&&!blk_readonly_stopped(&f->policy)&&!f->reads,"WRITE FLUSH and RESET fail before dispatch");
		f->expected_sector=128,f->expected_dun=0;
		check(!blk_read(&f->view.disk,0,f->buffer,4096)&&f->reads==1&&!f->bad,"a refused write leaves later reads working");
		check(!blk_crypto_readonly_destroy(&f->view)&&!blk_crypto_profile_destroy(&f->profile),"cleanup never synthesizes a flush");
	}
	check(!init(f),"new fixture for bounds and lifetime");
	check(f->view.disk.capacity==128,"round capacity down to complete data units");
	bio_crypt_ctx advance={.bc_key=&f->view.key};
	check(!bio_crypt_ctx_advance(&advance,65536)&&advance.bc_dun[0]==16&&
		!bio_crypt_ctx_advance(&advance,4096)&&advance.bc_dun[0]==17,
		"SCSI split helper advances DUN by complete 4096-byte units");
	check(bio_crypt_ctx_advance(&advance,512)==EINVAL,"reject sub-unit crypto advancement");
	advance.bc_dun[0]=UINT64_MAX;
	check(bio_crypt_ctx_advance(&advance,4096)==EOVERFLOW,"eight-byte DUN overflow never wraps into a valid descriptor");
	{
		static const uint8_t raw_key[64]={0},plain[16]={0};
		uint8_t first[16],first_direct[16],second[16],second_direct[16],iv[16];
		uint64_t start_dun[BLK_CRYPTO_DUN_ARRAY_SIZE]={UINT64_MAX,0,0,0};
		uint64_t carry_dun[BLK_CRYPTO_DUN_ARRAY_SIZE]={0,1,0,0};
		blk_crypto_key xts_key;
		bio xts_bio={0};
		crypto_request request;
		check(!blk_crypto_init_key(&xts_key,raw_key,sizeof(raw_key),BLK_CRYPTO_KEY_TYPE_RAW,
			BLK_ENCRYPTION_MODE_AES_256_XTS,16,4096),"build 16-byte-DUN XTS key");
		check(!bio_crypt_set_ctx(&xts_bio,&xts_key,start_dun),"attach carry-boundary DUN");
		check(bio_crypt_dun_is_contiguous(xts_bio.crypt_ctx,4096,carry_dun),
			"block DUN carry is contiguous across data units");
		check(!submit_xts_from_bio(xts_bio.crypt_ctx,plain,first),
			"submit XTS using block DUN at carry boundary");
		memcpy(iv,start_dun,sizeof(iv));
		request=(crypto_request){.algorithm=CRYPTO_ALGORITHM_AES_XTS,.encrypt=true,
			.key=xts_key.bytes,.key_length=xts_key.size,.iv=iv,.iv_length=sizeof(iv),
			.src=plain,.dst=first_direct,.length=sizeof(plain)};
		check(!crypto_software_aes_submit(&request)&&!memcmp(first,first_direct,sizeof(first)),
			"block DUN maps to the little-endian XTS IV");
		check(!bio_crypt_ctx_advance(xts_bio.crypt_ctx,4096)&&
			xts_bio.crypt_ctx->bc_dun[0]==0&&xts_bio.crypt_ctx->bc_dun[1]==1,
			"block DUN carries into the next IV limb");
		check(!submit_xts_from_bio(xts_bio.crypt_ctx,plain,second),
			"submit XTS using carried block DUN");
		memcpy(iv,carry_dun,sizeof(iv));request.dst=second_direct;
		check(!crypto_software_aes_submit(&request)&&!memcmp(second,second_direct,sizeof(second)),
			"carried block DUN maps to the next XTS IV");
		xts_bio.crypt_ctx->bc_dun[0]=UINT64_MAX;
		xts_bio.crypt_ctx->bc_dun[1]=UINT64_MAX;
		check(bio_crypt_ctx_advance(xts_bio.crypt_ctx,4096)==EOVERFLOW,
			"16-byte DUN overflow never wraps across all limbs");
		bio_crypt_free_ctx(&xts_bio);crypto_memzero(&xts_key,sizeof(xts_key));
	}
	check(!blk_crypto_readonly_start(&f->view),"hold owned slot");
	blk_crypto_keyslot*other=NULL;
	check(blk_crypto_get_fresh_keyslot(&f->profile,&f->view.key,&other)==EBUSY&&!other&&f->programs==1,
		"occupied profile refuses fresh allocation without evicting or trying another slot");
	check(blk_crypto_keyslot_matches(f->view.slot,&f->profile,&f->view.key)&&
		!blk_crypto_keyslot_matches(f->view.slot,&q->crypto_profile,&f->view.key),"held slot belongs only to its owning profile/key");
	check(blk_read(&f->view.disk,128,f->buffer,4096)==EIO&&!f->reads,"reject beyond mapping range");
	check(blk_read(&f->view.disk,UINT64_MAX-7,f->buffer,8192)==EIO&&!f->reads,"reject sector overflow before a descriptor");
	f->view.disk.in_flight=1;
	check(blk_crypto_readonly_destroy(&f->view)==EBUSY&&!f->clears&&f->view.key.bytes[0]==0x59,"active IO pins slot and key lifetime");
	f->view.disk.in_flight=0;f->clear_error=EIO;
	check(blk_crypto_readonly_destroy(&f->view)==EIO&&f->clears==1&&
		!f->view.key.bytes[0],"clear failure still wipes profile key bytes");
	f->clear_error=0;
	check(blk_crypto_readonly_destroy(&f->view)==EIO&&blk_crypto_profile_destroy(&f->profile)==EIO&&
		f->clears==1,"poison keeps a failed clear terminal without another provider call");
	f=zalloc(sizeof(*f));
	if(!f)goto out;
	check(!init(f),"new fixture for failed installation");f->program_error=EIO;
	check(blk_crypto_readonly_start(&f->view)==EIO&&!f->view.started&&!f->view.disk.registered,"failed program publishes no usable view");
	check(blk_crypto_readonly_destroy(&f->view)==EIO&&f->programs==1&&f->clears==0&&!f->bad&&
		blk_crypto_profile_destroy(&f->profile)==EIO,"a failed program is terminal without a blind clear");
	f=zalloc(sizeof(*f));
	if(!f)goto out;
	check(!init(f),"new fixture after terminal install failure");
	static scsi_host upiu_host={.template=&qcom_ufs_scsi_template};
	mutex_init(&upiu_host.lock,"ufs-test"),upiu_host.hostdata=q,q->host=&upiu_host;
	q->descriptors=descriptors,q->descriptors_dma=0x100000;
	q->utrd=(void*)descriptors,q->request=descriptors+QCOM_UFS_UCD_OFFSET;
	q->prd=(void*)(q->request+QCOM_UFS_PRDT_OFFSET);
	q->bounce=f->buffer,q->bounce_dma=0x200000,q->hci_version=0x400;
	static const struct{uint8_t op,idn,index;} queries[]={
		{UFS_QUERY_SET_FLAG,UFS_QUERY_FDEVICEINIT,0},
		{UFS_QUERY_READ_FLAG,UFS_QUERY_FDEVICEINIT,0},
		{UFS_QUERY_READ_DESC,UFS_DESC_IDN_DEVICE,0},
		{UFS_QUERY_READ_DESC,UFS_DESC_IDN_STRING,1},
		/* the write-protect check of every scanned unit */
		{UFS_QUERY_READ_DESC,UFS_DESC_IDN_UNIT,0},
		{UFS_QUERY_READ_DESC,UFS_DESC_IDN_UNIT,SCSI_MAX_LUNS-1},
		{UFS_QUERY_READ_DESC,UFS_DESC_IDN_UNIT,0xc4},
		{UFS_QUERY_READ_FLAG,UFS_QUERY_FPOWERONWPEN,0},
		{UFS_QUERY_READ_FLAG,UFS_QUERY_FPERMANENTWPEN,0},
	};
	for(unsigned mcq=0;mcq<2;mcq++)for(unsigned i=0;i<=ARRAY_SIZE(queries);i++){
		blk_readonly_init(&q->readonly),q->readonly.enabled=true;q->mcq_enabled=mcq;
		memzero(q->request,QCOM_UFS_UPIU_SIZE);
		q->readonly_device_init=i<ARRAY_SIZE(queries)&&queries[i].op==UFS_QUERY_SET_FLAG;
		q->readonly_init_set=false;
		if(i<ARRAY_SIZE(queries)){
			if(queries[i].op==UFS_QUERY_READ_DESC){
				q->request[0]=UFS_UPIU_QUERY_REQ,q->request[5]=UFS_QUERY_FUNC_READ;
				q->request[12]=queries[i].op,q->request[13]=queries[i].idn,q->request[14]=queries[i].index;
				q->request[19]=UFS_DESC_MAX_SIZE;
			}else{
				check(!qcom_ufs_prepare_query_flag(q->request,queries[i].op),"build actual flag startup query");
				q->request[13]=queries[i].idn;
			}
		}
		check(!qcom_ufs_prepare_utrd(q,UFS_UTP_CMD_DEVICE_MANAGEMENT,UFS_UTP_DIR_NONE,0,NULL,NULL),
			"encode baseline management descriptor");
		check(!qcom_ufs_readonly_issue(q,UFS_UTP_CMD_DEVICE_MANAGEMENT,UFS_UTP_DIR_NONE,0,NULL,NULL)&&
			!blk_readonly_stopped(&q->readonly),"NOP and startup queries pass both guarded submission paths");
		q->readonly_device_init=false;
	}
	/* reads outside the list still stop: a unit index past the LUNs, another flag */
	static const struct{uint8_t op,idn,index;} refused[]={
		{UFS_QUERY_READ_DESC,UFS_DESC_IDN_UNIT,SCSI_MAX_LUNS},
		{UFS_QUERY_READ_DESC,1,0},
		{UFS_QUERY_READ_FLAG,4,0},
	};
	for(unsigned i=0;i<ARRAY_SIZE(refused);i++){
		blk_readonly_init(&q->readonly),q->readonly.enabled=true;q->readonly_device_init=false;
		memzero(q->request,QCOM_UFS_UPIU_SIZE);
		q->request[0]=UFS_UPIU_QUERY_REQ,q->request[5]=UFS_QUERY_FUNC_READ;
		q->request[12]=refused[i].op,q->request[13]=refused[i].idn,q->request[14]=refused[i].index;
		if(refused[i].op==UFS_QUERY_READ_DESC)q->request[19]=UFS_DESC_MAX_SIZE;
		check(qcom_ufs_readonly_issue(q,UFS_UTP_CMD_DEVICE_MANAGEMENT,UFS_UTP_DIR_NONE,0,NULL,NULL)==EROFS&&
			blk_readonly_stopped(&q->readonly),"a read outside the query list stops the firewall");
	}
	for(unsigned op=0;op<256;op++){
		if(op==UFS_QUERY_READ_DESC||op==UFS_QUERY_READ_FLAG||op==UFS_QUERY_SET_FLAG)continue;
		blk_readonly_init(&q->readonly),q->readonly.enabled=true;
		check(!qcom_ufs_prepare_query_flag(q->request,UFS_QUERY_SET_FLAG),"prepare disallowed query fixture");
		q->request[12]=op;
		check(qcom_ufs_readonly_issue(q,UFS_UTP_CMD_DEVICE_MANAGEMENT,UFS_UTP_DIR_NONE,0,NULL,NULL)==EROFS&&
			blk_readonly_stopped(&q->readonly),"attribute descriptor and other unsupported query operations stop");
	}
	for(unsigned idn=0;idn<256;idn++)if(idn!=UFS_QUERY_FDEVICEINIT){
		blk_readonly_init(&q->readonly),q->readonly.enabled=true;
		check(!qcom_ufs_prepare_query_flag(q->request,UFS_QUERY_SET_FLAG),"prepare disallowed flag fixture");
		q->request[13]=idn;
		check(qcom_ufs_readonly_issue(q,UFS_UTP_CMD_DEVICE_MANAGEMENT,UFS_UTP_DIR_NONE,0,NULL,NULL)==EROFS,
			"startup permission does not allow setting another flag");
	}
	scsi_command c={.device=&f->device,.cdb_len=10,.direction=SCSI_DATA_FROM_DEVICE,.data=f->buffer,.data_len=4096};
	c.cdb[0]=0x28,c.cdb[8]=1;
	for(unsigned mcq=0;mcq<2;mcq++)for(unsigned mutation=0;mutation<10;mutation++){
		blk_readonly_init(&q->readonly),q->readonly.enabled=true;q->readonly_pending=false;q->readonly_queued=q->readonly_issued=0;q->mcq_enabled=mcq;
		check(!qcom_ufs_readonly_queue(q,&c),"upper read accepted before encoded snapshot");
		memzero(q->request,QCOM_UFS_UPIU_SIZE);
		q->request[0]=UFS_UPIU_COMMAND,q->request[1]=UFS_UPIU_FLAG_READ;
		uint32_t n=ufs_be32(4096);memcpy(q->request+12,&n,4);memcpy(q->request+16,c.cdb,10);
		check(!qcom_ufs_prepare_utrd(q,UFS_UTP_CMD_SCSI,UFS_UTP_DIR_DEVICE_TO_HOST,4096,NULL,NULL),"encode a read descriptor");
		if(mutation==1)q->request[16]=0x2a;
		if(mutation==2)q->request[1]=UFS_UPIU_FLAG_WRITE;
		if(mutation==3)q->request[2]=1;
		if(mutation==4)q->utrd->header[2]=UFS_UTRD_CRYPTO_ENABLE;
		if(mutation==5)q->request[40]=1;
		if(mutation==6)q->utrd->header[3]^=6;
		if(mutation==7)q->prd->address^=1;
		if(mutation==8)q->prd->size^=1;
		if(mutation==9)q->utrd->prdt_length=0;
		r=qcom_ufs_readonly_issue(q,UFS_UTP_CMD_SCSI,UFS_UTP_DIR_DEVICE_TO_HOST,4096,NULL,NULL);
		check(mutation?r==EROFS&&!q->readonly_issued:!r&&q->readonly_issued==1,"common pre-doorbell guard stops substitution for both MCQ and legacy");
	}
	blk_readonly_init(&q->readonly),q->readonly.enabled=true;q->readonly_pending=false;
	check(qcom_ufs_readonly_issue(q,UFS_UTP_CMD_SCSI,UFS_UTP_DIR_DEVICE_TO_HOST,4096,NULL,NULL)==EROFS,"raw encoded command cannot bypass queue policy");
	check(!init(f),"new owned crypto descriptor fixture");
	check(!blk_crypto_profile_init(&q->crypto_profile,4),"initialize isolated UFS crypto profile");
	q->crypto_profile.private=f;q->crypto_profile.ll_ops=(blk_crypto_ll_ops){.keyslot_program=program,.keyslot_evict=evict};
	q->crypto_profile.key_types_supported=BLK_CRYPTO_KEY_TYPE_HW_WRAPPED;q->crypto_profile.max_dun_bytes_supported=8;
	q->crypto_profile.modes_supported[BLK_ENCRYPTION_MODE_AES_256_XTS]=4096;q->crypto_initialized=true;
	check(!blk_crypto_get_fresh_keyslot(&q->crypto_profile,&f->view.key,&other),"reserve isolated owned slot zero");
	c.crypt_key=&f->view.key;c.crypt_keyslot=other;c.cdb[5]=16;
	q->readonly_bound=true;q->readonly_start=128;q->readonly_sectors=129;q->readonly_lun=0;q->readonly_key=&f->view.key;
	for(unsigned mutation=0;mutation<5;mutation++){
		blk_readonly_init(&q->readonly),q->readonly.enabled=true;q->readonly_pending=false;
		c.crypt_dun[0]=0;c.crypt_dun[1]=0;c.cdb[5]=16;c.crypt_key=&f->view.key;
		if(mutation==1)c.crypt_dun[0]=16;
		if(mutation==2)c.crypt_dun[1]=1;
		if(mutation==3)c.cdb[5]=32;
		if(mutation==4)c.crypt_key=NULL;
		r=qcom_ufs_readonly_queue(q,&c);
		check(mutation?r==EROFS:!r,"only correct key, slot, range and partition-relative DUN pass");
	}
	blk_crypto_put_keyslot(other);
	check(!blk_crypto_evict_key(&q->crypto_profile,&f->view.key)&&!blk_crypto_profile_destroy(&q->crypto_profile)&&
		!blk_crypto_readonly_destroy(&f->view)&&!blk_crypto_profile_destroy(&f->profile),"release owned descriptor fixture");
	q->readonly_bound=false;
	f->device.lun=0xc4;c.crypt_key=NULL;c.crypt_keyslot=NULL;
	for(unsigned type=0;type<7;type++){
		blk_readonly_init(&q->readonly),q->readonly.enabled=true;q->readonly_pending=false;
		q->readonly_rpmb_size=256;q->readonly_rpmb_sense=true;q->readonly_rpmb_count=0;
		memzero(f->buffer,512);f->buffer[505]=48;f->buffer[507]=34;f->buffer[511]=type;
		memzero(c.cdb,sizeof(c.cdb));c.cdb_len=12;c.cdb[0]=0xb5;c.cdb[1]=0xec;c.cdb[3]=1;c.cdb[8]=2;
		c.direction=SCSI_DATA_TO_DEVICE;c.data_len=512;
		r=qcom_ufs_readonly_queue(q,&c);
		check(type==4?!r:r!=0,"RPMB firewall allows only authenticated READ requests, never counter key write or result-read");
	}
	blk_readonly_init(&q->readonly),q->readonly.enabled=true;q->readonly_pending=false;
	memzero(f->buffer,512);f->buffer[504]=1;f->buffer[505]=44;f->buffer[506]=0;f->buffer[507]=34;f->buffer[511]=4;
	check(!qcom_ufs_readonly_queue(q,&c),"RPMB read address uses 256-byte units in both halves of the device");
	for(unsigned mutation=0;mutation<4;mutation++){
		blk_readonly_init(&q->readonly),q->readonly.enabled=true;q->readonly_pending=false;
		memzero(f->buffer,512);f->buffer[505]=48;f->buffer[507]=34;f->buffer[511]=4;
		if(mutation==0)f->buffer[0]=1;
		if(mutation==1)f->buffer[507]=0;
		if(mutation==2){f->buffer[504]=1;f->buffer[505]=240;}
		if(mutation==3)q->readonly_rpmb_size=0;
		check(qcom_ufs_readonly_queue(q,&c)==EROFS,"RPMB unexpected bytes zero count range overflow or unknown size stop");
		q->readonly_rpmb_size=256;
	}
	blk_readonly_init(&q->readonly),q->readonly.enabled=true;q->readonly_pending=false;
	c.cdb[0]=0xa2;c.data_len=34U*512U;c.cdb[8]=0x44;c.direction=SCSI_DATA_FROM_DEVICE;
	check(qcom_ufs_readonly_queue(q,&c)==EROFS,"RPMB IN cannot run without a preceding accepted OUT");
	q->readonly_finished=true;
	check(qcom_ufs_readonly_queue(q,&c)==EROFS,"finished audit freezes physical submissions");
	bool parallel=false;
	for(unsigned i=0;i<ARRAY_SIZE(cpus_virt_map);i++)
		if(cpus_virt_map[i]&&cpus_virt_map[i]!=cpu_get_current()&&cpus_virt_map[i]->status==CPU_RUNNING)parallel=true;
	if(parallel){
		check(!mcq_submission_test(true),"real MCQ submission with coherent DMA");
		check(!mcq_submission_test(false),"real MCQ submission with uncached DMA");
	}else log_info("UFS MCQ submission model skipped: needs a second CPU");
out:
	free(descriptors);free(q);free(f);
	log_info("=== Storage read-only self test: %u passed, %u failed ===",passed,failed);
	#undef check
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(storage_readonly,"storage-readonly","Read-only crypto mapping and UFS firewall",storage_readonly_selftest,SELFTEST_DEFAULT);
