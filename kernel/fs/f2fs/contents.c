/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include "f2fs.h"

int f2fs_prepare_contents(optical_super*super,struct f2fs_tx*tx,const uint8_t*raw,
	uint32_t ino,f2fs_inode_crypt_ref**ref,blk_crypto_key*key){
	f2fs_volume*volume=f2fs_volume_of(super);
	bool advised;
	int r;
	if(!super||!raw||!ref||!key||!volume)return EINVAL;
	*ref=NULL;
	advised=(raw[2]&4U)!=0;
	if(!S_ISREG(optical_le16(raw)))return EOPNOTSUPP;
	r=tx?f2fs_inode_crypt_get(super,tx,ino,ref):
		f2fs_inode_crypt_from_node(super,NULL,ino,raw,ref);
	if(r==ENODATA)return advised?EUCLEAN:0;
	if(!(volume->feature&F2FS_FEATURE_ENCRYPT))return EUCLEAN;
	if(r)return r;
	if(raw[3]&F2FS_INLINE_DATA||optical_le32(raw+80)&F2FS_COMPR_FL)return EOPNOTSUPP;
	return fscrypt_prepare_blk_key((*ref)->info,key);
}

int f2fs_contents_ctx(fscrypt_inode_info*info,const blk_crypto_key*key,
	uint32_t logical,bio_crypt_ctx*ctx){
	uint8_t iv[16];
	uint64_t first=(uint64_t)logical<<(12-key->data_unit_size_bits);
	int r=fscrypt_generate_iv(info,first,iv);
	/* A hardware-wrapped key is read through its ICE keyslot, not software XTS. */
	const blk_crypto_key*hw=fscrypt_inode_hw_key(info);
	if(!r)*ctx=(bio_crypt_ctx){.bc_key=hw?:key,.bc_dun={optical_le64(iv),optical_le64(iv+8)},
		.software=!hw,.fscrypt_inode=info};
	return r;
}

int f2fs_crypt_read(f2fs_inode*inode,uint64_t offset,void*data,size_t length){
	f2fs_inode_crypt_ref*ref=NULL;
	blk_crypto_key key={0};
	uint8_t*page=NULL;
	int r=f2fs_prepare_contents(inode->super,NULL,inode->raw,inode->ino,&ref,&key);
	if(!r&&!ref)r=EUCLEAN;
	if(!r&&!(page=malloc(F2FS_BLOCK_SIZE)))r=ENOMEM;
	while(!r&&length){
		uint64_t logical=offset/F2FS_BLOCK_SIZE;
		size_t inside=offset%F2FS_BLOCK_SIZE,n=MIN(length,F2FS_BLOCK_SIZE-inside);
		uint32_t block;
		bio_crypt_ctx ctx;
		if(logical>UINT32_MAX){r=EFBIG;break;}
		if((r=f2fs_map_block(inode,logical,&block)))break;
		if(!block)memzero(data,n);
		else{
			if((r=f2fs_valid_block(inode->super,block))||
				(r=f2fs_contents_ctx(ref->info,&key,logical,&ctx))||
				(r=f2fs_contents_io(inode->super,BIO_READ,block,page,&ctx)))break;
			memcpy(data,page+inside,n);
		}
		data=(uint8_t*)data+n;offset+=n;length-=n;
	}
	f2fs_free(page,F2FS_BLOCK_SIZE);
	f2fs_inode_crypt_put(ref);
	f2fs_wipe(&key,sizeof(key));
	return r;
}
