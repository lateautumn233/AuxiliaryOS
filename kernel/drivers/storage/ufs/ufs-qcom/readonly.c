/* SPDX-License-Identifier: GPL-2.0-only */
#include"ufs-qcom.h"
#include<kernel/core/cmdline.h>
#include<kernel/storage/block-registry.h>
#include<kernel/storage/scsi-readonly.h>
#include<kernel/storage/ufs-readonly.h>
#include<stdio.h>

#ifdef CONFIG_FULL_SELFTEST
void(*qcom_ufs_readonly_test_window_validated)(void);
#endif

struct qcom_ufs_write_window_handle{
	uint64_t token,generation;
	qcom_ufs*q;const void*owner_cookie;
	gendisk*root,*target,*userdata;
	scsi_device*device;
	uint64_t diskseq,media_generation;
	uint64_t partition_generation;
	uint64_t userdata_start,userdata_sectors;
	uint32_t sector_size;
	unsigned target_lun;
	qcom_ufs_write_window_stage stage;
};
struct qcom_ufs_fs_verifier{
	uint64_t token;
	qcom_ufs*q;
	const void*owner_cookie;
	const blk_crypto_key*key;
	gendisk*root;
	bool used;
};
struct qcom_ufs_fs_verified_token{
	uint64_t token,generation;
	qcom_ufs*q;
	qcom_ufs_fs_verifier*verifier;
	gendisk*root,*userdata;
	scsi_device*device;
	gendisk*root_ref,*userdata_ref;
	scsi_device*device_ref;
	uint64_t diskseq,media_generation,partition_generation;
	uint64_t userdata_start,userdata_sectors;
	unsigned target_lun;
	uint32_t sector_size;
	sector_t fs_end;
	uint8_t userdata_guid[16];
	char userdata_name[QCOM_UFS_USERDATA_NAME_MAX+1U];
	bool committed,used;
};

static void window_state_clear(qcom_ufs*q,bool free_ranges);
static void token_refs_release(qcom_ufs_fs_verified_token*token){
	if(!token)return;
	if(token->device_ref)scsi_device_put(token->device_ref),token->device_ref=NULL;
	if(token->userdata_ref)blk_disk_put(token->userdata_ref),token->userdata_ref=NULL;
	if(token->root_ref)blk_disk_put(token->root_ref),token->root_ref=NULL;
}
static void last_reason(qcom_ufs*q,qcom_ufs_readonly_reason reason){
	if(q)q->readonly_last_reason=reason;
}

void qcom_ufs_readonly_init(qcom_ufs*q){
	char value[8];
	if(q->readonly.enabled)return;
	if(!cmdline_get_value(value,sizeof(value),"qcom_ufs.readonly")||strcmp(value,"1"))return;
	blk_readonly_init(&q->readonly);
	if(q->dev)dev_info(q->dev,"read-only firewall armed before discovery");
}

static int refuse_reason(qcom_ufs*q,qcom_ufs_readonly_reason reason){
	bool stopped=blk_readonly_stopped(&q->readonly);
	int r=blk_readonly_refuse(&q->readonly);
	q->readonly_last_reason=reason;
	if(q->readonly_window_open)q->readonly_window_refused++;
	if(!stopped&&q->dev)dev_error(q->dev,"read-only firewall STOP queued=%llu issued=%llu completed=%llu",
		(unsigned long long)q->readonly_queued,(unsigned long long)q->readonly_issued,
		(unsigned long long)q->readonly_completed);
	return r;
}

static int refuse(qcom_ufs*q){return refuse_reason(q,QCOM_UFS_RO_REASON_COMMAND);}

/* A request that would change the medium or its cache. Outside a write window it is refused alone: the
 * firewall goes on and the UFS keeps its state. */
static bool write_request(const scsi_command*c){
	return scsi_readonly_is_write_opcode(c->cdb[0])||c->cdb[0]==SCSI_OP_SYNCHRONIZE_CACHE||
		c->cdb[0]==0x91||c->direction==SCSI_DATA_TO_DEVICE;   /* SYNCHRONIZE CACHE(16), anything sending data */
}

static int find_readonly_fbe_slot(const qcom_ufs*q,const blk_crypto_key*key,unsigned*slot_out){
	if(!q||!key)return ENOENT;
	for(unsigned i=0;i<q->readonly_fbe_count;i++)
		if(q->readonly_fbe_keys[i]==key){*slot_out=q->readonly_fbe_slots[i];return 0;}
	return ENOENT;
}

static bool valid_wrapped_xts_key(const qcom_ufs*q,const blk_crypto_key*key){
	return q&&key&&key->size==100U&&key->crypto_cfg.key_type==BLK_CRYPTO_KEY_TYPE_HW_WRAPPED&&
		key->crypto_cfg.crypto_mode==BLK_ENCRYPTION_MODE_AES_256_XTS&&
		key->crypto_cfg.data_unit_size==4096U&&key->crypto_cfg.dun_bytes==8&&
		blk_crypto_config_supported(&q->crypto_profile,&key->crypto_cfg);
}

static gendisk*root_disk(gendisk*d){
	while(d&&d->parent)d=d->parent;
	return d;
}

static bool label_equal(const char*label,const char*value){
	size_t first=0,last,length;
	if(!label||!value)return false;
	length=strlen(label),last=length;
	while(first<last&&(label[first]==' '||label[first]=='\t'||label[first]=='\r'||label[first]=='\n'))first++;
	while(last>first&&(label[last-1]==' '||label[last-1]=='\t'||label[last-1]=='\r'||label[last-1]=='\n'))last--;
	if(last>first+2U&&label[last-2U]=='_'&&
		(label[last-1U]=='a'||label[last-1U]=='A'||label[last-1U]=='b'||label[last-1U]=='B'))last-=2;
	length=strlen(value);
	if(last-first!=length)return false;
	for(size_t i=0;i<length;i++){
		unsigned char left=(unsigned char)label[first+i],right=(unsigned char)value[i];
		if(left>='A'&&left<='Z')left=(unsigned char)(left-'A'+'a');
		if(right>='A'&&right<='Z')right=(unsigned char)(right-'A'+'a');
		if(left!=right)return false;
	}
	return true;
}

static bool partition_identity_matches(const gendisk*d,const char*name,
	const uint8_t*guid,size_t name_bytes){
	static const uint8_t zero[16];
	return d&&d->partition.scheme==BLK_PARTITION_GPT&&
		name&&guid&&name_bytes&&strlen(d->part_label)==name_bytes&&
		!memcmp(d->part_label,name,name_bytes)&&memcmp(guid,zero,sizeof(zero))&&
		!memcmp(d->partition.unique_guid,guid,sizeof(zero));
}

static bool partition_named(const gendisk*d,const char*name){
	return d&&partition_identity_matches(d,name,d->partition.unique_guid,strlen(name));
}

static bool denied_label(const char*label){
	static const char*const names[]={
		"rpmb","persist","modem","modemst1","modemst2","fsg","keymaster",
		"keymint","keystore","secdata","frp","devinfo","lenovolock","misc","super",
	};
	for(size_t i=0;i<ARRAY_SIZE(names);i++)if(label_equal(label,names[i]))return true;
	return false;
}

static bool range_overlaps(const gendisk*d,sector_t start,sector_t sectors){
	sector_t end,partition_end;
	if(!d||!sectors||start>UINT64_MAX-sectors||d->start_sector>UINT64_MAX-d->capacity)return true;
	end=start+sectors;
	partition_end=d->start_sector+d->capacity;
	return start<partition_end&&end>d->start_sector;
}

static int unique_partition(qcom_ufs*q,const char*name,scsi_device**device,
	gendisk**partition){
	scsi_device*found_device=NULL;
	gendisk*found=NULL;
	unsigned limit;
	if(!q||!q->host||!name||!device||!partition)return EINVAL;
	limit=MIN(q->host->max_lun,(unsigned)SCSI_MAX_LUNS);
	for(scsi_device*s=q->host->devices;s;s=s->next){
		gendisk*root;
		if(s->host!=q->host||s->target||s->lun>=limit)continue;
		root=&s->disk;
		for(unsigned i=0;i<BLOCK_MAX_PARTITIONS;i++){
			gendisk*p=root->partitions[i];
			if(!p||!partition_named(p,name))continue;
			if(p->parent!=root||!p->capacity||p->start_sector>root->capacity||
				p->capacity>root->capacity-p->start_sector)return EINVAL;
			if(found)return ENOTUNIQ;
			found=p,found_device=s;
		}
	}
	if(!found)return ENOENT;
	*device=found_device,*partition=found;
	return 0;
}

