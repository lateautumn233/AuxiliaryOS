/* SPDX-License-Identifier: GPL-2.0 */
#include"ufs-qcom.h"

static bool qcom_ufs_range_valid(const qcom_ufs*q,size_t offset,size_t width){
	return q&&offset<=q->length&&width<=q->length-offset;
}

static int qcom_ufs_crypto_program(
	blk_crypto_profile*profile,const blk_crypto_key*key,unsigned slot
){
	qcom_ufs*q=profile?profile->private:NULL;
	int r;
	if(q&&q->readonly.enabled){
		bool allowed=false;
		if((r=mutex_lock(&q->host->lock)))return r;
		/* Slot 0 holds the metadata key; slots 1.. hold bound FBE content keys.
		 * Each (key,slot) may be programmed once while bound and not finished. */
		if(q->readonly_bound&&!q->readonly_finished&&!blk_readonly_stopped(&q->readonly)){
			if(!slot&&key==q->readonly_key&&!q->readonly_slot0_programmed){
				q->readonly_slot0_programmed=true;
				allowed=true;
			}else for(unsigned i=0;i<q->readonly_fbe_count;i++)
				if(key==q->readonly_fbe_keys[i]&&slot==q->readonly_fbe_slots[i]&&
					!q->readonly_fbe_programmed[i]){
					q->readonly_fbe_programmed[i]=true;
					allowed=true;
					break;
				}
		}
		if(!allowed){
			mutex_unlock(&q->host->lock);
			return blk_readonly_refuse(&q->readonly);
		}
		q->readonly_programs++;
		r=q->ice?qcom_ice_program_key(q->ice,slot,key):ENODEV;
		mutex_unlock(&q->host->lock);
		return r;
	}
	if(q&&q->ice)
		return qcom_ice_program_key(q->ice,slot,key);
	return ENODEV;
}

int qcom_ufs_crypto_evict(
	blk_crypto_profile*profile,const blk_crypto_key*key,unsigned slot
){
	qcom_ufs*q=profile?profile->private:NULL;
	int r;
	if(q&&q->readonly.enabled){
		bool allowed=false,metadata=false;
		unsigned fbe_idx=0;
		if((r=mutex_lock(&q->host->lock)))return r;
		/* Refuse before consuming anything while the hardware is busy or wedged. */
		if(!q->readonly_bound||q->readonly_evict_error||q->mcq_inflight||q->readonly_pending||
			(!(q->capabilities&UFS_CAP_LEGACY_REMOVED)&&qcom_ufs_read(q,UFS_REG_UTRL_DOORBELL))){
			mutex_unlock(&q->host->lock);return EBUSY;
		}
		/* The metadata slot or a bound FBE slot, each evicted once after it was
		 * programmed; the total clear count still gates readonly_finish. */
		if(!slot&&key==q->readonly_key&&q->readonly_slot0_programmed&&!q->readonly_slot0_cleared)
			allowed=true,metadata=true;
		else for(unsigned i=0;i<q->readonly_fbe_count;i++)
			if(key==q->readonly_fbe_keys[i]&&slot==q->readonly_fbe_slots[i]&&
				q->readonly_fbe_programmed[i]&&!q->readonly_fbe_cleared[i]){
				allowed=true;fbe_idx=i;break;
			}
		if(!allowed){mutex_unlock(&q->host->lock);return EBUSY;}
		r=q->ice?qcom_ice_evict_key(q->ice,slot):ENODEV;
		if(!r){
			q->readonly_clears++;
			if(metadata)q->readonly_slot0_cleared=true;
			else q->readonly_fbe_cleared[fbe_idx]=true;
		}
		else{
			q->readonly_evict_error=r;
			blk_readonly_refuse(&q->readonly);
			dev_error(q->dev,"RO slot %u clear failed r=%d program=%u clear=%u",
				slot,r,q->readonly_programs,q->readonly_clears);
		}
		mutex_unlock(&q->host->lock);
		return r;
	}
	if(q&&q->ice)
		return qcom_ice_evict_key(q->ice,slot);
	return ENODEV;
}

static int qcom_ufs_crypto_derive(
	blk_crypto_profile*profile,const uint8_t*ephemeral_key,size_t ephemeral_key_size,uint8_t secret[BLK_CRYPTO_SW_SECRET_SIZE]
){
	qcom_ufs*q=profile?profile->private:NULL;
	if(q&&q->ice)
		return qcom_ice_derive_sw_secret(q->ice,ephemeral_key,ephemeral_key_size,secret);
	return ENODEV;
}

