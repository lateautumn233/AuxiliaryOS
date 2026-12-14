/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include<kernel/storage/crypto-readonly.h>
#include<kernel/crypt/crypto.h>
#include<kernel/core/log.h>

static const blk_crypto_key*find_fbe_key(const blk_crypto_readonly*v,const blk_crypto_key*key){
	if(!v||!key)return NULL;
	for(unsigned i=0;i<v->fbe_count;i++)
		if(v->fbe_slots[i]&&&v->fbe_keys[i]==key)return &v->fbe_keys[i];
	return NULL;
}

/* A per-file FBE read is IV_INO_LBLK_64: the DUN carries the inode in its high
 * word and must leave every word above the first pair zero. */
static bool valid_fbe_dun(const uint64_t dun[BLK_CRYPTO_DUN_ARRAY_SIZE]){
	if(!(dun[0]>>32))return false;
	for(unsigned i=1;i<BLK_CRYPTO_DUN_ARRAY_SIZE;i++)if(dun[i])return false;
	return true;
}

/* Refusals stop the UFS firewall of the source LUN, also once the view is published without a policy of its own */
static int submit(gendisk*disk,bio*b){
	blk_crypto_readonly*v=disk->private;
	bio child;
	const blk_crypto_key*key=&v->key;
	uint64_t dun[BLK_CRYPTO_DUN_ARRAY_SIZE]={b->sector/8U};
	int r;
	/* A flush has nothing to write back here, and a read that is not whole 4 KiB data units (a file system
	 * probe of a newly published view reads 512-byte sectors) cannot be decrypted: neither may stop the
	 * shared read-only firewall, which would end all UFS I/O. Any other non-read is a write: refused alone. */
	if(b->op==BIO_FLUSH&&!b->bytes){
		bio_endio(b,0);
		return 0;
	}
	if(b->op==BIO_READ&&!b->crypt_keyslot&&(!b->bytes||b->sector%8U||b->bytes%4096U)){
		bio_endio(b,EINVAL);
		return 0;
	}
	if(b->op!=BIO_READ||b->crypt_keyslot||!v->started){
		log_warn("crypto view refused op=%d sector=%llu bytes=%zu",(int)b->op,(unsigned long long)b->sector,
			(size_t)b->bytes);
		r=blk_readonly_reject(v->source->parent->readonly_policy);
		bio_endio(b,r?:EROFS);
		return 0;
	}
	/* A read tagged with an FBE content key goes through that key, not the
	 * metadata key; this is the inline-crypto passthrough dm-default-key does. */
	if(b->crypt_ctx){
		key=find_fbe_key(v,b->crypt_ctx->bc_key);
		if(!key||!valid_fbe_dun(b->crypt_ctx->bc_dun)){
			r=blk_readonly_refuse(v->source->parent->readonly_policy);
			bio_endio(b,r?:EROFS);
			return 0;
		}
		memcpy(dun,b->crypt_ctx->bc_dun,sizeof(dun));
	}
	child=(bio){.disk=v->source,.sector=b->sector,.op=BIO_READ,.vecs=b->vecs,.vec_count=b->vec_count,.bytes=b->bytes};
	r=bio_crypt_set_ctx(&child,key,dun);
	if(!r)r=submit_bio(&child);
	bio_crypt_free_ctx(&child);
	if(r)blk_readonly_refuse(v->source->parent->readonly_policy);
	bio_endio(b,r);
	return 0;
}

static const block_device_operations ops={.submit=submit};

int blk_crypto_readonly_init(blk_crypto_readonly*v,gendisk*source,const uint8_t*key,size_t size){
	gendisk*d;
	int r;
	if(!v||!source||!source->parent||!source->queue||!source->queue->crypto_profile||
		!source->parent->readonly_policy||!source->parent->readonly_policy->enabled||
		!source->logical_block_size||source->logical_block_size>4096U||4096U%source->logical_block_size||
		source->start_sector%8U||source->capacity<16U||source->capacity>UINT64_MAX/512U||size!=100U)return EINVAL;
	memzero(v,sizeof(*v));
	if((r=blk_crypto_init_key(&v->key,key,size,BLK_CRYPTO_KEY_TYPE_HW_WRAPPED,BLK_ENCRYPTION_MODE_AES_256_XTS,8,4096)))return r;
	if(!blk_crypto_config_supported(source->queue->crypto_profile,&v->key.crypto_cfg)){
		crypto_memzero(&v->key,sizeof(v->key));return ENOTSUP;
	}
	/* The view's own queue exposes the source's inline-crypto capabilities so
	 * f2fs can set FBE content contexts on reads routed through it. */
	if((r=blk_crypto_profile_init(&v->passthrough_profile,0))){
		crypto_memzero(&v->key,sizeof(v->key));return r;
	}
	blk_crypto_update_capabilities(&v->passthrough_profile,source->queue->crypto_profile);
	v->source=source;
	blk_queue_init(&v->queue);
	v->queue.crypto_profile=&v->passthrough_profile;
	d=&v->disk;
	d->capacity=source->capacity/8U*8U,d->logical_block_size=4096;
	d->read_only=true,d->hardware_read_only=true,d->no_partition_scan=true;
	d->readonly_policy=source->parent->readonly_policy;
	d->queue=&v->queue,d->ops=&ops,d->private=v;
	spinlock_init(&d->lifetime_lock);spinlock_init(&d->claim_lock);
	mutex_init(&d->raw_io_lock,"crypto-readonly");
	completion_init(&d->probe_idle,"crypto-readonly-idle");
	return 0;
}