static int validate_staging_partitions(gendisk*root,gendisk*target,
	sector_t start,sector_t sectors,qcom_ufs_readonly_reason*reason){
	for(unsigned i=0;i<BLOCK_MAX_PARTITIONS;i++){
		gendisk*p=root->partitions[i];
		if(!p||p==target)continue;
		if(!range_overlaps(p,start,sectors))continue;
		if(reason)*reason=denied_label(p->part_label)?QCOM_UFS_RO_REASON_DENIED_PARTITION:
			QCOM_UFS_RO_REASON_OVERLAP;
		return EROFS;
	}
	return 0;
}

static qcom_ufs*window_owner(gendisk*d,const void*owner_cookie,scsi_device**device_out){
	gendisk*root=root_disk(d);
	scsi_device*s;
	scsi_device*live;
	qcom_ufs*q=NULL;
	if(device_out)*device_out=NULL;
	if(!root||!root->readonly_policy||!root->readonly_policy->enabled)return NULL;
	s=root->private;
	if(!s||!s->host||&s->disk!=root||s->host->hostdata==NULL)return NULL;
	q=s->host->hostdata;
	for(live=q->host?q->host->devices:NULL;live;live=live->next)
		if(live==s)break;
	if(!live)return NULL;
	(void)owner_cookie;
	if(!q||&q->readonly!=root->readonly_policy)return NULL;
	if(device_out)*device_out=s;
	return q;
}

static scsi_device*canonical_device(qcom_ufs*q,unsigned lun,gendisk*root){
	scsi_device*found=NULL;
	if(!q||!q->host||!root||lun>=q->host->max_lun||lun>=SCSI_MAX_LUNS)return NULL;
	for(scsi_device*s=q->host->devices;s;s=s->next){
		if(s->host!=q->host||s->target)continue;
		if(s->lun!=lun)continue;
		if(found)return NULL;
		found=s;
	}
	if(!found||&found->disk!=root||!found->online)return NULL;
	return found;
}

static uint32_t be32(const uint8_t*p){
	return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];
}

static uint64_t be64(const uint8_t*p){
	return (uint64_t)be32(p)<<32|be32(p+4);
}

static int validate_write_cdb(const scsi_command*c,uint64_t*lba,uint32_t*blocks){
	uint64_t address;
	uint64_t count;
	unsigned block;
	if(!c||!c->device||!lba||!blocks)return EINVAL;
	if(c->cdb_len!=6&&c->cdb_len!=10&&c->cdb_len!=12&&c->cdb_len!=16)return EROFS;
	if(c->cdb[0]!=SCSI_OP_SYNCHRONIZE_CACHE&&c->cdb[0]!=SCSI_OP_WRITE_10&&
		c->cdb[0]!=SCSI_OP_WRITE_16)return EROFS;
	block=c->device->sector_size;
	if(block<512U||block%512U)return EINVAL;
	*lba=0,*blocks=0;
	if(c->cdb[0]==SCSI_OP_SYNCHRONIZE_CACHE){
		static const uint8_t expected[10]={SCSI_OP_SYNCHRONIZE_CACHE};
		return c->cdb_len==sizeof(expected)&&!memcmp(c->cdb,expected,sizeof(expected))&&
			c->direction==SCSI_DATA_NONE&&!c->data_len?0:EROFS;
	}
	if(c->direction!=SCSI_DATA_TO_DEVICE||!c->data_len)return EROFS;
	if(c->cdb[0]==SCSI_OP_WRITE_10){
		uint8_t expected[10]={SCSI_OP_WRITE_10};
		if(c->cdb_len!=sizeof(expected)||(c->cdb[1]&~SCSI_RW_FUA))return EROFS;
		memcpy(expected+1,c->cdb+1,1);memcpy(expected+2,c->cdb+2,4);memcpy(expected+7,c->cdb+7,2);
		if(memcmp(c->cdb,expected,sizeof(expected)))return EROFS;
		address=be32(c->cdb+2),count=(uint32_t)c->cdb[7]<<8|c->cdb[8];
	}else if(c->cdb[0]==SCSI_OP_WRITE_16){
		uint8_t expected[16]={SCSI_OP_WRITE_16};
		if(c->cdb_len!=sizeof(expected)||(c->cdb[1]&~SCSI_RW_FUA))return EROFS;
		memcpy(expected+1,c->cdb+1,1);memcpy(expected+2,c->cdb+2,12);
		if(memcmp(c->cdb,expected,sizeof(expected)))return EROFS;
		address=be64(c->cdb+2),count=be32(c->cdb+10);
	}else return EROFS;
	if(!count||count>UINT32_MAX||count>SIZE_MAX/block||c->data_len!=(size_t)count*block||
		address>UINT64_MAX-count)return EROFS;
	*lba=address,*blocks=(uint32_t)count;
	return 0;
}

static bool window_identity_matches(const qcom_ufs*q,const scsi_command*c){
	scsi_device*device;
	gendisk*root;
	bool canonical;
	if(!q||!q->readonly_window_open||!c||!c->device)return false;
	device=c->device,canonical=device==q->readonly_window_device;
	if(!canonical&&device!=&q->readonly_device)return false;
	root=canonical?root_disk(&device->disk):q->readonly_window_disk;
	return device->host==q->host&&!device->target&&
		device->lun==q->readonly_window_lun&&device->lun<q->host->max_lun&&
		device->lun<SCSI_MAX_LUNS&&root==q->readonly_window_disk&&
		device->sector_size==q->readonly_window_sector_size&&
		device->disk.diskseq==q->readonly_window_diskseq&&
		root->diskseq==q->readonly_window_diskseq&&
		root->media_generation==q->readonly_window_media_generation&&
		root->partition_generation==q->readonly_window_partition_generation&&
		q->readonly_window_userdata&&q->readonly_window_userdata->parent==root&&
		q->readonly_window_userdata->start_sector==q->readonly_window_userdata_start&&
		q->readonly_window_userdata->capacity==q->readonly_window_userdata_sectors;
}

static bool window_range_contains(const qcom_ufs*q,sector_t start,sector_t sectors){
	sector_t end;
	if(!q||!sectors||start>UINT64_MAX-sectors)return false;
	end=start+sectors;
	if(!q->readonly_window_ranges)return false;
	for(unsigned i=0;i<q->readonly_window_range_count;i++){
		sector_t range_start=q->readonly_window_ranges[i].start;
		sector_t range_sectors=q->readonly_window_ranges[i].sectors;
		if(range_start<=UINT64_MAX-range_sectors&&start>=range_start&&
			end<=range_start+range_sectors)return true;
	}
	return false;
}

static int validate_window_write(qcom_ufs*q,const scsi_command*c,
	uint64_t*lba,uint32_t*blocks){
	uint64_t sector,sectors;
	int r;
	if(!window_identity_matches(q,c))
		return last_reason(q,QCOM_UFS_RO_REASON_WRONG_ROOT),EROFS;
	r=validate_write_cdb(c,lba,blocks);
	if(r)return last_reason(q,c->cdb[0]==0x42?QCOM_UFS_RO_REASON_UNMAP:
		QCOM_UFS_RO_REASON_COMMAND),r;
	if(c->cdb[0]==SCSI_OP_SYNCHRONIZE_CACHE)return 0;
	if(*lba>UINT64_MAX/(c->device->sector_size/512U))return EROFS;
	sector=*lba*(c->device->sector_size/512U),sectors=c->data_len/512U;
	if(sector>UINT64_MAX-sectors)return EROFS;
	if(!window_range_contains(q,sector,sectors))
		return last_reason(q,QCOM_UFS_RO_REASON_OUT_OF_RANGE),EROFS;
	if(c->crypt_key||c->crypt_keyslot)
		return last_reason(q,QCOM_UFS_RO_REASON_COMMAND),EROFS;
	return 0;
}