static const blk_crypto_ll_ops qcom_ufs_crypto_ops={
	.keyslot_program=qcom_ufs_crypto_program,
	.keyslot_evict=qcom_ufs_crypto_evict,
	.derive_sw_secret=qcom_ufs_crypto_derive,
};

qcom_ufs*qcom_ufs_crypto_owner(blk_crypto_profile*profile){
	return profile&&profile->ll_ops.keyslot_program==qcom_ufs_crypto_program?profile->private:NULL;
}

int qcom_ufs_crypto_init(qcom_ufs*q){
	uint32_t capabilities;
	uint32_t entry;
	unsigned count;
	unsigned slots;
	unsigned modes=0;
	unsigned key_types;
	bool invalid;
	int r;
	if(unlikely(!q))return EINVAL;
	if(q->crypto_initialized||q->ice)return 0;
	if(!(q->capabilities&UFS_CAP_CRYPTO))return 0;
	errno=0,q->ice=qcom_ice_get(q->dev);
	if(!q->ice){
		r=errno?:ENOTSUP;
		/* The tree asks for no inline encryption. */
		if(r==ENOENT)return 0;
		if(r==ENOTSUP||r==ENODEV){
			dev_warn(q->dev,"inline encryption is unavailable");
			return 0;
		}
		return r;
	}
	key_types=qcom_ice_get_supported_key_type(q->ice);
	if(!key_types){
		dev_warn(q->dev,"inline encryption key programming is unavailable");
		return 0;
	}
	if(unlikely(!qcom_ufs_range_valid(q,UFS_REG_CRYPTO_CAPABILITIES,sizeof(uint32_t)))){
		r=ERANGE;
		goto fail_ice;
	}
	capabilities=qcom_ufs_read(q,UFS_REG_CRYPTO_CAPABILITIES);
	count=capabilities&0xffU;
	slots=((capabilities>>8)&0xffU)+1U;
	invalid=!qcom_ufs_range_valid(q,UFS_REG_CRYPTO_CAPABILITY,sizeof(uint32_t));
	invalid|=count>(q->length-UFS_REG_CRYPTO_CAPABILITY)/sizeof(uint32_t);
	if(unlikely(count&&invalid)){
		r=ERANGE;
		goto fail_ice;
	}
	if((r=blk_crypto_profile_init(&q->crypto_profile,slots))!=0)goto fail_ice;
	q->crypto_initialized=true;
	q->crypto_profile.ll_ops=qcom_ufs_crypto_ops;
	if(q->readonly.enabled){
		/* Read-only mode drops the generic ll_ops, but FBE still needs
		 * derive_sw_secret: a pure HWKM HKDF (no keyslot programming, no I/O) that
		 * yields the software secret for fscrypt filename/dirhash keys. */
		q->crypto_profile.ll_ops=(blk_crypto_ll_ops){
			.keyslot_program=qcom_ufs_crypto_program,.keyslot_evict=qcom_ufs_crypto_evict,
			.derive_sw_secret=qcom_ufs_crypto_derive,
		};
	}
	q->crypto_profile.private=q;
	q->crypto_profile.max_dun_bytes_supported=8;
	q->crypto_profile.key_types_supported=key_types;
	for(unsigned i=0;i<count;i++){
		entry=qcom_ufs_read(q,UFS_REG_CRYPTO_CAPABILITY+i*sizeof(uint32_t));
		if((entry&0xffU)!=UFS_CRYPTO_ALGORITHM_AES_XTS||((entry>>16)&0xffU)!=UFS_CRYPTO_KEY_SIZE_256)continue;
		modes|=((entry>>8)&0xffU)*512U;
	}
	if(!modes){
		dev_warn(q->dev,"ICE does not advertise AES-256-XTS");
		return qcom_ufs_crypto_release(q);
	}
	q->crypto_profile.modes_supported[BLK_ENCRYPTION_MODE_AES_256_XTS]=modes;
	dev_info(q->dev,"inline encryption has %u keyslots",slots);
	return 0;
fail_ice:
	qcom_ice_put(q->ice),q->ice=NULL;
	return r;
}

int qcom_ufs_crypto_release(qcom_ufs *q)
{
	int first = 0;
	int r;

	if (!q)
		return 0;
	if (q->crypto_initialized) {
		r = blk_crypto_profile_destroy(&q->crypto_profile);
		if (!r)
			q->crypto_initialized = false;
		else
			first = r;
	}
	if (q->ice) {
		r = qcom_ice_suspend(q->ice);
		if (r && r != ENODEV && !first)
			first = r;
		qcom_ice_put(q->ice);
		q->ice = NULL;
	}
	return first;
}