int blk_crypto_readonly_start(blk_crypto_readonly*v){
	int r;
	if(!v||!v->source||v->attempted)return EINVAL;
	v->attempted=true;
	r=blk_crypto_get_fresh_keyslot(v->source->queue->crypto_profile,&v->key,&v->slot);
	if(!r){v->started=true;v->disk.registered=true;}
	return r;
}

int blk_crypto_readonly_init_fbe_key(blk_crypto_readonly*v,const uint8_t*key,size_t size,
	unsigned*index_out,const blk_crypto_key**key_out){
	unsigned idx;
	int r;
	if(!v||!v->started||!v->source||!key||!index_out||!key_out||size!=100U)return EINVAL;
	if(v->fbe_count>=BLK_CRYPTO_READONLY_MAX_FBE_KEYS)return ENOSPC;
	idx=v->fbe_count;
	r=blk_crypto_init_key(&v->fbe_keys[idx],key,size,BLK_CRYPTO_KEY_TYPE_HW_WRAPPED,BLK_ENCRYPTION_MODE_AES_256_XTS,8,4096);
	if(r)return r;
	if(!blk_crypto_config_supported(v->source->queue->crypto_profile,&v->fbe_keys[idx].crypto_cfg)){
		crypto_memzero(&v->fbe_keys[idx],sizeof(v->fbe_keys[idx]));
		return ENOTSUP;
	}
	v->fbe_count++;
	*index_out=idx;
	*key_out=&v->fbe_keys[idx];
	return 0;
}

int blk_crypto_readonly_start_fbe_key(blk_crypto_readonly*v,unsigned index){
	if(!v||!v->started||!v->source||index>=v->fbe_count||v->fbe_attempted[index])return EINVAL;
	v->fbe_attempted[index]=true;
	return blk_crypto_get_keyslot(v->source->queue->crypto_profile,&v->fbe_keys[index],&v->fbe_slots[index]);
}

int blk_crypto_readonly_destroy(blk_crypto_readonly*v){
	int r=0;
	if(!v||!v->source)return EINVAL;
	spinlock_lock(&v->disk.lifetime_lock);
	if(v->disk.in_flight||v->disk.openers||v->disk.shared_claim_count)r=EBUSY;
	else v->disk.removing=true,v->disk.registered=false;
	spinlock_unlock(&v->disk.lifetime_lock);
	if(r)return r;
	v->started=false;
	/* Drop every FBE slot and key first, then the metadata key; a failed
	 * eviction retains that key and is reported through teardown_error. */
	for(unsigned rev=v->fbe_count;rev>0;rev--){
		unsigned idx=rev-1U;
		if(v->fbe_slots[idx]){blk_crypto_put_keyslot(v->fbe_slots[idx]);v->fbe_slots[idx]=NULL;}
		if(v->fbe_attempted[idx]){
			int ev=blk_crypto_evict_key(v->source->queue->crypto_profile,&v->fbe_keys[idx]);
			if(ev){if(!v->teardown_error)v->teardown_error=ev;}
			else{v->fbe_attempted[idx]=false;crypto_memzero(&v->fbe_keys[idx],sizeof(v->fbe_keys[idx]));}
		}else crypto_memzero(&v->fbe_keys[idx],sizeof(v->fbe_keys[idx]));
	}
	if(v->slot){blk_crypto_put_keyslot(v->slot);v->slot=NULL;}
	if(v->attempted){
		int ev=blk_crypto_evict_key(v->source->queue->crypto_profile,&v->key);
		if(ev){if(!v->teardown_error)v->teardown_error=ev;}
		else{v->attempted=false;crypto_memzero(&v->key,sizeof(v->key));}
	}else crypto_memzero(&v->key,sizeof(v->key));
	if(v->teardown_error)return v->teardown_error;
	v->fbe_count=0;
	(void)blk_crypto_profile_destroy(&v->passthrough_profile);
	return 0;
}