static int validate(qcom_ufs*q,const scsi_command*c,uint64_t*lba,uint32_t*blocks){
	unsigned lun=c->device->lun,block=c->device->sector_size;
	uint64_t sector,sectors,end;
	int r;
	*lba=0,*blocks=0;
	if(lun==UFS_UPIU_RPMB_WLUN){
		const uint8_t*p=c->data;
		if(qcom_ufs_rpmb_validate(c))return last_reason(q,QCOM_UFS_RO_REASON_RPMB),EROFS;
		if(c->cdb[0]==3)return q->readonly_rpmb_sense?EROFS:0;
		if(!q->readonly_rpmb_sense)return EROFS;
		if(c->cdb[0]==0xa2)return q->readonly_rpmb_count&&
			c->data_len==(size_t)q->readonly_rpmb_count*RPMB_FRAME_SIZE?0:EROFS;
		unsigned address=(unsigned)p[504]<<8|p[505],count=(unsigned)p[506]<<8|p[507];
		return c->cdb[0]!=0xb5||q->readonly_rpmb_count||p[510]||p[511]!=RPMB_REQ_READ||!count||
			!q->readonly_rpmb_size||(uint64_t)address+count>(uint64_t)q->readonly_rpmb_size*2U?EROFS:0;
	}
	if(q->readonly_window_open&&
		(c->direction==SCSI_DATA_TO_DEVICE||c->cdb[0]==SCSI_OP_SYNCHRONIZE_CACHE))
		return validate_window_write(q,c,lba,blocks);
	if(lun>=SCSI_MAX_LUNS&&!(lun==UFS_UPIU_REPORT_LUNS_WLUN&&c->cdb[0]==0xa0))return EROFS;
	if(c->cdb[0]==0xa0&&lun!=UFS_UPIU_REPORT_LUNS_WLUN)return EROFS;
	r=scsi_readonly_validate(c->cdb,c->cdb_len,c->direction,c->data_len,block,lba,blocks);
	if(r)return r;
	if(!*blocks)return c->crypt_key||c->crypt_keyslot?EROFS:0;
	if(*lba>UINT64_MAX/(block/512U))return EROFS;
	sector=*lba*(block/512U),sectors=c->data_len/512U;
	if(sector>UINT64_MAX-sectors)return EROFS;
	end=sector+sectors;
	if(q->readonly_bound&&lun==q->readonly_lun&&sector<q->readonly_start+q->readonly_sectors&&end>q->readonly_start){
		unsigned slot_idx,fbe_slot;
		/* A read of the bound partition without its key only returns ciphertext: refuse it alone (EACCES),
		 * the firewall goes on. Block-device probes of a published userdata view read the raw partition. */
		if(c->direction==SCSI_DATA_FROM_DEVICE&&!c->crypt_key&&!c->crypt_keyslot)return EACCES;
		if(q->readonly_finished||sector<q->readonly_start||end>q->readonly_start+q->readonly_sectors||
			(sector-q->readonly_start)%8U||sectors%8U||!c->crypt_key||!c->crypt_keyslot||
			!blk_crypto_keyslot_matches(c->crypt_keyslot,&q->crypto_profile,c->crypt_key))return EROFS;
		for(unsigned i=1;i<BLK_CRYPTO_DUN_ARRAY_SIZE;i++)if(c->crypt_dun[i])return EROFS;
		slot_idx=blk_crypto_keyslot_index(c->crypt_keyslot);
		/* The metadata key reads slot 0 with a linear DUN; an FBE content key
		 * reads its own slot with an IV_INO_LBLK_64 DUN (inode in the high word). */
		if(c->crypt_key==q->readonly_key){
			if(slot_idx||c->crypt_dun[0]!=(sector-q->readonly_start)/8U)return EROFS;
		}else if(!find_readonly_fbe_slot(q,c->crypt_key,&fbe_slot)){
			if(slot_idx!=fbe_slot||!(c->crypt_dun[0]>>32))return EROFS;
		}else return EROFS;
	}else if(c->crypt_key||c->crypt_keyslot)return EROFS;
	return 0;
}

int qcom_ufs_readonly_queue_locked(qcom_ufs*q,const scsi_command*c){
	uint64_t lba;
	uint32_t blocks;
	qcom_ufs_readonly_reason reason;
	int r=0;
	if(!q->readonly.enabled)return 0;
	if(q->readonly_window_closing){r=refuse_reason(q,QCOM_UFS_RO_REASON_CLOSED);goto out;}
	if(blk_readonly_stopped(&q->readonly)||q->readonly_finished){r=EROFS;goto out;}
	if(q->readonly_pending){r=refuse_reason(q,QCOM_UFS_RO_REASON_BUSY);goto out;}
	if(!c||!c->device||!c->cdb_len||c->cdb_len>sizeof(c->cdb)||
		c->data_len>QCOM_UFS_BOUNCE_SIZE||!!c->data_len!=!!c->data){
		r=refuse(q);goto out;
	}
	q->readonly_last_reason=QCOM_UFS_RO_REASON_NONE;
	if(c->device->lun!=UFS_UPIU_RPMB_WLUN&&!q->readonly_window_open&&write_request(c)){
		if(!q->readonly_writes_refused++&&q->dev)
			dev_warn(q->dev,"read-only firewall: write request refused (lun %u opcode %#x)",
				(unsigned)c->device->lun,c->cdb[0]);
		r=blk_readonly_reject(&q->readonly)?:EROFS;
		goto out;
	}
	r=validate(q,c,&lba,&blocks);
	if(r==EACCES){
		if(!q->readonly_raw_refused++&&q->dev)
			dev_warn(q->dev,"read-only firewall: raw read of the bound partition refused (lun %u opcode %#x lba %llu)",
				(unsigned)c->device->lun,c->cdb[0],(unsigned long long)lba);
		r=EROFS;
		goto out;
	}
	if(r){
		reason=c->device->lun==0xc4?QCOM_UFS_RO_REASON_RPMB:q->readonly_last_reason;
		r=refuse_reason(q,reason?reason:QCOM_UFS_RO_REASON_COMMAND);
		goto out;
	}
	q->readonly_command=*c;
	q->readonly_device=*c->device;
	q->readonly_command.device=&q->readonly_device;
	q->readonly_pending=true,q->readonly_queued++;
	if(q->readonly_window_open)q->readonly_window_queued++;
	q->readonly_last_reason=QCOM_UFS_RO_REASON_NONE;
out:
	return r;
}

/* Name the UPIU a firewall stop refused: the STOP line alone says nothing of it. */
static int refuse_upiu(qcom_ufs*q,unsigned type){
	if(q->dev&&!blk_readonly_stopped(&q->readonly))
		dev_error(q->dev,"read-only firewall refuses UPIU %#x (type %u): function %#x opcode %#x idn %#x index %#x",
			q->request[0],type,q->request[5],q->request[12],q->request[13],q->request[14]);
	return refuse(q);
}

/*
 * Read-only queries: the device descriptor, string descriptors, descriptor 7,
 * any logical unit's unit descriptor (the RPMB one included), and the
 * fDeviceInit and write-protect enable flags. Writing a flag is refused but
 * for the initial fDeviceInit set.
 */
static bool query_read_allowed(const uint8_t*request){
	if(request[12]==UFS_QUERY_READ_DESC)
		return request[5]==UFS_QUERY_FUNC_READ&&
			((request[13]==UFS_DESC_IDN_DEVICE&&!request[14])||
			(request[13]==UFS_DESC_IDN_STRING&&request[14])||
			(request[13]==7&&!request[14])||
			(request[13]==UFS_DESC_IDN_UNIT&&(request[14]<SCSI_MAX_LUNS||request[14]==0xc4)));
	if(request[12]==UFS_QUERY_READ_FLAG)
		return request[5]==UFS_QUERY_FUNC_READ&&!request[14]&&
			(request[13]==UFS_QUERY_FDEVICEINIT||request[13]==UFS_QUERY_FPOWERONWPEN||
			request[13]==UFS_QUERY_FPERMANENTWPEN);
	return false;
}

int qcom_ufs_readonly_issue_locked(qcom_ufs*q,unsigned type,unsigned direction,size_t bytes,
	blk_crypto_keyslot*slot,const uint64_t*dun){
	scsi_command c;
	uint8_t request[32]={0},header[16]={0};
	uint64_t lba;
	uint32_t blocks,value;
	unsigned expected_direction;
	int r=0;
	if(!q->readonly.enabled)return 0;
	if(blk_readonly_stopped(&q->readonly)){r=EROFS;goto out;}
	/* Management traffic is separately limited to baseline volatile init/reads. */
	if(type==UFS_UTP_CMD_DEVICE_MANAGEMENT){
		if(q->readonly_window_open){r=refuse_upiu(q,type);goto out;}
		if(direction||bytes||slot||dun||q->readonly_bound){r=refuse_upiu(q,type);goto out;}
		if(q->request[0]==UFS_UPIU_NOP_OUT){
			request[0]=UFS_UPIU_NOP_OUT;
		}else if(q->request[0]==UFS_UPIU_QUERY_REQ){
			request[0]=UFS_UPIU_QUERY_REQ;
			request[5]=q->request[5];request[12]=q->request[12];
			request[13]=q->request[13];request[14]=q->request[14];
			if(request[12]==UFS_QUERY_READ_DESC){
				if(!query_read_allowed(request)){r=refuse_upiu(q,type);goto out;}
				request[19]=UFS_DESC_MAX_SIZE;
			}else if(request[12]==UFS_QUERY_READ_FLAG){
				if(!query_read_allowed(request)){r=refuse_upiu(q,type);goto out;}
			}else{
				/* Only the initial hardware bring-up can set fDeviceInit. */
				if(request[13]!=UFS_QUERY_FDEVICEINIT||request[14]||request[12]!=UFS_QUERY_SET_FLAG||
					request[5]!=UFS_QUERY_FUNC_WRITE||!q->readonly_device_init||q->readonly_init_set)
					{r=refuse_upiu(q,type);goto out;}
			}
		}else{r=refuse_upiu(q,type);goto out;}
		if(memcmp(request,q->request,sizeof(request))){r=refuse_upiu(q,type);goto out;}
		for(size_t i=sizeof(request);i<QCOM_UFS_UPIU_SIZE;i++)if(q->request[i]){r=refuse_upiu(q,type);goto out;}
		if(request[0]==UFS_UPIU_QUERY_REQ&&request[12]==UFS_QUERY_SET_FLAG)q->readonly_init_set=true;
		goto out;
	}
	if(type!=UFS_UTP_CMD_SCSI||!q->readonly_pending){r=refuse(q);goto out;}
	c=q->readonly_command;
	expected_direction=c.direction==SCSI_DATA_FROM_DEVICE?UFS_UTP_DIR_DEVICE_TO_HOST:
		c.direction==SCSI_DATA_TO_DEVICE?UFS_UTP_DIR_HOST_TO_DEVICE:UFS_UTP_DIR_NONE;
	request[0]=UFS_UPIU_COMMAND;
	request[1]=c.direction==SCSI_DATA_FROM_DEVICE?UFS_UPIU_FLAG_READ:
		c.direction==SCSI_DATA_TO_DEVICE?UFS_UPIU_FLAG_WRITE:0;
	request[2]=c.device->lun;
	value=ufs_be32(c.data_len);memcpy(request+12,&value,4);
	memcpy(request+16,c.cdb,c.cdb_len);
	if(direction!=expected_direction||bytes!=c.data_len||slot!=c.crypt_keyslot||
		memcmp(request,q->request,sizeof(request))||!!dun!=!!c.crypt_key||
		(dun&&memcmp(dun,c.crypt_dun,sizeof(c.crypt_dun)))){r=refuse(q);goto out;}
	if(c.device->lun==0xc4)c.data=q->bounce;
	if(validate(q,&c,&lba,&blocks)){r=refuse(q);goto out;}
	/* Verify the encoded crypto selection, independently of the upper context. */
	header[3]=(q->hci_version==UFS_HCI_VERSION_10||q->hci_version==UFS_HCI_VERSION_11?UFS_UTP_CMD_SCSI:UFS_UTP_CMD_NATIVE)<<4|direction<<1;
	header[8]=UFS_OCS_INVALID;
	if(slot){
		header[0]=blk_crypto_keyslot_index(slot);header[2]=UFS_UTRD_CRYPTO_ENABLE;
		value=ufs_le32(dun[0]);memcpy(header+4,&value,4);
		value=ufs_le32(dun[0]>>32);memcpy(header+12,&value,4);
	}
	if(memcmp(header,q->utrd->header,sizeof(header))){r=refuse(q);goto out;}
	if(q->utrd->command_desc_base!=ufs_le64(q->descriptors_dma+QCOM_UFS_UCD_OFFSET)||
		q->utrd->response_upiu_length!=ufs_le16(QCOM_UFS_UPIU_SIZE/4U)||
		q->utrd->response_upiu_offset!=ufs_le16(QCOM_UFS_RESPONSE_OFFSET/4U)||
		q->utrd->prdt_offset!=ufs_le16(QCOM_UFS_PRDT_OFFSET/4U)||
		q->utrd->prdt_length!=ufs_le16(bytes?1U:0U)||
		(bytes&&(q->prd->address!=ufs_le64(q->bounce_dma)||q->prd->reserved||q->prd->size!=ufs_le32(bytes-1U)))){r=refuse(q);goto out;}
	for(size_t i=sizeof(request);i<QCOM_UFS_UPIU_SIZE;i++)if(q->request[i]){r=refuse(q);goto out;}
	if(c.device->lun==0xc4){
		const uint8_t*p=c.data;
		if(c.cdb[0]==3)q->readonly_rpmb_sense=true;
		else if(c.cdb[0]==0xb5)q->readonly_rpmb_count=(unsigned)p[506]<<8|p[507];
	}
	q->readonly_pending=false,q->readonly_issued++;
	if(q->readonly_window_open){
		q->readonly_window_issued++;
		if(c.cdb[0]==SCSI_OP_SYNCHRONIZE_CACHE)q->readonly_window_syncs++;
		else q->readonly_window_writes++;
	}
	if(c.device->lun<SCSI_MAX_LUNS){
		unsigned lun=c.device->lun,op=c.cdb[0];
		q->readonly_lun_count[lun]++;
		q->readonly_mutations[lun][0]+=op==0x0a||op==0x2a||op==0xaa||op==0x8a||op==0x41||op==0x93;
		q->readonly_mutations[lun][1]+=direction==UFS_UTP_DIR_HOST_TO_DEVICE;
		q->readonly_mutations[lun][2]+=op==0x42;
		q->readonly_mutations[lun][3]+=op==0x35||op==0x91;
	}
	if(q->dev)dev_debug(q->dev,"RO issue=%llu host=%u target=0 lun=%#x op=%#x dir=%u bytes=%zu lba=%llu blocks=%u crypto=%u slot=%u dun=%llu",
		(unsigned long long)q->readonly_issued,q->host?q->host->host_no:0,c.device->lun,c.cdb[0],direction,bytes,
		(unsigned long long)lba,blocks,!!slot,slot?blk_crypto_keyslot_index(slot):0,
		(unsigned long long)(dun?dun[0]:0));
out:
	return r;
}

void qcom_ufs_readonly_complete_locked(qcom_ufs*q,const scsi_command*c,int result){
	unsigned key=0,asc=0,ascq=0;
	if(!q->readonly.enabled)return;
	if(c->sense_len>=14&&((c->sense[0]&0x7eU)==0x70U)){
		key=c->sense[2]&15U;asc=c->sense[12];ascq=c->sense[13];
	}else if(c->sense_len>=4&&(c->sense[0]&0x7eU)==0x72U){
		key=c->sense[1]&15U;asc=c->sense[2];ascq=c->sense[3];
	}
	q->readonly_completed++;
	if(q->readonly_window_open)q->readonly_window_completed++;
	if(q->dev)dev_debug(q->dev,"RO complete=%llu r=%d ocs=%u upiu=%u scsi=%u sense=%u/%u/%u resid=%zu",
		(unsigned long long)q->readonly_completed,result,q->utrd?q->utrd->header[8]&15U:0,
		q->response?q->response[6]:0,c->status,key,asc,ascq,c->resid);
	if((q->readonly_window_open||q->readonly_bound||c->device->lun==0xc4)&&
		(result||c->resid))refuse(q);
	if(c->device->lun==0xc4&&(c->cdb[0]==0xa2||result||c->resid))q->readonly_rpmb_count=0;
}

int qcom_ufs_readonly_queue(qcom_ufs*q,const scsi_command*c){
	int r=mutex_lock(&q->host->lock);
	if(r)return r;
	r=qcom_ufs_readonly_queue_locked(q,c);
	mutex_unlock(&q->host->lock);
	return r;
}

int qcom_ufs_readonly_issue(qcom_ufs*q,unsigned type,unsigned direction,size_t bytes,
	blk_crypto_keyslot*slot,const uint64_t*dun){
	int r=mutex_lock(&q->host->lock);
	if(r)return r;
	r=qcom_ufs_readonly_issue_locked(q,type,direction,bytes,slot,dun);
	mutex_unlock(&q->host->lock);
	return r;
}

void qcom_ufs_readonly_complete(qcom_ufs*q,const scsi_command*c,int result){
	if(!mutex_lock(&q->host->lock))qcom_ufs_readonly_complete_locked(q,c,result),mutex_unlock(&q->host->lock);
}

static qcom_ufs*owner(gendisk*d){
	blk_crypto_profile*p;
	qcom_ufs*q;
	if(!d||!d->queue||!(p=d->queue->crypto_profile))return NULL;
	/* Compare the policy before interpreting the provider's private object. */
	if(!d->parent||!d->parent->readonly_policy||!d->parent->readonly_policy->enabled)return NULL;
	q=qcom_ufs_crypto_owner(p);
	if(!q||&q->crypto_profile!=p||&q->readonly!=d->parent->readonly_policy||!q->host||
		q->host->template!=&qcom_ufs_scsi_template)return NULL;
	return q;
}

static bool readonly_partition(const gendisk*d,const char*label,const char*partuuid){
	static const uint8_t zero[16]={0};
	const uint8_t*g;
	char uuid[37];
	if(!d||!partuuid||!d->parent||d->parent->parent||!d->parent->identity||
		!d->parent->identity->scsi_valid||d->parent->identity->scsi_target||d->parent->identity->scsi_lun||
		d->partition.scheme!=BLK_PARTITION_GPT||strcmp(d->part_label,label)||
		!d->start_sector||d->start_sector%8U||d->capacity<16U||d->capacity%8U||
		d->capacity>UINT64_MAX/512U||d->start_sector>d->parent->capacity||
		d->capacity>d->parent->capacity-d->start_sector)return false;
	g=d->partition.unique_guid;
	if(!memcmp(g,zero,sizeof(zero)))return false;
	snprintf(uuid,sizeof(uuid),"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		g[3],g[2],g[1],g[0],g[5],g[4],g[7],g[6],g[8],g[9],g[10],g[11],g[12],g[13],g[14],g[15]);
	return !strcmp(uuid,partuuid);
}

bool qcom_ufs_readonly_userdata(const gendisk*d,const char*partuuid){
	return readonly_partition(d,"userdata",partuuid);
}

bool qcom_ufs_readonly_metadata(const gendisk*metadata,const gendisk*userdata,const char*partuuid){
	if(!userdata||!readonly_partition(metadata,"metadata",partuuid)||metadata->parent!=userdata->parent||
		!memcmp(metadata->partition.unique_guid,userdata->partition.unique_guid,sizeof(metadata->partition.unique_guid)))
		return false;
	if(metadata->start_sector<userdata->start_sector)
		return metadata->capacity<=userdata->start_sector-metadata->start_sector;
	return userdata->capacity<=metadata->start_sector-userdata->start_sector;
}

bool qcom_ufs_readonly_ready(gendisk*d){
	qcom_ufs*q=owner(d);
	char partuuid[38];
	blk_crypto_config config={.crypto_mode=BLK_ENCRYPTION_MODE_AES_256_XTS,.data_unit_size=4096,
		.dun_bytes=8,.key_type=BLK_CRYPTO_KEY_TYPE_HW_WRAPPED};
	return q&&cmdline_get_value(partuuid,sizeof(partuuid),"qcom_ufs.userdata_partuuid")&&
		qcom_ufs_readonly_userdata(d,partuuid)&&
		q->crypto_profile.num_slots&&blk_crypto_config_supported(&q->crypto_profile,&config)&&
		!blk_readonly_stopped(&q->readonly)&&!q->readonly_bound&&!q->readonly_finished&&
		!q->readonly_fs_verified&&!q->readonly_s11_used&&!q->readonly_stage&&
		!q->readonly_window_open&&!q->readonly_window_closing;
}

int qcom_ufs_readonly_bind(gendisk*d,const blk_crypto_key*key){
	qcom_ufs*q=owner(d);
	scsi_device*s;
	int r;
	if(!q||!key||!qcom_ufs_readonly_ready(d))return EROFS;
	if(!valid_wrapped_xts_key(q,key))return EROFS;
	if((r=mutex_lock(&q->host->lock)))return r;
	for(s=q->host->devices;s&&&s->disk!=d->parent;s=s->next);
	if(q->readonly_bound||q->readonly_finished||q->readonly_fs_verified||q->readonly_s11_used||
		q->readonly_stage||q->readonly_window_open||q->readonly_window_closing||
		!s||s->target||s->lun||!s->sector_size||s->sector_size>4096U||
		4096U%s->sector_size||d->start_sector%8U||!q->crypto_initialized||q->mcq_inflight||
		blk_readonly_stopped(&q->readonly))r=EROFS;
	else{
		q->readonly_key=key,q->readonly_start=d->start_sector,q->readonly_sectors=d->capacity;
		q->readonly_lun=s->lun,q->readonly_block_size=s->sector_size,q->readonly_bound=true;
		q->readonly_slot0_programmed=false,q->readonly_slot0_cleared=false;
		q->readonly_fbe_count=0;
		r=0;
		if(q->dev)dev_debug(q->dev,"RO bind lun=%u start=%llu sectors=%llu block=%u slot=0",s->lun,
			(unsigned long long)q->readonly_start,(unsigned long long)q->readonly_sectors,s->sector_size);
	}
	mutex_unlock(&q->host->lock);
	return r;
}

int qcom_ufs_readonly_bind_fbe(gendisk*d,const blk_crypto_key*key){
	qcom_ufs*q=owner(d);
	int r;
	if(!q||!key||!q->readonly_bound||q->readonly_finished||blk_readonly_stopped(&q->readonly)||
		!valid_wrapped_xts_key(q,key))return EROFS;
	if((r=mutex_lock(&q->host->lock)))return r;
	if(!q->crypto_initialized||q->mcq_inflight||key==q->readonly_key||
		q->readonly_fbe_count>=QCOM_UFS_READONLY_MAX_FBE_KEYS||
		q->readonly_fbe_count+1U>=q->crypto_profile.num_slots)r=EROFS;
	else{
		unsigned slot_check;
		if(!find_readonly_fbe_slot(q,key,&slot_check))r=EEXIST;
		else{
			unsigned idx=q->readonly_fbe_count++;
			unsigned slot=idx+1U;
			q->readonly_fbe_keys[idx]=key;
			q->readonly_fbe_slots[idx]=slot;
			q->readonly_fbe_programmed[idx]=false;
			q->readonly_fbe_cleared[idx]=false;
			r=0;
			if(q->dev)dev_debug(q->dev,"RO bind FBE lun=%u slot=%u count=%u",q->readonly_lun,slot,q->readonly_fbe_count);
		}
	}
	mutex_unlock(&q->host->lock);
	return r;
}

int qcom_ufs_readonly_finish(gendisk*d,const blk_crypto_key*key){
	qcom_ufs*q=owner(d);
	int r;
	if(!q||!q->readonly_bound||q->readonly_key!=key)return EINVAL;
	if((r=mutex_lock(&q->host->lock)))return r;
	r=q->mcq_inflight||q->readonly_pending||q->readonly_window_open||
		q->readonly_evict_error||q->readonly_programs!=q->readonly_clears?EBUSY:0;
	if(!r){
		q->readonly_finished=true;
		if(q->readonly_fs_verifier)q->readonly_fs_verifier->used=true,
			q->readonly_fs_verifier=NULL;
		if(q->readonly_fs_verified_token)q->readonly_fs_verified_token->used=true,
			token_refs_release(q->readonly_fs_verified_token),
			q->readonly_fs_verified_token=NULL;
		q->readonly_key=NULL;
		for(unsigned i=0;i<QCOM_UFS_READONLY_MAX_FBE_KEYS;i++)q->readonly_fbe_keys[i]=NULL;
		q->readonly_fbe_count=0;
		if(q->readonly_queued!=q->readonly_issued||q->readonly_issued!=q->readonly_completed||
			q->readonly_lun||blk_readonly_stopped(&q->readonly))r=EROFS;
		for(unsigned i=0;i<SCSI_MAX_LUNS;i++)if(q->readonly_lun_count[i]){
			uint64_t*m=q->readonly_mutations[i];
			if(m[0]||m[1]||m[2]||m[3])r=EROFS;
			if(q->dev)dev_debug(q->dev,"RO audit lun=%u submitted=%llu WRITE=%llu TO_DEVICE=%llu UNMAP=%llu SYNC=%llu",i,
				(unsigned long long)q->readonly_lun_count[i],(unsigned long long)m[0],
				(unsigned long long)m[1],(unsigned long long)m[2],(unsigned long long)m[3]);
		}
		if(q->dev)dev_debug(q->dev,"RO audit queued=%llu issued=%llu completed=%llu refused=%llu program=%u clear=%u r=%d",
			(unsigned long long)q->readonly_queued,(unsigned long long)q->readonly_issued,
			(unsigned long long)q->readonly_completed,(unsigned long long)q->readonly.refused,
			q->readonly_programs,q->readonly_clears,r);
	}
	mutex_unlock(&q->host->lock);
	return r;
}

/* The bound key stays for a view kept until the EFI handoff (qcom_ufs.userdata_view): the controller may then be
 * stopped with it bound. qcom_ufs_handoff_stop still requires nothing in flight and no write window. */
int qcom_ufs_readonly_retain(gendisk*d,const blk_crypto_key*key){
	qcom_ufs*q=owner(d);
	int r;
	if(!q||!key||!q->readonly_bound||q->readonly_finished||q->readonly_key!=key)return EINVAL;
	if((r=mutex_lock(&q->host->lock)))return r;
	q->readonly_retained=true;
	mutex_unlock(&q->host->lock);
	return 0;
}

int qcom_ufs_readonly_arm_fs_verified(gendisk*d,const blk_crypto_key*key,
	const void*owner_cookie,qcom_ufs_fs_verifier**verifier){
	qcom_ufs*q=window_owner(d,owner_cookie,NULL);
	qcom_ufs_fs_verifier*created;
	int r=0;
	if(!q||!key||!owner_cookie||!verifier||!q->readonly_bound||q->readonly_key!=key||
		q->readonly_finished||q->readonly_fs_verified||q->readonly_s11_used||
		q->readonly_fs_verifier||q->readonly_window_open||
		q->readonly_window_closing)return EROFS;
	*verifier=NULL;
	if((r=mutex_lock(&q->host->lock))!=0)return r;
	if(!q->readonly_bound||q->readonly_key!=key||q->readonly_finished||
		q->readonly_fs_verified||q->readonly_s11_used||q->readonly_fs_verifier||
		q->readonly_window_open||q->readonly_window_closing){r=EROFS;goto out;}
	created=zalloc(sizeof(*created));
	if(!created){r=ENOMEM;goto out;}
	created->q=q,created->owner_cookie=owner_cookie,created->key=key;
	created->root=root_disk(d),created->token=++q->readonly_window_token;
	q->readonly_fs_verifier=created;
	*verifier=created;
	q->readonly_last_reason=QCOM_UFS_RO_REASON_NONE;
out:
	mutex_unlock(&q->host->lock);
	return r;
}

int qcom_ufs_readonly_disarm_fs_verified(gendisk*d,qcom_ufs_fs_verifier*verifier){
	qcom_ufs*q=window_owner(d,NULL,NULL);
	int r=0;
	if(!q||!verifier||verifier->q!=q)return EINVAL;
	if((r=mutex_lock(&q->host->lock))!=0)return r;
	if(verifier->used||q->readonly_fs_verifier!=verifier)r=EINVAL;
	else verifier->used=true,q->readonly_fs_verifier=NULL;
	mutex_unlock(&q->host->lock);
	return r;
}

int qcom_ufs_readonly_begin_fs_verified(gendisk*d,qcom_ufs_fs_verifier*verifier,
	const qcom_ufs_fs_verified_info*info,qcom_ufs_fs_verified_token**token){
	qcom_ufs*q=window_owner(d,NULL,NULL);
	qcom_ufs_fs_verified_token*created=NULL;
	qcom_ufs_fs_verified_info in;
	scsi_device*device=NULL,*userdata_device=NULL;
	gendisk*root,*target=NULL;
	sector_t old_end;
	uint64_t ratio;
	int r=0;
	if(!q||!verifier||!info||!token||verifier->q!=q||verifier->used||
		!q->readonly_bound||q->readonly_key!=verifier->key||q->readonly_finished)
		return EROFS;
	*token=NULL;
	memcpy(&in,info,sizeof(in));
	if(!in.userdata_name_len||in.userdata_name_len>QCOM_UFS_USERDATA_NAME_MAX||
		in.userdata_name[in.userdata_name_len]||
		in.userdata_name_len!=strlen(in.userdata_name)||!in.fs_end)return EINVAL;
	root=root_disk(d);
	if(!root||d!=root)return EINVAL;
	if((r=mutex_lock(&q->host->lock))!=0)return r;
	if(verifier->used||q->readonly_fs_verifier!=verifier||q->readonly_fs_verified_token||
		q->readonly_fs_verified||q->readonly_finished||q->readonly_s11_used||
		q->readonly_window_open||q->readonly_window_closing||
		!q->readonly_bound||q->readonly_key!=verifier->key){r=EROFS;goto out;}
	device=canonical_device(q,in.target_lun,root);
	if(!device||!root->registered||!device->online){r=EROFS;goto out;}
	r=unique_partition(q,"userdata",&userdata_device,&target);
	if(r==ENOTUNIQ){r=EINVAL;goto out;}
	if(r||userdata_device!=device||!target||target->parent!=root){r=EROFS;goto out;}
	if(!partition_identity_matches(target,in.userdata_name,in.userdata_guid,in.userdata_name_len)){
		r=EROFS;
		goto out;
	}
	if(!root->logical_block_size||root->logical_block_size%BLOCK_SECTOR_SIZE){
		r=EINVAL;
		goto out;
	}
	ratio=root->logical_block_size/BLOCK_SECTOR_SIZE;
	if(!ratio||!device->sector_size||device->sector_size>4096U||
		device->sector_size%BLOCK_SECTOR_SIZE||root->logical_block_size!=device->sector_size){
		r=EROFS;
		goto out;
	}
	if(!target->capacity||target->start_sector>root->capacity||
		target->capacity>root->capacity-target->start_sector){r=EROFS;goto out;}
	old_end=target->start_sector+target->capacity;
	if(in.fs_end<=target->start_sector||in.fs_end>old_end){r=ERANGE;goto out;}
	created=zalloc(sizeof(*created));
	if(!created){r=ENOMEM;goto out;}
	created->q=q,created->verifier=verifier,created->root=root,created->userdata=target;
	created->device=device,created->target_lun=device->lun;
	created->root_ref=blk_disk_get(root);
	created->userdata_ref=blk_disk_get(target);
	created->device_ref=scsi_device_get(device);
	if(!created->root_ref||!created->userdata_ref||!created->device_ref){r=ENODEV;goto out;}
	created->diskseq=root->diskseq,created->media_generation=root->media_generation;
	created->partition_generation=root->partition_generation;
	created->userdata_start=target->start_sector,created->userdata_sectors=target->capacity;
	created->sector_size=device->sector_size,created->fs_end=in.fs_end;
	memcpy(created->userdata_guid,target->partition.unique_guid,sizeof(created->userdata_guid));
	strlcpy(created->userdata_name,target->part_label,sizeof(created->userdata_name));
	created->token=++q->readonly_window_token;
	created->generation=q->readonly_window_generation;
	q->readonly_fs_verified_token=created;
	*token=created,created=NULL;
	q->readonly_last_reason=QCOM_UFS_RO_REASON_NONE;
out:
	if(created)token_refs_release(created),free(created);
	mutex_unlock(&q->host->lock);
	return r;
}

int qcom_ufs_readonly_commit_fs_verified(gendisk*d,qcom_ufs_fs_verified_token*token){
	qcom_ufs*q=window_owner(d,NULL,NULL);
	int r=0;
	if(!q||!token||token->q!=q||token->used||token->committed||!token->verifier||
		token->verifier->q!=q||token->verifier->used||token->root!=root_disk(d)||
		q->readonly_fs_verifier!=token->verifier)return EINVAL;
	if((r=mutex_lock(&q->host->lock))!=0)return r;
	if(token->q!=q||token->used||token->committed||q->readonly_fs_verified_token!=token||
		token->root!=root_disk(d)||q->readonly_fs_verifier!=token->verifier||
		!q->readonly_bound||q->readonly_key!=token->verifier->key||
		q->readonly_fs_verified||q->readonly_window_open||
		q->readonly_window_closing||q->readonly_finished){
		r=EINVAL;goto invalid;
	}
	q->readonly_fs_verified=true,token->committed=true;
	q->readonly_last_reason=QCOM_UFS_RO_REASON_NONE;
	goto out;
invalid:
	token->used=true;
	if(q->readonly_fs_verified_token==token)q->readonly_fs_verified_token=NULL;
	token_refs_release(token);
out:
	mutex_unlock(&q->host->lock);
	return r;
}

static qcom_ufs_write_window_handle*window_handle_alloc(qcom_ufs*q,const void*owner_cookie,
	gendisk*root,gendisk*target,gendisk*userdata,scsi_device*device,
	qcom_ufs_write_window_stage stage,uint64_t token,uint64_t generation){
	qcom_ufs_write_window_handle*h=zalloc(sizeof(*h));
	if(h)h->q=q,h->owner_cookie=owner_cookie,h->root=root,h->target=target,
		h->userdata=userdata,h->device=device,h->target_lun=device->lun,
		h->diskseq=root->diskseq,h->media_generation=root->media_generation,
		h->partition_generation=root->partition_generation,
		h->userdata_start=userdata->start_sector,h->userdata_sectors=userdata->capacity,
		h->sector_size=device->sector_size,h->stage=stage,h->token=token,
		h->generation=generation;
	return h;
}

static bool window_handle_valid(const qcom_ufs*q,const qcom_ufs_write_window_handle*h,
	gendisk*root,gendisk*target,qcom_ufs_write_window_stage stage){
	return q&&h&&q->readonly_window_handle==h&&h->q==q&&h->root==root&&
		h->target==target&&h->stage==stage&&h->device==q->readonly_window_device&&
		h->device->host==q->host&&h->target_lun==q->readonly_window_lun&&
		h->userdata==q->readonly_window_userdata&&h->diskseq==q->readonly_window_diskseq&&
		h->media_generation==q->readonly_window_media_generation&&
		h->partition_generation==q->readonly_window_partition_generation&&
		h->sector_size==q->readonly_window_sector_size&&
		h->userdata_start==q->readonly_window_userdata_start&&
		h->userdata_sectors==q->readonly_window_userdata_sectors&&
		h->token==q->readonly_window_token&&h->generation==q->readonly_window_generation;
}

static void window_refs_release(qcom_ufs*q){
	if(q->readonly_window_device_ref)scsi_device_put(q->readonly_window_device_ref),
		q->readonly_window_device_ref=NULL;
	if(q->readonly_window_userdata_ref)blk_disk_put(q->readonly_window_userdata_ref),
		q->readonly_window_userdata_ref=NULL;
	if(q->readonly_window_disk_ref)blk_disk_put(q->readonly_window_disk_ref),
		q->readonly_window_disk_ref=NULL;
}

static void window_state_clear(qcom_ufs*q,bool free_ranges){
	q->readonly_window_stage=0;
	q->readonly_window_start=q->readonly_window_sectors=0;
	q->readonly_window_lun=0;
	q->readonly_window_disk=q->readonly_window_target=NULL;
	q->readonly_window_userdata=NULL,q->readonly_window_device=NULL;
	q->readonly_window_diskseq=q->readonly_window_media_generation=0;
	q->readonly_window_partition_generation=0;
	q->readonly_window_userdata_start=q->readonly_window_userdata_sectors=0;
	q->readonly_window_sector_size=0;
	q->readonly_window_token=0;
	q->readonly_window_owner_cookie=NULL;
	q->readonly_window_open=false;
	q->readonly_window_closing=false;
	q->readonly_window_handle=NULL;
	window_refs_release(q);
	if(free_ranges)free(q->readonly_window_ranges),
		q->readonly_window_ranges=NULL,q->readonly_window_range_count=0;
}

qcom_ufs_readonly_reason qcom_ufs_readonly_last_reason(gendisk*d){
	qcom_ufs*q=window_owner(d,NULL,NULL);
	return q?q->readonly_last_reason:QCOM_UFS_RO_REASON_WRONG_ROOT;
}

int qcom_ufs_readonly_open_window(gendisk*d,const void*owner_cookie,
	qcom_ufs_write_window_stage stage,sector_t start,sector_t sectors,
	qcom_ufs_write_window_handle**handle){
	qcom_ufs*q=window_owner(d,owner_cookie,NULL);
	(void)stage;(void)start;(void)sectors;
	if(handle)*handle=NULL;
	if(q)last_reason(q,QCOM_UFS_RO_REASON_WRONG_STAGE);
	return EOPNOTSUPP;
}

int qcom_ufs_readonly_open_s11_window(gendisk*d,qcom_ufs_fs_verified_token*auth,
	const qcom_ufs_s11_window*window,qcom_ufs_write_window_handle**handle){
	scsi_device*device=NULL;
	qcom_ufs_s11_window w;
	qcom_ufs*q=window_owner(d,NULL,NULL);
	scsi_device*userdata_device=NULL;
	gendisk*root,*target=NULL;
	gendisk*disk_ref=NULL,*userdata_ref=NULL;
	scsi_device*device_ref=NULL;
	sector_t ratio,old_end;
	qcom_ufs_readonly_reason reason;
	qcom_ufs_write_window_handle*created=NULL;
	int r=0;
	if(!q||!d||!window||!auth||!handle||!q->readonly.enabled)return EROFS;
	*handle=NULL;
	memcpy(&w,window,sizeof(w));
	root=root_disk(d);
	if(!root)return EINVAL;
	if((r=mutex_lock(&q->host->lock))!=0)return r;
	if(d!=root){r=EINVAL;goto out;}
	if(q->readonly_window_open||q->readonly_window_closing||
		q->readonly_finished||blk_readonly_stopped(&q->readonly)){r=EBUSY;goto out;}
	if(q->readonly_s11_used||q->readonly_stage||q->readonly_window_handle)
		{r=EOPNOTSUPP;goto out;}
	if(!q->readonly_fs_verified||!auth->committed||auth->used||auth->q!=q||
		auth->root!=root||q->readonly_fs_verified_token!=auth){
		r=ENOTCONN,last_reason(q,QCOM_UFS_RO_REASON_NOT_FS_VERIFIED);goto out;
	}
	device=canonical_device(q,w.target_lun,root);
	if(!device||!root->registered||!device->online){
		r=EROFS,last_reason(q,QCOM_UFS_RO_REASON_WRONG_ROOT);goto out;
	}
	if(!root->logical_block_size||root->logical_block_size%BLOCK_SECTOR_SIZE)
		{r=EINVAL,last_reason(q,QCOM_UFS_RO_REASON_OUT_OF_RANGE);goto out;}
	ratio=root->logical_block_size/BLOCK_SECTOR_SIZE;
	if(!ratio||!root->diskseq||!device->sector_size||device->sector_size>4096U||
		device->sector_size%BLOCK_SECTOR_SIZE||root->logical_block_size!=device->sector_size){
		r=EROFS,last_reason(q,QCOM_UFS_RO_REASON_WRONG_ROOT);goto out;
	}
	if(!auth->userdata||auth->userdata->parent!=root||
		strcmp(auth->userdata_name,auth->userdata->part_label)||
		memcmp(auth->userdata_guid,auth->userdata->partition.unique_guid,
			sizeof(auth->userdata_guid))){
		r=EROFS,last_reason(q,QCOM_UFS_RO_REASON_WRONG_ROOT);goto out;
	}
	r=unique_partition(q,"userdata",&userdata_device,&target);
	if(r==ENOTUNIQ){r=EROFS,last_reason(q,QCOM_UFS_RO_REASON_OVERLAP);goto out;}
	if(r){r=ENOENT,last_reason(q,QCOM_UFS_RO_REASON_USERDATA_PARSE);goto out;}
	if(userdata_device!=device||target->parent!=root||!target->capacity||
		target->start_sector>root->capacity||
		target->capacity>root->capacity-target->start_sector){
		r=EROFS,last_reason(q,QCOM_UFS_RO_REASON_WRONG_ROOT);goto out;
	}
	if(device->lun!=q->readonly_lun||target->start_sector!=q->readonly_start||
		target->capacity!=q->readonly_sectors){
		r=EROFS,last_reason(q,QCOM_UFS_RO_REASON_WRONG_ROOT);goto out;
	}
	if(auth->target_lun!=device->lun||auth->device!=device||auth->userdata!=target||
		auth->diskseq!=root->diskseq||auth->media_generation!=root->media_generation||
		auth->partition_generation!=root->partition_generation||
		auth->sector_size!=device->sector_size||
		auth->userdata_start!=target->start_sector||
		auth->userdata_sectors!=target->capacity||
		strcmp(auth->userdata_name,target->part_label)||
		memcmp(auth->userdata_guid,target->partition.unique_guid,sizeof(auth->userdata_guid))){
		r=EROFS,last_reason(q,QCOM_UFS_RO_REASON_WRONG_ROOT);goto out;
	}
	disk_ref=blk_disk_get(root);
	userdata_ref=blk_disk_get(target);
	device_ref=scsi_device_get(device);
	if(!disk_ref||!userdata_ref||!device_ref){r=ENODEV;goto out;}
	old_end=target->start_sector+target->capacity;
	if(w.new_end<auth->fs_end){
		r=ERANGE,last_reason(q,QCOM_UFS_RO_REASON_OUT_OF_RANGE);goto out;
	}
	if(!ratio||w.new_end%ratio||w.old_end%ratio||
		w.new_end<=target->start_sector||w.new_end>=old_end||
		w.old_end!=old_end||!w.range_count||
		w.range_count>QCOM_UFS_S11_MAX_RANGES){
		r=ERANGE,last_reason(q,QCOM_UFS_RO_REASON_OUT_OF_RANGE);goto out;
	}
	if(root->capacity<34U*ratio||root->capacity<33U*ratio||
		w.new_end<34U*ratio||w.old_end>root->capacity-33U*ratio){
		r=ERANGE,last_reason(q,QCOM_UFS_RO_REASON_OUT_OF_RANGE);goto out;
	}
	for(unsigned i=0;i<w.range_count;i++){
		sector_t start=w.ranges[i].start,sectors=w.ranges[i].sectors,end;
		if(start%ratio||sectors%ratio||!sectors||start>UINT64_MAX-sectors){
			r=EINVAL,last_reason(q,QCOM_UFS_RO_REASON_OUT_OF_RANGE);goto out;
		}
		end=start+sectors;
		if(start<w.new_end||end>w.old_end){
			r=ERANGE,last_reason(q,QCOM_UFS_RO_REASON_OUT_OF_RANGE);goto out;
		}
		reason=QCOM_UFS_RO_REASON_OVERLAP;
		if(validate_staging_partitions(root,target,start,sectors,&reason)){
			r=EROFS,last_reason(q,reason);goto out;
		}
		for(unsigned j=0;j<i;j++){
			sector_t previous=w.ranges[j].start,previous_end;
			if(previous>UINT64_MAX-w.ranges[j].sectors){r=ERANGE;goto out;}
			previous_end=previous+w.ranges[j].sectors;
			if(start<previous_end&&end>previous){r=EINVAL;goto out;}
		}
	}
#ifdef CONFIG_FULL_SELFTEST
	if(qcom_ufs_readonly_test_window_validated)qcom_ufs_readonly_test_window_validated();
#endif
	q->readonly_window_ranges=malloc(sizeof(*q->readonly_window_ranges)*w.range_count);
	if(!q->readonly_window_ranges){r=ENOMEM;goto out;}
	memcpy(q->readonly_window_ranges,w.ranges,sizeof(*q->readonly_window_ranges)*w.range_count);
	blk_readonly_range block_ranges[QCOM_UFS_S11_MAX_RANGES];
	for(unsigned i=0;i<w.range_count;i++)block_ranges[i]=(blk_readonly_range){
		q->readonly_window_ranges[i].start,q->readonly_window_ranges[i].sectors};
	created=window_handle_alloc(q,auth,root,root,target,device,
		QCOM_UFS_WRITE_WINDOW_S11,++q->readonly_window_token,
		q->readonly_window_generation);
	if(!created){
		r=ENOMEM;
		goto out;
	}
	spinlock_lock(&root->lifetime_lock);
	if(root->in_flight||root->partition_generation!=auth->partition_generation){
		spinlock_unlock(&root->lifetime_lock);
		r=EBUSY;
		goto out;
	}
	if((r=blk_readonly_window_begin_ranges(&q->readonly,root,block_ranges,w.range_count))!=0){
		spinlock_unlock(&root->lifetime_lock);
		goto out;
	}
	q->readonly_window_disk_ref=disk_ref,disk_ref=NULL;
	q->readonly_window_userdata_ref=userdata_ref,userdata_ref=NULL;
	q->readonly_window_device_ref=device_ref,device_ref=NULL;
	q->readonly_window_stage=QCOM_UFS_WRITE_WINDOW_S11;
	q->readonly_window_start=0,q->readonly_window_sectors=root->capacity;
	q->readonly_window_lun=device->lun,q->readonly_window_disk=root;
	q->readonly_window_target=root,q->readonly_window_userdata=target;
	q->readonly_window_device=device,q->readonly_window_diskseq=root->diskseq;
	q->readonly_window_media_generation=root->media_generation;
	q->readonly_window_partition_generation=root->partition_generation;
	q->readonly_window_sector_size=device->sector_size;
	q->readonly_window_userdata_start=target->start_sector;
	q->readonly_window_userdata_sectors=target->capacity;
	q->readonly_window_range_count=w.range_count;
	q->readonly_window_queued=0,q->readonly_window_issued=0;
	q->readonly_window_completed=0,q->readonly_window_writes=0;
	q->readonly_window_syncs=0,q->readonly_window_refused=0;
	q->readonly_window_open=true;
	q->readonly_window_handle=created;
	q->readonly_window_owner_cookie=auth;
	q->readonly_s11_used=true,q->readonly_stage=QCOM_UFS_WRITE_WINDOW_S11;
	spinlock_unlock(&root->lifetime_lock);
	auth->used=true;
	if(q->readonly_fs_verified_token==auth)q->readonly_fs_verified_token=NULL;
	token_refs_release(auth);
	q->readonly_last_reason=QCOM_UFS_RO_REASON_NONE;
	*handle=created,created=NULL;
	if(q->dev)dev_info(q->dev,"RO window open stage=%u lun=%u new_end=%llu old_end=%llu ranges=%u",
		QCOM_UFS_WRITE_WINDOW_S11,device->lun,(unsigned long long)w.new_end,
		(unsigned long long)w.old_end,w.range_count);
out:
	if(r){
		if(q->readonly_window_ranges&&!q->readonly_window_open)
			free(q->readonly_window_ranges),q->readonly_window_ranges=NULL;
		if(device_ref)scsi_device_put(device_ref);
		if(userdata_ref)blk_disk_put(userdata_ref);
		if(disk_ref)blk_disk_put(disk_ref);
		if(auth&&auth->q==q&&q->readonly_fs_verified_token==auth){
			auth->used=true,q->readonly_fs_verified_token=NULL;
			token_refs_release(auth);
		}
	}
	free(created);
	mutex_unlock(&q->host->lock);
	return r;
}

int qcom_ufs_readonly_close_window(qcom_ufs_write_window_handle*handle){
	qcom_ufs*q;
	qcom_ufs_fs_verified_token*token;
	int r=0;
	if(!handle||!handle->token)return EINVAL;
	q=handle->q;
	if(!q||!q->host)return last_reason(q,QCOM_UFS_RO_REASON_HANDLE),EINVAL;
	if((r=mutex_lock(&q->host->lock))!=0)return r;
	if(!window_handle_valid(q,handle,q->readonly_window_disk,q->readonly_window_target,
		q->readonly_window_stage)){r=EINVAL;goto out;}
	if(q->readonly_pending||q->readonly_window_queued!=q->readonly_window_issued||
		q->readonly_window_issued!=q->readonly_window_completed){
		q->readonly_window_closing=true;
		blk_readonly_refuse(&q->readonly);
		q->readonly_last_reason=QCOM_UFS_RO_REASON_BUSY;
		r=EBUSY;goto out;
	}
	blk_readonly_window_end(&q->readonly);
	q->readonly_window_open=false;
	if(q->dev)dev_info(q->dev,"RO window audit stage=%u queued=%llu issued=%llu completed=%llu WRITE=%llu SYNC=%llu refused=%llu r=%d",
		q->readonly_window_stage,(unsigned long long)q->readonly_window_queued,
		(unsigned long long)q->readonly_window_issued,(unsigned long long)q->readonly_window_completed,
		(unsigned long long)q->readonly_window_writes,(unsigned long long)q->readonly_window_syncs,
		(unsigned long long)q->readonly_window_refused,r);
	window_state_clear(q,true);
	q->readonly_window_generation++;
	q->readonly_finished=true,q->readonly_s11_used=true;
	if(q->readonly_fs_verifier)q->readonly_fs_verifier->used=true,
		q->readonly_fs_verifier=NULL;
	token=q->readonly_fs_verified_token;
	if(token&&token->q==q)token->used=true,q->readonly_fs_verified_token=NULL;
	handle->token=0;
out:
	if(r==EINVAL)q->readonly_last_reason=QCOM_UFS_RO_REASON_HANDLE;
	mutex_unlock(&q->host->lock);
	return r;
}

void qcom_ufs_readonly_teardown(qcom_ufs*q){
	qcom_ufs_fs_verified_token*token;
	int locked=0;
	if(!q)return;
	if(q->host)locked=!mutex_lock(&q->host->lock);
	if(q->readonly.enabled)blk_readonly_refuse(&q->readonly);
	q->readonly_finished=true,q->readonly_s11_used=true;
	if(q->readonly_fs_verifier)q->readonly_fs_verifier->used=true,
		q->readonly_fs_verifier=NULL;
	token=q->readonly_fs_verified_token;
	if(token)token->used=true,token_refs_release(token),
		q->readonly_fs_verified_token=NULL;
	if(q->readonly_window_handle)q->readonly_window_handle->token=0,
		q->readonly_window_handle->q=NULL;
	window_state_clear(q,true);
	if(q->readonly_window_generation!=UINT64_MAX)q->readonly_window_generation++;
	q->readonly_last_reason=QCOM_UFS_RO_REASON_CLOSED;
	if(locked)mutex_unlock(&q->host->lock);
}

bool qcom_ufs_readonly_window_allows(gendisk*d){
	qcom_ufs*q=window_owner(d,NULL,NULL);
	return q&&!q->readonly_window_closing&&!blk_readonly_stopped(&q->readonly)&&
		q->readonly_window_open&&d==q->readonly_window_target;
}
