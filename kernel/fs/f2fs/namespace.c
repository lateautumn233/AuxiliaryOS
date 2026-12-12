/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "f2fs"
#include <kernel/fs/f2fs-namespace.h>
#include <kernel/time/timer.h>
#include <kernel/task/perm.h>
#include "f2fs.h"
#include "write.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define NS_INODE_MODE 0U
#define NS_INODE_ADVISE 2U
#define NS_INODE_INLINE 3U
#define NS_INODE_LINKS 12U
#define NS_INODE_SIZE 16U
#define NS_INODE_ATIME 32U
#define NS_INODE_CTIME 40U
#define NS_INODE_MTIME 48U
#define NS_INODE_ATIME_NSEC 56U
#define NS_INODE_CTIME_NSEC 60U
#define NS_INODE_MTIME_NSEC 64U
#define NS_INODE_DEPTH 72U
#define NS_INODE_XATTR_NID 76U
#define NS_INODE_FLAGS 80U
#define NS_INODE_PARENT 84U
#define NS_INODE_DIR_LEVEL 348U
#define NS_INODE_EXTRA_SIZE 360U
#define NS_INODE_INLINE_XATTR_SIZE 362U
#define NS_INLINE_DATA_OFFSET F2FS_INODE_ADDR_OFFSET
#define NS_XATTR_VALID_SIZE F2FS_NODE_FOOTER_OFFSET
#define NS_XATTR_NODE_OFFSET (UINT32_MAX>>3)
#define NS_FADVISE_ENCRYPTED 0x04U
#define NS_XATTR_CONTEXT_NAME "c"

static uint16_t ns_le16(const uint8_t*data){
	return (uint16_t)data[0]|((uint16_t)data[1]<<8);
}

static uint32_t ns_le32(const uint8_t*data){
	return (uint32_t)data[0]|((uint32_t)data[1]<<8)|
		((uint32_t)data[2]<<16)|((uint32_t)data[3]<<24);
}

static void ns_put_le16(uint8_t*data,uint16_t value){
	data[0]=(uint8_t)value;
	data[1]=(uint8_t)(value>>8);
}

static void ns_put_le32(uint8_t*data,uint32_t value){
	data[0]=(uint8_t)value;
	data[1]=(uint8_t)(value>>8);
	data[2]=(uint8_t)(value>>16);
	data[3]=(uint8_t)(value>>24);
}

static void ns_put_le64(uint8_t*data,uint64_t value){
	ns_put_le32(data,(uint32_t)value);
	ns_put_le32(data+4,(uint32_t)(value>>32));
}

static bool ns_bit_test(const uint8_t*bitmap,size_t bit){
	return bitmap[bit/8U]&(1U<<(bit&7U));
}

static void ns_bit_set(uint8_t*bitmap,size_t bit){
	bitmap[bit/8U]|=(uint8_t)(1U<<(bit&7U));
}

static void ns_bit_clear(uint8_t*bitmap,size_t bit){
	bitmap[bit/8U]&=(uint8_t)~(1U<<(bit&7U));
}

static int ns_name_check(const uint8_t*name,size_t length,bool encrypted){
	if(!name||!length)return EINVAL;
	if(length>F2FS_NS_NAME_MAX)return ENAMETOOLONG;
	if(encrypted)return 0;
	for(size_t i=0;i<length;i++)
		if(!name[i]||name[i]=='/')return EINVAL;
	return 0;
}

#define NS_TEA_DELTA 0x9e3779b9U

static void ns_tea_transform(uint32_t state[4],const uint32_t input[4]){
	uint32_t sum=0,b0=state[0],b1=state[1];
	int rounds=16;
	while(rounds--){
		sum+=NS_TEA_DELTA;
		b0+=((b1<<4)+input[0])^(b1+sum)^((b1>>5)+input[1]);
		b1+=((b0<<4)+input[2])^(b0+sum)^((b0>>5)+input[3]);
	}
	state[0]+=b0;
	state[1]+=b1;
}

static void ns_hash_buffer(const uint8_t*message,size_t length,uint32_t output[4],
	unsigned words){
	uint32_t pad=(uint32_t)length|((uint32_t)length<<8);
	uint32_t value;
	int left=(int)words;
	pad|=pad<<16;
	value=pad;
	for(size_t i=0;i<length&&i<(size_t)words*4U;i++){
		if(!(i&3U))value=pad;
		value=message[i]+(value<<8);
		if((i&3U)==3U){
			*output++=value;
			value=pad;
			left--;
		}
	}
	if(--left>=0)*output++=value;
	while(--left>=0)*output++=pad;
}

int f2fs_ns_hash_name(const uint8_t*name,size_t length,uint32_t*hash){
	uint32_t state[4]={0x67452301U,0xefcdab89U,0x98badcfeU,0x10325476U};
	uint32_t input[4];
	if(!hash)return EINVAL;
	if((!length&&name)||(!name&&length))return EINVAL;
	if(length>F2FS_NS_NAME_MAX)return ENAMETOOLONG;
	if((length==1U&&name[0]=='.')||
		(length==2U&&name[0]=='.'&&name[1]=='.')){
		*hash=0;
		return 0;
	}
	for(;;){
		ns_hash_buffer(name,length,input,4);
		ns_tea_transform(state,input);
		if(length<=16U)break;
		name+=16U;
		length-=16U;
	}
	*hash=state[0]&~F2FS_HASH_COL_BIT;
	return 0;
}

int f2fs_ns_decrypt_symlink_target(const fscrypt_inode_info*crypto,
	const void*payload,size_t payload_size,char*target,size_t capacity,
	size_t*used){
	const uint8_t*encoded=payload;
	uint8_t*plaintext;
	size_t ciphertext_size,plaintext_size=0;
	int r;
	if(!crypto||!payload||!target||!used)return EINVAL;
	*used=0;
	if(payload_size<18U||payload_size>=F2FS_NS_BLOCK_SIZE)return EUCLEAN;
	ciphertext_size=(size_t)encoded[0]|((size_t)encoded[1]<<8);
	if(ciphertext_size<16U||ciphertext_size!=payload_size-2U)return EUCLEAN;
	if(!(plaintext=malloc(ciphertext_size)))return ENOMEM;
	r=fscrypt_fname_decrypt(crypto,encoded+2U,ciphertext_size,plaintext,
		ciphertext_size,&plaintext_size);
	if(!r){
		*used=MIN(plaintext_size,capacity);
		if(*used)memcpy(target,plaintext,*used);
	}
	crypto_memzero(plaintext,ciphertext_size);
	free(plaintext);
	return r;
}

int f2fs_ns_casefold_name(const fs_unicode_map*unicode,const uint8_t*name,
	size_t length,bool strict,uint8_t folded[F2FS_NS_NAME_MAX],
	size_t*folded_length){
	uint8_t normalized[F2FS_NS_NAME_MAX+1U];
	size_t used=0;
	int r;
	if(!unicode||(!name&&length)||!folded||!folded_length)return EINVAL;
	if(length>F2FS_NS_NAME_MAX)return ENAMETOOLONG;
	r=fs_unicode_validate(unicode,(const char*)name,length);
	if(r){
		if(r!=EILSEQ||strict)return r;
		memcpy(folded,name,length);
		*folded_length=length;
		return 0;
	}
	r=fs_unicode_casefold(unicode,(const char*)name,length,normalized,
		sizeof(normalized),&used);
	if(!r&&!used){
		if(strict)r=EILSEQ;
		else{
			memcpy(folded,name,length);
			*folded_length=length;
		}
	}else if(!r&&used>F2FS_NS_NAME_MAX)r=ENAMETOOLONG;
	if(!r&&used){
		memcpy(folded,normalized,used);
		*folded_length=used;
	}
	crypto_memzero(normalized,sizeof(normalized));
	return r;
}

int f2fs_ns_casefold_hash(const fscrypt_inode_info*crypto,
	const void*folded,size_t length,uint32_t*hash){
	uint64_t value;
	int r;
	if(!crypto||!folded||!length||!hash)return EINVAL;
	if((r=fscrypt_fname_siphash(crypto,folded,length,&value)))return r;
	*hash=(uint32_t)value;
	return 0;
}

int f2fs_ns_prepare_name(const uint8_t*name,size_t length,
	f2fs_ns_name*prepared){
	int r;
	if(!prepared)return EINVAL;
	if((r=ns_name_check(name,length,false)))return r;
	memset(prepared,0,sizeof(*prepared));
	memcpy(prepared->bytes,name,length);
	prepared->length=length;
	return f2fs_ns_hash_name(name,length,&prepared->hash);
}

unsigned f2fs_ns_bucket_count(unsigned level,unsigned dir_level){
	unsigned shift;
	if(level>UINT_MAX-dir_level)return UINT_MAX;
	shift=level+dir_level;
	return shift>=31U?1U<<30:1U<<shift;
}

unsigned f2fs_ns_bucket_blocks(unsigned level){
	return level<31U?2U:4U;
}

int f2fs_ns_dir_block_index(unsigned level,unsigned dir_level,
	unsigned bucket,unsigned*index){
	uint64_t total=0;
	unsigned buckets;
	if(!index)return EINVAL;
	for(unsigned i=0;i<level;i++){
		buckets=f2fs_ns_bucket_count(i,dir_level);
		if(buckets==UINT_MAX||
			(uint64_t)buckets*f2fs_ns_bucket_blocks(i)>UINT_MAX-total)
			return EOVERFLOW;
		total+=(uint64_t)buckets*f2fs_ns_bucket_blocks(i);
	}
	buckets=f2fs_ns_bucket_count(level,dir_level);
	if(bucket>=buckets||buckets==UINT_MAX||
		(uint64_t)bucket*f2fs_ns_bucket_blocks(level)>UINT_MAX-total)
		return EINVAL;
	total+=(uint64_t)bucket*f2fs_ns_bucket_blocks(level);
	*index=(unsigned)total;
	return 0;
}

static int ns_view_layout(f2fs_ns_dir_view*view,void*data,size_t bytes,
	bool inline_dir){
	size_t slots,bitmap,used;
	if(!view||!data)return EINVAL;
	if(inline_dir){
		if(bytes<F2FS_NS_INLINE_MIN_SIZE||bytes>F2FS_NS_BLOCK_SIZE)return EINVAL;
		if(bytes>SIZE_MAX/8U)return EOVERFLOW;
		slots=(bytes*8U)/((F2FS_NS_DENTRY_SIZE+F2FS_NS_SLOT_SIZE)*8U+1U);
		if(slots<2U)return EINVAL;
		bitmap=(slots+7U)/8U;
		if(slots>SIZE_MAX/(F2FS_NS_DENTRY_SIZE+F2FS_NS_SLOT_SIZE))return EOVERFLOW;
		used=bitmap+slots*(F2FS_NS_DENTRY_SIZE+F2FS_NS_SLOT_SIZE);
		if(used>bytes)return EINVAL;
	}else{
		if(bytes!=F2FS_NS_BLOCK_SIZE)return EINVAL;
		slots=F2FS_NS_REG_SLOTS;
		bitmap=F2FS_NS_REG_BITMAP_SIZE;
		used=bitmap+F2FS_NS_REG_RESERVED_SIZE+
			slots*(F2FS_NS_DENTRY_SIZE+F2FS_NS_SLOT_SIZE);
		if(used!=bytes)return EINVAL;
	}
	view->data=data;
	view->bytes=bytes;
	view->bitmap_bytes=bitmap;
	view->reserved_bytes=inline_dir?bytes-used:F2FS_NS_REG_RESERVED_SIZE;
	view->slots=slots;
	view->inline_dir=inline_dir;
	return 0;
}

int f2fs_ns_dir_view_init(f2fs_ns_dir_view*view,void*data,size_t bytes,
	bool inline_dir){
	return ns_view_layout(view,data,bytes,inline_dir);
}

static uint8_t*ns_dir_bitmap(const f2fs_ns_dir_view*view){
	return view->data;
}

static size_t ns_dir_dentry_offset(const f2fs_ns_dir_view*view,size_t slot){
	return view->bitmap_bytes+view->reserved_bytes+slot*F2FS_NS_DENTRY_SIZE;
}

static size_t ns_dir_name_offset(const f2fs_ns_dir_view*view,size_t slot){
	return view->bitmap_bytes+view->reserved_bytes+
		view->slots*F2FS_NS_DENTRY_SIZE+slot*F2FS_NS_SLOT_SIZE;
}

static int ns_dir_entry(const f2fs_ns_dir_view*view,size_t slot,
	f2fs_ns_entry*entry,size_t*slots_out){
	const uint8_t*de;
	uint16_t length;
	size_t slots;
	if(!view||slot>=view->slots)return EINVAL;
	de=view->data+ns_dir_dentry_offset(view,slot);
	length=ns_le16(de+8);
	if(!length){
		if(entry)memset(entry,0,sizeof(*entry));
		if(slots_out)*slots_out=1;
		return ENOENT;
	}
	if(length>F2FS_NS_NAME_MAX)return EIO;
	slots=(length+F2FS_NS_SLOT_SIZE-1U)/F2FS_NS_SLOT_SIZE;
	if(slot+slots>view->slots)return EIO;
	for(size_t i=0;i<slots;i++)
		if(!ns_bit_test(ns_dir_bitmap(view),slot+i))return EIO;
	if(ns_dir_name_offset(view,slot)+length>view->bytes)return EIO;
	if(entry){
		memset(entry,0,sizeof(*entry));
		entry->hash=ns_le32(de);
		entry->ino=ns_le32(de+4);
		entry->name_length=length;
		entry->type=de[10];
		entry->slot=(uint16_t)slot;
		memcpy(entry->name,view->data+ns_dir_name_offset(view,slot),length);
	}
	if(slots_out)*slots_out=slots;
	return 0;
}

int f2fs_ns_dir_next(const f2fs_ns_dir_view*view,uint16_t*cursor,
	f2fs_ns_entry*entry){
	size_t slots;
	int r;
	if(!view||!cursor||!entry)return EINVAL;
	while(*cursor<view->slots){
		size_t slot=*cursor;
		(*cursor)++;
		if(!ns_bit_test(ns_dir_bitmap(view),slot))continue;
		r=ns_dir_entry(view,slot,entry,&slots);
		if(r==ENOENT)continue;
		if(r)return r;
		*cursor=(uint16_t)(slot+slots);
		return 0;
	}
	return ENOENT;
}

int f2fs_ns_dir_lookup_prepared(const f2fs_ns_dir_view*view,
	const f2fs_ns_name*name,const fscrypt_inode_info*crypto,
	const fs_unicode_map*unicode,bool strict,f2fs_ns_entry*entry){
	uint16_t cursor=0;
	f2fs_ns_entry candidate;
	int r;
	if(!view||!name||!name->length||name->length>F2FS_NS_NAME_MAX)return EINVAL;
	while(!(r=f2fs_ns_dir_next(view,&cursor,&candidate))){
		bool match=false;
		if((candidate.hash&~F2FS_HASH_COL_BIT)!=
			(name->hash&~F2FS_HASH_COL_BIT))continue;
		if(name->no_key){
			if(!name->encrypted)return EINVAL;
			if((r=fscrypt_fname_match_nokey(&name->nokey,candidate.name,
				candidate.name_length,&match)))return r;
		}else if(name->casefolded){
			uint8_t plain[F2FS_NS_NAME_MAX],folded[F2FS_NS_NAME_MAX];
			size_t plain_length=candidate.name_length,folded_length=0;
			if(name->encrypted){
				if(!crypto)return ENOKEY;
				r=fscrypt_fname_decrypt(crypto,candidate.name,candidate.name_length,
					plain,sizeof(plain),&plain_length);
				if(r){
					crypto_memzero(plain,sizeof(plain));
					return r;
				}
			}else memcpy(plain,candidate.name,candidate.name_length);
			if(!unicode)r=ENOTSUP;
			else r=f2fs_ns_casefold_name(unicode,plain,plain_length,strict,
				folded,&folded_length);
			match=!r&&folded_length==name->folded_length&&
				!memcmp(folded,name->folded,folded_length);
			crypto_memzero(plain,sizeof(plain));
			crypto_memzero(folded,sizeof(folded));
			if(r)return r;
		}else match=candidate.name_length==name->length&&
			!memcmp(candidate.name,name->bytes,name->length);
		if(!match)continue;
		if(entry)*entry=candidate;
		return 0;
	}
	return r==ENOENT?ENOENT:r;
}

int f2fs_ns_dir_lookup(const f2fs_ns_dir_view*view,
	const f2fs_ns_name*name,f2fs_ns_entry*entry){
	return f2fs_ns_dir_lookup_prepared(view,name,NULL,NULL,false,entry);
}

static int ns_dir_room(const f2fs_ns_dir_view*view,size_t needed,size_t*slot){
	for(size_t i=0;i+needed<=view->slots;i++){
		bool free=true;
		for(size_t j=0;j<needed;j++)if(ns_bit_test(ns_dir_bitmap(view),i+j)){
			free=false;
			break;
		}
		if(free){*slot=i;return 0;}
	}
	return ENOSPC;
}

int f2fs_ns_dir_insert_prepared(f2fs_ns_dir_view*view,uint32_t ino,uint8_t type,
	const f2fs_ns_name*name,const fscrypt_inode_info*crypto,
	const fs_unicode_map*unicode,bool strict,uint16_t*slot_out){
	size_t slot,slots;
	int r;
	if(!view||!name||!ino)return EINVAL;
	if(name->no_key)return ENOKEY;
	if((r=ns_name_check(name->bytes,name->length,name->encrypted)))return r;
	r=f2fs_ns_dir_lookup_prepared(view,name,crypto,unicode,strict,NULL);
	if(!r)return EEXIST;
	if(r!=ENOENT)return r;
	slots=(name->length+F2FS_NS_SLOT_SIZE-1U)/F2FS_NS_SLOT_SIZE;
	if((r=ns_dir_room(view,slots,&slot)))return r;
	for(size_t i=0;i<slots;i++){
		size_t doff=ns_dir_dentry_offset(view,slot+i);
		size_t noff=ns_dir_name_offset(view,slot+i);
		memset(view->data+doff,0,F2FS_NS_DENTRY_SIZE);
		memset(view->data+noff,0,F2FS_NS_SLOT_SIZE);
		ns_bit_set(ns_dir_bitmap(view),slot+i);
	}
	{
		uint8_t*de=view->data+ns_dir_dentry_offset(view,slot);
		ns_put_le32(de,name->hash);
		ns_put_le32(de+4,ino);
		ns_put_le16(de+8,(uint16_t)name->length);
		de[10]=type;
		memcpy(view->data+ns_dir_name_offset(view,slot),name->bytes,name->length);
	}
	if(slot_out)*slot_out=(uint16_t)slot;
	return 0;
}

int f2fs_ns_dir_insert(f2fs_ns_dir_view*view,uint32_t ino,uint8_t type,
	const f2fs_ns_name*name,uint16_t*slot_out){
	return f2fs_ns_dir_insert_prepared(view,ino,type,name,NULL,NULL,false,
		slot_out);
}

int f2fs_ns_dir_remove(f2fs_ns_dir_view*view,const f2fs_ns_name*name,
	f2fs_ns_entry*removed){
	f2fs_ns_entry entry;
	size_t slots;
	int r;
	if(!view||!name)return EINVAL;
	if((r=f2fs_ns_dir_lookup(view,name,&entry)))return r;
	slots=(entry.name_length+F2FS_NS_SLOT_SIZE-1U)/F2FS_NS_SLOT_SIZE;
	for(size_t i=0;i<slots;i++){
		ns_bit_clear(ns_dir_bitmap(view),entry.slot+i);
		memset(view->data+ns_dir_dentry_offset(view,entry.slot+i),0,F2FS_NS_DENTRY_SIZE);
		memset(view->data+ns_dir_name_offset(view,entry.slot+i),0,F2FS_NS_SLOT_SIZE);
	}
	if(removed)*removed=entry;
	return 0;
}

int f2fs_ns_dir_replace(f2fs_ns_dir_view*view,const f2fs_ns_name*name,
	uint32_t ino,uint8_t type){
	f2fs_ns_entry entry;
	int r;
	if(!ino||!view||!name)return EINVAL;
	if((r=f2fs_ns_dir_lookup(view,name,&entry)))return r;
	ns_put_le32(view->data+ns_dir_dentry_offset(view,entry.slot)+4,ino);
	view->data[ns_dir_dentry_offset(view,entry.slot)+10]=type;
	return 0;
}

bool f2fs_ns_dir_empty(const f2fs_ns_dir_view*view){
	uint16_t cursor=0;
	f2fs_ns_entry entry;
	int r;
	while(!(r=f2fs_ns_dir_next(view,&cursor,&entry))){
		if((entry.name_length==1U&&entry.name[0]=='.')||
			(entry.name_length==2U&&entry.name[0]=='.'&&entry.name[1]=='.'))continue;
		return false;
	}
	return r==ENOENT;
}

int f2fs_ns_dir_convert(const void*source,size_t source_bytes,
	void*target,size_t target_bytes){
	f2fs_ns_dir_view src,dst;
	uint16_t cursor=0;
	f2fs_ns_entry entry;
	f2fs_ns_name name;
	int r;
	if((r=f2fs_ns_dir_view_init(&src,(void*)source,source_bytes,true)))return r;
	if((r=f2fs_ns_dir_view_init(&dst,target,target_bytes,false)))return r;
	memset(target,0,target_bytes);
	while(!(r=f2fs_ns_dir_next(&src,&cursor,&entry))){
		memset(&name,0,sizeof(name));
		memcpy(name.bytes,entry.name,entry.name_length);
		name.length=entry.name_length;
		name.hash=entry.hash;
		name.encrypted=true;
		if((r=f2fs_ns_dir_insert(&dst,entry.ino,entry.type,&name,NULL)))return r;
	}
	return r==ENOENT?0:r;
}

static size_t ns_xattr_entry_size(size_t name_length,size_t value_length){
	size_t raw=4U+name_length+value_length;
	return (raw+3U)&~(size_t)3U;
}

static bool ns_xattr_zero_header(const uint8_t*data){
	for(size_t i=0;i<F2FS_NS_XATTR_HEADER_SIZE;i++)if(data[i])return false;
	return true;
}

static int ns_xattr_header(const uint8_t*data,size_t bytes){
	if(bytes<F2FS_NS_XATTR_HEADER_SIZE)return EINVAL;
	if(ns_xattr_zero_header(data))return 0;
	if(ns_le32(data)!=F2FS_NS_XATTR_MAGIC||!ns_le32(data+4))return EINVAL;
	for(size_t i=8;i<F2FS_NS_XATTR_HEADER_SIZE;i++)if(data[i])return EINVAL;
	return 0;
}

typedef int(*ns_xattr_visit_fn)(uint8_t index,const uint8_t*name,
	size_t name_length,const uint8_t*value,size_t value_length,void*arg);

static int ns_xattr_scan(const uint8_t*data,size_t bytes,
	ns_xattr_visit_fn visit,void*arg,size_t*used){
	size_t at=F2FS_NS_XATTR_HEADER_SIZE;
	int r;
	if((r=ns_xattr_header(data,bytes)))return r;
	if(ns_xattr_zero_header(data)){
		for(size_t i=F2FS_NS_XATTR_HEADER_SIZE;i<bytes;i++)
			if(data[i])return EIO;
		if(used)*used=bytes>=F2FS_NS_XATTR_HEADER_SIZE?
			F2FS_NS_XATTR_HEADER_SIZE:0;
		return 0;
	}
	while(at+4U<=bytes){
		uint8_t index=data[at],name_length=data[at+1];
		uint16_t value_length=ns_le16(data+at+2);
		size_t entry_size;
		if(!index&&!name_length&&!value_length){
			if(used)*used=at;
			return 0;
		}
		if(!index||name_length>F2FS_NS_NAME_MAX||
			(size_t)name_length+value_length>SIZE_MAX-4U)return EIO;
		entry_size=ns_xattr_entry_size(name_length,value_length);
		if(entry_size<4U||entry_size>bytes-at)return EIO;
		if(visit){
			r=visit(index,data+at+4U,name_length,
				data+at+4U+name_length,value_length,arg);
			if(r)return r;
		}
		at+=entry_size;
	}
	return EIO;
}

typedef struct ns_xattr_find{
	uint8_t index;
	const uint8_t*name;
	size_t name_length;
	const uint8_t*value;
	size_t value_length;
	bool found;
}ns_xattr_find;

static int ns_xattr_find_visit(uint8_t index,const uint8_t*name,
	size_t name_length,const uint8_t*value,size_t value_length,void*arg){
	ns_xattr_find*find=arg;
	if(index==find->index&&name_length==find->name_length&&
		(!name_length||!memcmp(name,find->name,name_length))){
		if(find->found)return EUCLEAN;
		find->value=value;
		find->value_length=value_length;
		find->found=true;
	}
	return 0;
}

int f2fs_ns_xattr_validate(const void*data,size_t bytes,size_t*used){
	if(!data)return EINVAL;
	return ns_xattr_scan(data,bytes,NULL,NULL,used);
}

int f2fs_ns_xattr_get(const void*data,size_t bytes,uint8_t index,
	const uint8_t*name,size_t name_length,void*out,size_t capacity,size_t*used){
	ns_xattr_find find={.index=index,.name=name,.name_length=name_length};
	int r;
	if(!data||!index||(name_length&&!name)||name_length>F2FS_NS_NAME_MAX)return EINVAL;
	if((r=ns_xattr_scan(data,bytes,ns_xattr_find_visit,&find,NULL)))return r;
	if(!find.found)return ENODATA;
	if(used)*used=find.value_length;
	if(capacity<find.value_length)return capacity?ERANGE:0;
	if(find.value_length&&!out)return EINVAL;
	if(find.value_length)memcpy(out,find.value,find.value_length);
	return 0;
}

typedef struct ns_xattr_copy{
	uint8_t index;
	const uint8_t*name;
	size_t name_length;
	uint8_t*output;
	size_t capacity;
	size_t offset;
	bool found;
}ns_xattr_copy;

static int ns_xattr_copy_visit(uint8_t index,const uint8_t*name,
	size_t name_length,const uint8_t*value,size_t value_length,void*arg){
	ns_xattr_copy*copy=arg;
	size_t size=ns_xattr_entry_size(name_length,value_length);
	bool match=index==copy->index&&name_length==copy->name_length&&
		(!name_length||!memcmp(name,copy->name,name_length));
	if(match){
		copy->found=true;
		return 0;
	}
	if(copy->offset>copy->capacity-4U||size>copy->capacity-copy->offset-4U)return ENOSPC;
	copy->output[copy->offset]=index;
	copy->output[copy->offset+1]=(uint8_t)name_length;
	ns_put_le16(copy->output+copy->offset+2,(uint16_t)value_length);
	memcpy(copy->output+copy->offset+4U,name,name_length);
	memcpy(copy->output+copy->offset+4U+name_length,value,value_length);
	copy->offset+=size;
	return 0;
}

static int ns_xattr_build(void*data,size_t capacity,uint8_t index,
	const uint8_t*name,size_t name_length,const void*value,size_t value_length,
	unsigned flags,bool remove,size_t*used){
	ns_xattr_copy copy={.index=index,.name=name,.name_length=name_length,
		.capacity=capacity,.offset=F2FS_NS_XATTR_HEADER_SIZE};
	uint8_t*output;
	bool initialized;
	int r;
	if(!data||!index||(name_length&&!name)||name_length>F2FS_NS_NAME_MAX||
		(value_length&&!value)||value_length>UINT16_MAX)return EINVAL;
	if(flags&~(F2FS_NS_XATTR_CREATE|F2FS_NS_XATTR_REPLACE)||
		flags==(F2FS_NS_XATTR_CREATE|F2FS_NS_XATTR_REPLACE))return EINVAL;
	if(capacity<F2FS_NS_XATTR_HEADER_SIZE+4U)return ENOSPC;
	if((r=ns_xattr_header(data,capacity)))return r;
	initialized=!ns_xattr_zero_header(data);
	if(!(output=calloc(1,capacity)))return ENOMEM;
	copy.output=output;
	ns_put_le32(output,F2FS_NS_XATTR_MAGIC);
	ns_put_le32(output+4,1U);
	if(initialized){
		r=ns_xattr_scan(data,capacity,ns_xattr_copy_visit,&copy,NULL);
		if(r)goto out;
	}
	if(remove){
		if(!copy.found){r=ENODATA;goto out;}
	}else{
		if(copy.found&&(flags&F2FS_NS_XATTR_CREATE)){
			r=EEXIST;
			goto out;
		}
		if(!copy.found&&(flags&F2FS_NS_XATTR_REPLACE)){
			r=ENODATA;
			goto out;
		}
		{
			size_t size=ns_xattr_entry_size(name_length,value_length);
			if(copy.offset>capacity-4U||size>capacity-copy.offset-4U){r=ENOSPC;goto out;}
			output[copy.offset]=index;
			output[copy.offset+1]=(uint8_t)name_length;
			ns_put_le16(output+copy.offset+2,(uint16_t)value_length);
			memcpy(output+copy.offset+4U,name,name_length);
			memcpy(output+copy.offset+4U+name_length,value,value_length);
			copy.offset+=size;
		}
	}
	memcpy(data,output,capacity);
	if(used)*used=copy.offset;
	r=0;
out:
	memset(output,0,capacity);
	free(output);
	return r;
}

int f2fs_ns_xattr_set(void*data,size_t capacity,uint8_t index,
	const uint8_t*name,size_t name_length,const void*value,size_t value_length,
	unsigned flags,size_t*used){
	return ns_xattr_build(data,capacity,index,name,name_length,value,value_length,
		flags,false,used);
}

int f2fs_ns_xattr_remove(void*data,size_t capacity,uint8_t index,
	const uint8_t*name,size_t name_length,size_t*used){
	return ns_xattr_build(data,capacity,index,name,name_length,NULL,0,0,true,used);
}

/* Inline xattrs and an external xattr node are two independent F2FS lists.
 * Their padding and headers must not be treated as one concatenated stream. */
static int ns_xattr_scan_entries(const uint8_t*data,size_t bytes,
	ns_xattr_visit_fn visit,void*arg,size_t*used){
	size_t at=0;
	int r;
	if(!data&&bytes)return EINVAL;
	while(at+4U<=bytes){
		uint8_t index=data[at],name_length=data[at+1];
		uint16_t value_length=ns_le16(data+at+2);
		size_t entry_size;
		if(!index&&!name_length&&!value_length){
			for(size_t i=at+4U;i<bytes;i++)if(data[i])return EIO;
			if(used)*used=at;
			return 0;
		}
		if(!index||name_length>F2FS_NS_NAME_MAX||
			(size_t)name_length+value_length>SIZE_MAX-4U)return EIO;
		entry_size=ns_xattr_entry_size(name_length,value_length);
		if(entry_size<4U||entry_size>bytes-at)return EIO;
		if(visit){
			r=visit(index,data+at+4U,name_length,
				data+at+4U+name_length,value_length,arg);
			if(r)return r;
		}
		at+=entry_size;
	}
	return EIO;
}

static int ns_xattr_scan_segment(const uint8_t*data,size_t bytes,bool header,
	ns_xattr_visit_fn visit,void*arg,size_t*used){
	if(!bytes)return 0;
	if(!data)return EINVAL;
	if(header)return ns_xattr_scan(data,bytes,visit,arg,used);
	return ns_xattr_scan_entries(data,bytes,visit,arg,used);
}

typedef struct ns_xattr_segments_find{
	ns_xattr_find find;
}ns_xattr_segments_find;

static int ns_xattr_segments_find_visit(uint8_t index,const uint8_t*name,
	size_t name_length,const uint8_t*value,size_t value_length,void*arg){
	ns_xattr_segments_find*find=arg;
	return ns_xattr_find_visit(index,name,name_length,value,value_length,
		&find->find);
}

int f2fs_ns_xattr_segments_get(const void*inline_data,size_t inline_size,
	const void*external_data,size_t external_size,uint8_t index,
	const uint8_t*name,size_t name_length,void*out,size_t capacity,size_t*used){
	ns_xattr_segments_find find={.find={
		.index=index,.name=name,.name_length=name_length,
	}};
	int r;
	if(!index||(name_length&&!name)||name_length>F2FS_NS_NAME_MAX)
		return EINVAL;
	if((r=ns_xattr_scan_segment(inline_data,inline_size,true,
		ns_xattr_segments_find_visit,&find,NULL)))return r;
	if((r=ns_xattr_scan_segment(external_data,external_size,inline_size==0,
		ns_xattr_segments_find_visit,&find,NULL)))return r;
	if(!find.find.found)return ENODATA;
	if(used)*used=find.find.value_length;
	if(capacity<find.find.value_length)return capacity?ERANGE:0;
	if(find.find.value_length&&!out)return EINVAL;
	if(find.find.value_length)memcpy(out,find.find.value,find.find.value_length);
	return 0;
}

typedef struct ns_xattr_segments_copy{
	uint8_t index;
	const uint8_t*name;
	size_t name_length;
	uint8_t*output[2];
	size_t capacity[2];
	size_t offset[2];
	bool header[2];
	bool found;
}ns_xattr_segments_copy;

static int ns_xattr_segments_append(ns_xattr_segments_copy*copy,
	uint8_t index,const uint8_t*name,size_t name_length,
	const uint8_t*value,size_t value_length){
	size_t size=ns_xattr_entry_size(name_length,value_length);
	if(!copy||size<4U)return EINVAL;
	for(unsigned segment=0;segment<2U;segment++){
		size_t offset=copy->offset[segment],capacity=copy->capacity[segment];
		size_t minimum=copy->header[segment]?
			F2FS_NS_XATTR_HEADER_SIZE:0;
		if(!copy->output[segment]||capacity<minimum+4U||
			capacity<offset||offset<minimum||capacity-offset<4U||
			size>capacity-offset-4U)continue;
		copy->output[segment][offset]=index;
		copy->output[segment][offset+1]=(uint8_t)name_length;
		ns_put_le16(copy->output[segment]+offset+2,(uint16_t)value_length);
		memcpy(copy->output[segment]+offset+4U,name,name_length);
		memcpy(copy->output[segment]+offset+4U+name_length,value,value_length);
		copy->offset[segment]+=size;
		return 0;
	}
	return ENOSPC;
}

static int ns_xattr_segments_copy_visit(uint8_t index,const uint8_t*name,
	size_t name_length,const uint8_t*value,size_t value_length,void*arg){
	ns_xattr_segments_copy*copy=arg;
	bool match=index==copy->index&&name_length==copy->name_length&&
		(!name_length||!memcmp(name,copy->name,name_length));
	if(match){
		copy->found=true;
		return 0;
	}
	return ns_xattr_segments_append(copy,index,name,name_length,value,value_length);
}

static int ns_xattr_segment_init(uint8_t*data,size_t bytes,bool header,
	size_t*offset){
	if(!offset)return EINVAL;
	*offset=0;
	if(!bytes)return 0;
	if(!data)return EINVAL;
	memset(data,0,bytes);
	if(!header)return 0;
	if(bytes<F2FS_NS_XATTR_HEADER_SIZE+4U)return 0;
	ns_put_le32(data,F2FS_NS_XATTR_MAGIC);
	ns_put_le32(data+4,1U);
	*offset=F2FS_NS_XATTR_HEADER_SIZE;
	return 0;
}

int f2fs_ns_xattr_segments_update(const void*inline_data,size_t inline_size,
	const void*external_data,size_t external_size,void*inline_output,
	void*external_output,uint8_t index,const uint8_t*name,size_t name_length,
	const void*value,size_t value_length,unsigned flags,bool remove,
	size_t*inline_used,size_t*external_used){
	ns_xattr_segments_copy copy={
		.index=index,.name=name,.name_length=name_length,
		.output={inline_output,external_output},
		.capacity={inline_size,external_size},
		.header={true,inline_size==0},
	};
	int r;
	if(!index||(name_length&&!name)||name_length>F2FS_NS_NAME_MAX||
		(value_length&&!value)||value_length>UINT16_MAX)return EINVAL;
	if(flags&~(F2FS_NS_XATTR_CREATE|F2FS_NS_XATTR_REPLACE)||
		flags==(F2FS_NS_XATTR_CREATE|F2FS_NS_XATTR_REPLACE))return EINVAL;
	if((r=ns_xattr_segment_init(inline_output,inline_size,copy.header[0],
		&copy.offset[0])))return r;
	if((r=ns_xattr_segment_init(external_output,external_size,copy.header[1],
		&copy.offset[1])))return r;
	if((r=ns_xattr_scan_segment(inline_data,inline_size,copy.header[0],
		ns_xattr_segments_copy_visit,&copy,NULL)))goto out;
	if((r=ns_xattr_scan_segment(external_data,external_data?external_size:0,
		copy.header[1],
		ns_xattr_segments_copy_visit,&copy,NULL)))goto out;
	if(remove){
		if(!copy.found){r=ENODATA;goto out;}
	}else{
		if(copy.found&&(flags&F2FS_NS_XATTR_CREATE)){r=EEXIST;goto out;}
		if(!copy.found&&(flags&F2FS_NS_XATTR_REPLACE)){r=ENODATA;goto out;}
		if((r=ns_xattr_segments_append(&copy,index,name,name_length,value,
			value_length)))goto out;
	}
	if(inline_used)*inline_used=copy.offset[0];
	if(external_used)*external_used=copy.offset[1];
	r=0;
out:
	if(r){
		if(inline_output)memset(inline_output,0,inline_size);
		if(external_output)memset(external_output,0,external_size);
	}
	return r;
}

int f2fs_ns_validate_context(const void*data,size_t bytes,
	fscrypt_context_info*context){
	return fscrypt_context_decode(data,bytes,context);
}

static f2fs_ns_store*ns_store_from_ctx(void*ctx){
	return ctx;
}

static int ns_store_tx(void*ctx,f2fs_ns_store**store){
	f2fs_ns_store*current=ns_store_from_ctx(ctx);
	if(!current||!current->super||!current->tx)return EROFS;
	*store=current;
	return 0;
}

int f2fs_fscrypt_key_add(optical_super*super,const void*raw,size_t raw_size,
	const uint8_t expected[FSCRYPT_KEY_IDENTIFIER_SIZE],
	uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]){
	f2fs_volume*volume=f2fs_volume_of(super);
	int r;
	if(!volume)return EINVAL;
	if((r=mutex_lock(&volume->fscrypt_lock)))return r;
	r=fscrypt_keyring_add(&volume->fscrypt_keys,raw,raw_size,expected,identifier);
	mutex_unlock(&volume->fscrypt_lock);
	return r;
}

int f2fs_fscrypt_key_add_hw_wrapped(optical_super*super,const void*raw,size_t raw_size,
	const blk_crypto_key*hw_key,const uint8_t expected[FSCRYPT_KEY_IDENTIFIER_SIZE],
	uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]){
	f2fs_volume*volume=f2fs_volume_of(super);
	int r;
	if(!volume||!hw_key)return EINVAL;
	if((r=mutex_lock(&volume->fscrypt_lock)))return r;
	r=fscrypt_keyring_add_hw_wrapped(&volume->fscrypt_keys,raw,raw_size,hw_key,expected,identifier);
	mutex_unlock(&volume->fscrypt_lock);
	return r;
}

int f2fs_fscrypt_key_remove(optical_super*super,
	const uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]){
	f2fs_volume*volume=f2fs_volume_of(super);
	int r;
	if(!volume||!identifier)return EINVAL;
	if((r=mutex_lock(&volume->fscrypt_lock)))return r;
	r=fscrypt_keyring_remove(&volume->fscrypt_keys,identifier);
	mutex_unlock(&volume->fscrypt_lock);
	return r;
}

static int ns_inode_layout(optical_super*super,const uint8_t*raw,
	uint32_t*extra_bytes,uint32_t*xattr_words,size_t*inline_xattr_offset,
	size_t*inline_xattr_bytes,size_t*data_offset,size_t*data_bytes){
	f2fs_volume*volume=f2fs_volume_of(super);
	uint32_t extra=0,xattrs=0,addresses;
	uint8_t inline_flags=raw[NS_INODE_INLINE];
	if(!volume)return EINVAL;
	if(raw[NS_INODE_INLINE]&F2FS_EXTRA_ATTR){
		extra=ns_le16(raw+NS_INODE_EXTRA_SIZE);
		if(extra<4U||extra>36U||(extra&3U))return EIO;
	}
	if(volume->feature&F2FS_FEATURE_FLEXIBLE_INLINE_XATTR){
		if(extra)xattrs=ns_le16(raw+NS_INODE_INLINE_XATTR_SIZE);
	}else if(inline_flags&(F2FS_INLINE_XATTR|F2FS_INLINE_DENTRY))
		xattrs=F2FS_DEFAULT_INLINE_XATTR_ADDRS;
	if(extra/4U+xattrs>=F2FS_DEF_ADDRS_PER_INODE)return EIO;
	if(extra_bytes)*extra_bytes=extra;
	if(xattr_words)*xattr_words=xattrs;
	if(inline_xattr_offset)*inline_xattr_offset=
		NS_INLINE_DATA_OFFSET+
		(F2FS_DEF_ADDRS_PER_INODE-xattrs)*sizeof(uint32_t);
	if(inline_xattr_bytes)*inline_xattr_bytes=(size_t)xattrs*sizeof(uint32_t);
	if(data_offset)*data_offset=NS_INLINE_DATA_OFFSET+extra+sizeof(uint32_t);
	if(data_bytes){
		addresses=F2FS_DEF_ADDRS_PER_INODE-extra/4U-xattrs;
		if(!addresses)return EIO;
		*data_bytes=(size_t)(addresses-1U)*sizeof(uint32_t);
	}
	return 0;
}

static uint32_t ns_inode_checksum(optical_super*super,const uint8_t*raw){
	f2fs_volume*volume=f2fs_volume_of(super);
	uint32_t checksum,seed,dummy=0;
	seed=f2fs_crc32(0xffffffffU,volume->uuid,sizeof(volume->uuid));
	checksum=f2fs_crc32(seed,raw+F2FS_NODE_FOOTER_OFFSET+4U,4U);
	checksum=f2fs_crc32(checksum,raw+68U,4U);
	checksum=f2fs_crc32(checksum,raw,368U);
	checksum=f2fs_crc32(checksum,&dummy,sizeof(dummy));
	return f2fs_crc32(checksum,raw+372U,F2FS_BLOCK_SIZE-372U);
}

static int ns_inode_node_validate(const uint8_t*raw,uint32_t ino){
	if(!raw||!ino||ns_le32(raw+F2FS_NODE_FOOTER_OFFSET)!=ino||
		ns_le32(raw+F2FS_NODE_FOOTER_OFFSET+4U)!=ino||
		(ns_le32(raw+F2FS_NODE_FOOTER_OFFSET+8U)>>3)!=0)return EUCLEAN;
	return 0;
}

static int ns_xattr_node_validate(const uint8_t*raw,uint32_t nid,
	uint32_t ino){
	if(!raw||!nid||!ino||ns_le32(raw+F2FS_NODE_FOOTER_OFFSET)!=nid||
		ns_le32(raw+F2FS_NODE_FOOTER_OFFSET+4U)!=ino||
		(ns_le32(raw+F2FS_NODE_FOOTER_OFFSET+8U)>>3)!=NS_XATTR_NODE_OFFSET)
		return EUCLEAN;
	return 0;
}

static int ns_inode_context_get(f2fs_ns_store*store,uint32_t ino,
	const uint8_t*raw,fscrypt_context_info*context);

static int ns_inode_get_hook(void*ctx,uint32_t ino,f2fs_ns_inode*inode){
	f2fs_ns_store*store;
	uint8_t*raw;
	fscrypt_context_info context={0};
	uint32_t extra=0,xattrs=0;
	bool context_present;
	int r;
	if(!ino||!inode)return EINVAL;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=f2fs_tx_node(store->tx,ino,&raw)))return r;
	if((r=ns_inode_node_validate(raw,ino)))return r;
	r=ns_inode_context_get(store,ino,raw,&context);
	if(r!=0&&r!=ENODATA){
		crypto_memzero(&context,sizeof(context));
		return r;
	}
	context_present=!r;
	if(context_present!=((raw[NS_INODE_ADVISE]&NS_FADVISE_ENCRYPTED)!=0)){
		crypto_memzero(&context,sizeof(context));
		return EUCLEAN;
	}
	memset(inode,0,sizeof(*inode));
	inode->ino=ino;
	inode->mode=ns_le16(raw+NS_INODE_MODE);
	inode->links=ns_le32(raw+NS_INODE_LINKS);
	inode->flags=ns_le32(raw+NS_INODE_FLAGS);
	inode->size=optical_le64(raw+NS_INODE_SIZE);
	inode->inline_flags=raw[NS_INODE_INLINE];
	inode->parent_ino=ns_le32(raw+NS_INODE_PARENT);
	inode->dir_depth=(uint8_t)ns_le32(raw+NS_INODE_DEPTH);
	inode->dir_level=raw[NS_INODE_DIR_LEVEL];
	inode->encrypted=context_present;
	inode->times.access=(int64_t)optical_le64(raw+NS_INODE_ATIME);
	inode->times.change=(int64_t)optical_le64(raw+NS_INODE_CTIME);
	inode->times.modify=(int64_t)optical_le64(raw+NS_INODE_MTIME);
	inode->times.access_nsec=ns_le32(raw+NS_INODE_ATIME_NSEC);
	inode->times.change_nsec=ns_le32(raw+NS_INODE_CTIME_NSEC);
	inode->times.modify_nsec=ns_le32(raw+NS_INODE_MTIME_NSEC);
	if((r=ns_inode_layout(store->super,raw,&extra,&xattrs,NULL,NULL,NULL,NULL))){
		crypto_memzero(&context,sizeof(context));
		return r;
	}
	if(xattrs>UINT8_MAX){
		crypto_memzero(&context,sizeof(context));
		return EIO;
	}
	inode->inline_xattr_words=(uint8_t)xattrs;
	if(f2fs_volume_of(store->super)->feature&F2FS_FEATURE_INODE_CHKSUM){
		if(!(inode->inline_flags&F2FS_EXTRA_ATTR)||extra<12U){
			crypto_memzero(&context,sizeof(context));
			return EIO;
		}
		if(ns_le32(raw+368U)!=ns_inode_checksum(store->super,raw)){
			crypto_memzero(&context,sizeof(context));
			return EIO;
		}
	}
	crypto_memzero(&context,sizeof(context));
	return 0;
}

static int ns_inode_context_get(f2fs_ns_store*store,uint32_t ino,const uint8_t*raw,
	fscrypt_context_info*context){
	uint8_t*xraw=NULL,wire[FSCRYPT_CONTEXT_V2_SIZE];
	uint32_t xnid;
	size_t inline_offset,inline_size,value_size=0;
	int r;
	if(!store||!raw||!context)return EINVAL;
	if((r=ns_inode_node_validate(raw,ino)))return r;
	if((r=ns_inode_layout(store->super,raw,NULL,NULL,&inline_offset,
		&inline_size,NULL,NULL)))return r;
	xnid=ns_le32(raw+NS_INODE_XATTR_NID);
	if(xnid){
		if(store->tx){
			if((r=f2fs_tx_node(store->tx,xnid,&xraw)))goto out;
		}else{
			if(!(xraw=malloc(F2FS_BLOCK_SIZE))){r=ENOMEM;goto out;}
			if((r=f2fs_node_read(store->super,xnid,xraw)))goto out;
		}
		if((r=ns_xattr_node_validate(xraw,xnid,ino)))goto out;
	}
	r=f2fs_ns_xattr_segments_get(inline_size?raw+inline_offset:NULL,inline_size,
		xraw, xnid?NS_XATTR_VALID_SIZE:0,F2FS_NS_XATTR_INDEX_ENCRYPTION,
		(const uint8_t*)NS_XATTR_CONTEXT_NAME,1U,wire,sizeof(wire),&value_size);
	if(!r)r=fscrypt_context_decode(wire,value_size,context);
out:
	crypto_memzero(wire,sizeof(wire));
	if(xraw&&!store->tx)f2fs_free(xraw,F2FS_BLOCK_SIZE);
	return r;
}

static int ns_inode_crypt_setup(optical_super*super,f2fs_tx*tx,uint32_t ino,
	const uint8_t*raw,bool contents,bool casefolded,f2fs_inode_crypt_ref**out){
	f2fs_volume*volume;
	f2fs_ns_store store={.super=super,.tx=tx};
	fscrypt_context_info context={0};
	fscrypt_policy_geometry geometry={
		.block_bits=12U,.page_bits=PAGE_SIZE_BITS,.file_dun_bits=32U,
		.stable_inodes=true,.inodes_32bit=true,.subblock_data_units=true,
		.casefolded=casefolded,
	};
	f2fs_inode_crypt_ref*ref=NULL;
	bool locked=false;
	int r;
	if(!super||!raw||!out||!ino)return EINVAL;
	*out=NULL;
	if((r=ns_inode_node_validate(raw,ino)))return r;
	if(!(volume=f2fs_volume_of(super)))return EINVAL;
	if(casefolded&&!(volume->feature&F2FS_FEATURE_CASEFOLD))return ENOTSUP;
	if((r=ns_inode_context_get(&store,ino,raw,&context)))
		return r==ENODATA&&(raw[NS_INODE_ADVISE]&NS_FADVISE_ENCRYPTED)?
			EUCLEAN:r;
	if(!(raw[NS_INODE_ADVISE]&NS_FADVISE_ENCRYPTED)){
		r=EUCLEAN;
		goto out;
	}
	if(!(volume->feature&F2FS_FEATURE_ENCRYPT)){
		r=ENOTSUP;
		goto out;
	}
	unsigned bits=context.policy.log2_data_unit_size?:12U;
	if(bits<12U)geometry.file_dun_bits+=12U-bits;
	if(!(ref=calloc(1,sizeof(*ref)))){r=ENOMEM;goto out;}
	if((r=mutex_lock(&volume->fscrypt_lock)))goto out;
	locked=true;
	r=fscrypt_inode_setup(&volume->fscrypt_keys,&context,ino,volume->uuid,
		&geometry,contents,&ref->info);
	if(r)goto out;
	ref->ino=ino;
	ref->super=super;
	*out=ref;
	ref=NULL;
	locked=false;
out:
	if(locked)mutex_unlock(&volume->fscrypt_lock);
	memset(&context,0,sizeof(context));
	if(ref){
		fscrypt_inode_destroy(ref->info);
		f2fs_free(ref,sizeof(*ref));
	}
	return r;
}

int f2fs_inode_crypt_from_node(optical_super*super,f2fs_tx*tx,uint32_t ino,
	const uint8_t*raw,f2fs_inode_crypt_ref**out){
	if(!raw)return EINVAL;
	return ns_inode_crypt_setup(super,tx,ino,raw,
		S_ISREG(ns_le16(raw+NS_INODE_MODE)),false,out);
}

static int ns_inode_crypt_get_mode(optical_super*super,f2fs_tx*tx,uint32_t ino,
	bool contents,bool casefolded,f2fs_inode_crypt_ref**out){
	uint8_t*raw;
	int r;
	if(!tx||!out)return EINVAL;
	if((r=f2fs_tx_node(tx,ino,&raw)))return r;
	return ns_inode_crypt_setup(super,tx,ino,raw,contents,casefolded,out);
}

int f2fs_inode_crypt_get(optical_super*super,f2fs_tx*tx,uint32_t ino,
	f2fs_inode_crypt_ref**out){
	uint8_t*raw;
	int r;
	if(!tx||!out)return EINVAL;
	if((r=f2fs_tx_node(tx,ino,&raw)))return r;
	return ns_inode_crypt_setup(super,tx,ino,raw,
		S_ISREG(ns_le16(raw+NS_INODE_MODE)),false,out);
}

void f2fs_inode_crypt_put(f2fs_inode_crypt_ref*ref){
	f2fs_volume*volume;
	if(!ref)return;
	fscrypt_inode_destroy(ref->info);
	volume=f2fs_volume_of(ref->super);
	if(volume)mutex_unlock(&volume->fscrypt_lock);
	f2fs_free(ref,sizeof(*ref));
}

static int ns_inode_write_hook(void*ctx,const f2fs_ns_inode*inode){
	f2fs_ns_store*store;
	f2fs_volume*volume;
	uint8_t*raw;
	fscrypt_context_info context={0};
	bool context_present;
	int r;
	if(!inode||!inode->ino||inode->times.access_nsec>=1000000000U||
		inode->times.change_nsec>=1000000000U||
		inode->times.modify_nsec>=1000000000U)return EINVAL;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=f2fs_tx_node(store->tx,inode->ino,&raw)))return r;
	if((r=ns_inode_node_validate(raw,inode->ino)))return r;
	r=ns_inode_context_get(store,inode->ino,raw,&context);
	if(r!=0&&r!=ENODATA){
		crypto_memzero(&context,sizeof(context));
		return r;
	}
	context_present=!r;
	crypto_memzero(&context,sizeof(context));
	if(context_present!=inode->encrypted)return EUCLEAN;
	volume=f2fs_volume_of(store->super);
	if((inode->flags&F2FS_CASEFOLD_FL)&&
		(!S_ISDIR(inode->mode)||!(volume->feature&F2FS_FEATURE_CASEFOLD)))
		return EINVAL;
	if((inode->inline_flags&F2FS_EXTRA_ATTR)&&!(volume->feature&F2FS_FEATURE_EXTRA_ATTR))return EINVAL;
	ns_put_le16(raw+NS_INODE_MODE,(uint16_t)inode->mode);
	raw[NS_INODE_INLINE]=inode->inline_flags;
	if(inode->encrypted)raw[NS_INODE_ADVISE]|=NS_FADVISE_ENCRYPTED;
	else raw[NS_INODE_ADVISE]&=(uint8_t)~NS_FADVISE_ENCRYPTED;
	ns_put_le32(raw+NS_INODE_FLAGS,inode->flags);
	ns_put_le32(raw+NS_INODE_LINKS,inode->links);
	ns_put_le64(raw+NS_INODE_SIZE,inode->size);
	ns_put_le64(raw+NS_INODE_ATIME,(uint64_t)inode->times.access);
	ns_put_le64(raw+NS_INODE_CTIME,(uint64_t)inode->times.change);
	ns_put_le64(raw+NS_INODE_MTIME,(uint64_t)inode->times.modify);
	ns_put_le32(raw+NS_INODE_ATIME_NSEC,(uint32_t)inode->times.access_nsec);
	ns_put_le32(raw+NS_INODE_CTIME_NSEC,(uint32_t)inode->times.change_nsec);
	ns_put_le32(raw+NS_INODE_MTIME_NSEC,(uint32_t)inode->times.modify_nsec);
	ns_put_le32(raw+NS_INODE_DEPTH,inode->dir_depth);
	ns_put_le32(raw+NS_INODE_PARENT,inode->parent_ino);
	raw[NS_INODE_DIR_LEVEL]=inode->dir_level;
	if(volume->feature&F2FS_FEATURE_FLEXIBLE_INLINE_XATTR){
		if(!(inode->inline_flags&F2FS_EXTRA_ATTR))return EINVAL;
		ns_put_le16(raw+NS_INODE_INLINE_XATTR_SIZE,inode->inline_xattr_words);
	}
	if(volume->feature&F2FS_FEATURE_INODE_CHKSUM){
		if(!(inode->inline_flags&F2FS_EXTRA_ATTR))return EINVAL;
		ns_put_le32(raw+368U,0);
		ns_put_le32(raw+368U,ns_inode_checksum(store->super,raw));
	}
	return 0;
}

static int ns_inode_create_hook(void*ctx,uint32_t parent,mode_t mode,
	f2fs_ns_inode*inode){
	f2fs_ns_store*store;
	f2fs_volume*volume;
	uint8_t*raw;
	uint32_t ino;
	uint8_t flags=0;
	timespec now={0};
	int r;
	if(!inode)return EINVAL;
	if((r=ns_store_tx(ctx,&store)))return r;
	volume=f2fs_volume_of(store->super);
	if((r=f2fs_tx_new_node(store->tx,0,0,&ino,&raw)))return r;
	if(!ino||ino>=volume->max_nid)return EIO;
	memset(raw,0,F2FS_NODE_FOOTER_OFFSET);
	ns_put_le16(raw+NS_INODE_MODE,(uint16_t)mode);
	if(volume->feature&F2FS_FEATURE_EXTRA_ATTR){
		flags|=F2FS_EXTRA_ATTR;
		ns_put_le16(raw+NS_INODE_EXTRA_SIZE,36U);
	}else if(volume->feature&F2FS_FEATURE_INODE_CHKSUM)return ENOTSUP;
	if(optical_option(store->super->mount_options,"inline_xattr"))flags|=F2FS_INLINE_XATTR;
	if(S_ISDIR(mode)&&optical_option(store->super->mount_options,"inline_dentry"))
		flags|=F2FS_INLINE_DENTRY;
	if((S_ISREG(mode)||S_ISLNK(mode))&&
		optical_option(store->super->mount_options,"inline_data"))flags|=F2FS_INLINE_DATA;
	if(volume->feature&F2FS_FEATURE_FLEXIBLE_INLINE_XATTR){
		if(!(flags&F2FS_EXTRA_ATTR))return EINVAL;
		if(flags&F2FS_INLINE_XATTR)ns_put_le16(raw+NS_INODE_INLINE_XATTR_SIZE,
			F2FS_DEFAULT_INLINE_XATTR_ADDRS);
	}
	raw[NS_INODE_INLINE]=flags;
	ns_put_le32(raw+NS_INODE_LINKS,S_ISDIR(mode)?2U:1U);
	ns_put_le64(raw+NS_INODE_SIZE,0);
	ns_put_le64(raw+24U,1U);
	ns_put_le32(raw+NS_INODE_DEPTH,S_ISDIR(mode)?1U:0U);
	ns_put_le32(raw+NS_INODE_PARENT,parent);
	if(kernel_clock_gettime(CLOCK_REALTIME,&now)==0){
		uint64_t sec=(uint64_t)now.tv_sec,nsec=(uint64_t)now.tv_nsec;
		ns_put_le64(raw+NS_INODE_ATIME,sec);
		ns_put_le64(raw+NS_INODE_CTIME,sec);
		ns_put_le64(raw+NS_INODE_MTIME,sec);
		ns_put_le32(raw+NS_INODE_ATIME_NSEC,(uint32_t)nsec);
		ns_put_le32(raw+NS_INODE_CTIME_NSEC,(uint32_t)nsec);
		ns_put_le32(raw+NS_INODE_MTIME_NSEC,(uint32_t)nsec);
	}
	if(volume->feature&F2FS_FEATURE_INODE_CHKSUM)
		ns_put_le32(raw+368U,ns_inode_checksum(store->super,raw));
	return ns_inode_get_hook(ctx,ino,inode);
}

static int ns_inode_drop_hook(void*ctx,uint32_t ino){
	f2fs_ns_store*store;
	int r=ns_store_tx(ctx,&store);
	return r?r:f2fs_tx_drop_node(store->tx,ino);
}

static int ns_inode_orphan_hook(void*ctx,uint32_t ino){
	f2fs_ns_store*store;
	int r=ns_store_tx(ctx,&store);
	return r?r:f2fs_tx_orphan(store->tx,ino,true);
}

static int ns_dir_info_hook(void*ctx,uint32_t ino,f2fs_ns_dir_info*info){
	f2fs_ns_store*store;
	f2fs_ns_inode inode;
	uint8_t*raw;
	size_t bytes;
	int r;
	if(!info)return EINVAL;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=ns_inode_get_hook(ctx,ino,&inode)))return r;
	if(!S_ISDIR(inode.mode))return ENOTDIR;
	if((r=f2fs_tx_node(store->tx,ino,&raw)))return r;
	if((r=ns_inode_layout(store->super,raw,NULL,NULL,NULL,NULL,NULL,&bytes)))return r;
	if(inode.inline_flags&F2FS_INLINE_DENTRY){
		if(bytes<F2FS_NS_INLINE_MIN_SIZE)return EIO;
		*info=(f2fs_ns_dir_info){
			.blocks=0,.dir_level=inode.dir_level,.dir_depth=inode.dir_depth,
			.inline_dir=true,.inline_bytes=bytes,
		};
		return 0;
	}
	if(inode.size>F2FS_DIRECTORY_MAX)return EFBIG;
	if(inode.size>UINT32_MAX)return EFBIG;
	*info=(f2fs_ns_dir_info){
		.blocks=(uint32_t)((inode.size+F2FS_NS_BLOCK_SIZE-1U)/F2FS_NS_BLOCK_SIZE),
		.dir_level=inode.dir_level,.dir_depth=inode.dir_depth,
		.inline_dir=false,.inline_bytes=0,
	};
	return 0;
}

static int ns_dir_read_hook(void*ctx,uint32_t ino,uint32_t block,
	void*data,size_t bytes){
	f2fs_ns_store*store;
	f2fs_ns_inode inode;
	uint8_t*raw;
	size_t offset,capacity;
	int r;
	if(!data)return EINVAL;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=ns_inode_get_hook(ctx,ino,&inode)))return r;
	if((r=f2fs_tx_node(store->tx,ino,&raw)))return r;
	if(inode.inline_flags&F2FS_INLINE_DENTRY){
		if(block)return EIO;
		if((r=ns_inode_layout(store->super,raw,NULL,NULL,NULL,NULL,&offset,&capacity)))return r;
		if(bytes!=capacity)return EINVAL;
		memcpy(data,raw+offset,bytes);
		return 0;
	}
	if(bytes!=F2FS_NS_BLOCK_SIZE)return EINVAL;
	if(block>UINT32_MAX/F2FS_NS_BLOCK_SIZE)return EFBIG;
	return f2fs_tx_read_data(store->tx,ino,block,NULL,data);
}

static int ns_dir_write_hook(void*ctx,uint32_t ino,uint32_t block,
	const void*data,size_t bytes){
	f2fs_ns_store*store;
	f2fs_ns_inode inode;
	uint8_t*raw;
	size_t offset,capacity;
	int r;
	if(!data)return EINVAL;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=ns_inode_get_hook(ctx,ino,&inode)))return r;
	if((r=f2fs_tx_node(store->tx,ino,&raw)))return r;
	if(inode.inline_flags&F2FS_INLINE_DENTRY){
		if(block)return EIO;
		if((r=ns_inode_layout(store->super,raw,NULL,NULL,NULL,NULL,&offset,&capacity)))return r;
		if(bytes!=capacity)return EINVAL;
		memcpy(raw+offset,data,bytes);
		return 0;
	}
	if(bytes!=F2FS_NS_BLOCK_SIZE)return EINVAL;
	if(block>UINT32_MAX/F2FS_NS_BLOCK_SIZE)return EFBIG;
	return f2fs_tx_write_data(store->tx,ino,block,NULL,data);
}

static int ns_dir_resize_hook(void*ctx,uint32_t ino,uint64_t size){
	f2fs_ns_store*store;
	f2fs_ns_inode inode;
	int r;
	if(size>F2FS_DIRECTORY_MAX||size>UINT32_MAX)return EFBIG;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=ns_inode_get_hook(ctx,ino,&inode)))return r;
	if(!S_ISDIR(inode.mode))return ENOTDIR;
	if(inode.inline_flags&F2FS_INLINE_DENTRY)return EBUSY;
	inode.size=size;
	return ns_inode_write_hook(ctx,&inode);
}

static int ns_dir_convert_inline_hook(void*ctx,uint32_t ino,const void*old_data,
	size_t old_bytes,void*new_data,size_t new_bytes){
	f2fs_ns_store*store;
	f2fs_ns_inode inode;
	uint8_t*raw;
	size_t offset,capacity;
	uint32_t xattrs;
	int r;
	(void)old_data;
	if(!new_data||new_bytes!=F2FS_NS_BLOCK_SIZE)return EINVAL;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=ns_inode_get_hook(ctx,ino,&inode)))return r;
	if(!(inode.inline_flags&F2FS_INLINE_DENTRY))return EINVAL;
	if((r=f2fs_tx_node(store->tx,ino,&raw)))return r;
	if((r=ns_inode_layout(store->super,raw,NULL,&xattrs,NULL,NULL,&offset,&capacity)))return r;
	if(old_bytes!=capacity)return EINVAL;
	memset(raw+offset,0,capacity);
	inode.inline_flags&=(uint8_t)~F2FS_INLINE_DENTRY;
	if(!(inode.inline_flags&F2FS_INLINE_XATTR)&&
		(f2fs_volume_of(store->super)->feature&F2FS_FEATURE_FLEXIBLE_INLINE_XATTR))
		inode.inline_xattr_words=0;
	inode.size=F2FS_NS_BLOCK_SIZE;
	inode.dir_depth=1;
	if((r=ns_inode_write_hook(ctx,&inode)))return r;
	return f2fs_tx_write_data(store->tx,ino,0,NULL,new_data);
}

static int ns_data_write_range(f2fs_ns_store*store,uint32_t ino,uint64_t offset,
	const uint8_t*data,size_t bytes){
	uint8_t*page;
	int r=0;
	if(!bytes)return 0;
	if(!(page=malloc(F2FS_NS_BLOCK_SIZE)))return ENOMEM;
	while(bytes){
		uint32_t logical;
		size_t inside=(size_t)(offset%F2FS_NS_BLOCK_SIZE);
		size_t part=MIN(bytes,F2FS_NS_BLOCK_SIZE-inside);
		if(offset/F2FS_NS_BLOCK_SIZE>UINT32_MAX){r=EFBIG;break;}
		logical=(uint32_t)(offset/F2FS_NS_BLOCK_SIZE);
		if(inside||part!=F2FS_NS_BLOCK_SIZE){
			r=f2fs_tx_read_data(store->tx,ino,logical,NULL,page);
			if(r)break;
		}else memset(page,0,F2FS_NS_BLOCK_SIZE);
		memcpy(page+inside,data,part);
		r=f2fs_tx_write_data(store->tx,ino,logical,NULL,page);
		if(r)break;
		offset+=part;
		data+=part;
		bytes-=part;
	}
	f2fs_free(page,F2FS_NS_BLOCK_SIZE);
	return r;
}

static int ns_inline_data_convert(f2fs_ns_store*store,uint32_t ino,
	f2fs_ns_inode*inode,uint8_t*raw,size_t capacity,size_t data_offset){
	uint8_t*page=NULL;
	bool have_data=inode->size>0;
	int r=0;
	if(inode->size>capacity)return EIO;
	if(have_data){
		if(!(page=calloc(1,F2FS_NS_BLOCK_SIZE)))return ENOMEM;
		memcpy(page,raw+data_offset,(size_t)inode->size);
	}
	memset(raw+data_offset,0,capacity);
	inode->inline_flags&=(uint8_t)~(F2FS_INLINE_DATA|F2FS_DATA_EXIST);
	if((r=ns_inode_write_hook(store,inode)))goto out;
	if(have_data)r=f2fs_tx_write_data(store->tx,ino,0,NULL,page);
out:
	if(page)f2fs_free(page,F2FS_NS_BLOCK_SIZE);
	return r;
}

static int ns_data_write_hook(void*ctx,uint32_t ino,uint64_t offset,
	const void*data,size_t bytes){
	f2fs_ns_store*store;
	f2fs_ns_inode inode;
	uint8_t*raw;
	size_t data_offset,capacity;
	uint64_t end;
	int r;
	if((!data&&bytes)||offset>UINT64_MAX-bytes)return EINVAL;
	if(!bytes)return 0;
	end=offset+bytes;
	if(end>(uint64_t)UINT32_MAX*F2FS_NS_BLOCK_SIZE)return EFBIG;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=ns_inode_get_hook(ctx,ino,&inode)))return r;
	if(!S_ISREG(inode.mode)&&!S_ISLNK(inode.mode))return EISDIR;
	if(inode.encrypted)return ENOKEY;
	if(inode.flags&F2FS_COMPR_FL)return ENOTSUP;
	if((r=f2fs_tx_node(store->tx,ino,&raw)))return r;
	if((r=ns_inode_layout(store->super,raw,NULL,NULL,NULL,NULL,&data_offset,&capacity)))return r;
	if(inode.inline_flags&F2FS_INLINE_DATA){
		if(end<=capacity){
			if(offset>inode.size)memset(raw+data_offset+inode.size,0,(size_t)(offset-inode.size));
			memcpy(raw+data_offset+offset,data,bytes);
			inode.inline_flags|=F2FS_DATA_EXIST;
			return ns_inode_write_hook(ctx,&inode);
		}
		if((r=ns_inline_data_convert(store,ino,&inode,raw,capacity,data_offset)))return r;
	}
	return ns_data_write_range(store,ino,offset,data,bytes);
}

static int ns_write_encoded_symlink(void*ctx,uint32_t ino,const void*payload,size_t size){
	f2fs_ns_store*store;
	f2fs_ns_inode inode;
	uint8_t*raw;
	int r=ns_store_tx(ctx,&store);
	if(r)return r;
	if(!payload||size<18U||size>=F2FS_BLOCK_SIZE||ns_le16(payload)!=size-2U)return EINVAL;
	if((r=ns_inode_get_hook(ctx,ino,&inode)))return r;
	if((r=f2fs_tx_node(store->tx,ino,&raw)))return r;
	if(!S_ISLNK(inode.mode)||!inode.encrypted||
		(raw[NS_INODE_INLINE]&F2FS_INLINE_DATA))return EINVAL;
	/* The payload has CTS framing already; this write still uses default-key. */
	return ns_data_write_range(store,ino,0,payload,size);
}

static int ns_data_truncate_hook(void*ctx,uint32_t ino,uint64_t size){
	f2fs_ns_store*store;
	f2fs_ns_inode inode;
	uint8_t*raw,*page=NULL;
	f2fs_inode_crypt_ref*ref=NULL;
	blk_crypto_key key={0};
	bio_crypt_ctx crypto;
	size_t data_offset,capacity;
	uint64_t old_size,first,last;
	int r=0;
	if(size>UINT64_MAX-F2FS_NS_BLOCK_SIZE)return EFBIG;
	if(size>(uint64_t)UINT32_MAX*F2FS_NS_BLOCK_SIZE)return EFBIG;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=ns_inode_get_hook(ctx,ino,&inode)))goto out;
	if(!S_ISREG(inode.mode)&&!S_ISLNK(inode.mode)){r=EISDIR;goto out;}
	if(inode.encrypted&&!S_ISREG(inode.mode)){r=ENOTSUP;goto out;}
	if((r=f2fs_tx_node(store->tx,ino,&raw)))goto out;
	if(inode.encrypted&&
		(r=f2fs_prepare_contents(store->super,store->tx,raw,ino,&ref,&key)))goto out;
	if(inode.flags&F2FS_COMPR_FL){r=ENOTSUP;goto out;}
	if((r=ns_inode_layout(store->super,raw,NULL,NULL,NULL,NULL,&data_offset,
		&capacity)))goto out;
	old_size=inode.size;
	if(inode.inline_flags&F2FS_INLINE_DATA){
		if(size<=capacity){
			if(size<old_size)memset(raw+data_offset+size,0,capacity-(size_t)size);
			else if(size>old_size)memset(raw+data_offset+old_size,0,(size_t)(size-old_size));
			if(size)inode.inline_flags|=F2FS_DATA_EXIST;
			else inode.inline_flags&=(uint8_t)~F2FS_DATA_EXIST;
				r=ns_inode_write_hook(ctx,&inode);
			goto out;
		}
		if(ref){r=ENOTSUP;goto out;}
		if((r=ns_inline_data_convert(store,ino,&inode,raw,capacity,data_offset)))goto out;
	}
	if(size<old_size&&size%F2FS_NS_BLOCK_SIZE){
		uint32_t logical=(uint32_t)(size/F2FS_NS_BLOCK_SIZE);
		if(!(page=malloc(F2FS_NS_BLOCK_SIZE))){r=ENOMEM;goto out;}
		if(ref&&(r=f2fs_contents_ctx(ref->info,&key,logical,&crypto)))goto out;
		r=f2fs_tx_read_data(store->tx,ino,logical,ref?&crypto:NULL,page);
		if(!r){
			memset(page+size%F2FS_NS_BLOCK_SIZE,0,
				F2FS_NS_BLOCK_SIZE-(size_t)(size%F2FS_NS_BLOCK_SIZE));
			r=f2fs_tx_write_data(store->tx,ino,logical,ref?&crypto:NULL,page);
		}
		if(r)goto out;
	}
	if(size<old_size){
		first=(size+F2FS_NS_BLOCK_SIZE-1U)/F2FS_NS_BLOCK_SIZE;
		last=(old_size+F2FS_NS_BLOCK_SIZE-1U)/F2FS_NS_BLOCK_SIZE;
		if(last>UINT32_MAX+UINT64_C(1)){r=EFBIG;goto out;}
		for(uint64_t logical=first;logical<last;logical++){
			if(ref&&(r=f2fs_contents_ctx(ref->info,&key,logical,&crypto)))goto out;
			if((r=f2fs_tx_punch_data(store->tx,ino,(uint32_t)logical,
				ref?&crypto:NULL)))goto out;
		}
	}
out:
	if(page)f2fs_free(page,F2FS_NS_BLOCK_SIZE);
	f2fs_inode_crypt_put(ref);
	f2fs_wipe(&key,sizeof(key));
	return r;
}

static int ns_xattr_update(void*ctx,uint32_t ino,uint8_t index,
	const uint8_t*name,size_t name_length,const void*value,size_t value_length,
	unsigned flags,bool remove){
	f2fs_ns_store*store;
	uint8_t*raw,*xraw=NULL,*inline_output=NULL,*external_output=NULL;
	uint32_t xnid;
	size_t inline_offset,inline_size,inline_used=0,external_used=0;
	int r;
	if((r=ns_store_tx(ctx,&store)))return r;
	if((r=f2fs_tx_node(store->tx,ino,&raw)))return r;
	if((r=ns_inode_node_validate(raw,ino)))return r;
	if((r=ns_inode_layout(store->super,raw,NULL,NULL,&inline_offset,
		&inline_size,NULL,NULL)))return r;
	xnid=ns_le32(raw+NS_INODE_XATTR_NID);
	if(xnid){
		if((r=f2fs_tx_node(store->tx,xnid,&xraw)))goto out;
		if((r=ns_xattr_node_validate(xraw,xnid,ino)))goto out;
	}
	if(inline_size&&!(inline_output=calloc(1,inline_size))){r=ENOMEM;goto out;}
	if(!(external_output=calloc(1,NS_XATTR_VALID_SIZE))){r=ENOMEM;goto out;}
	if((r=f2fs_ns_xattr_segments_update(inline_size?raw+inline_offset:NULL,inline_size,
		xraw,NS_XATTR_VALID_SIZE,inline_output,external_output,index,
		name,name_length,value,value_length,flags,remove,&inline_used,
		&external_used)))goto out;
	if(inline_size)memcpy(raw+inline_offset,inline_output,inline_size);
	if(external_used<=(inline_size?0U:F2FS_NS_XATTR_HEADER_SIZE)){
		if(xnid){
			if((r=f2fs_tx_drop_node(store->tx,xnid)))goto out;
			ns_put_le32(raw+NS_INODE_XATTR_NID,0);
		}
		goto out;
	}
	if(!xnid){
		if((r=f2fs_tx_new_node(store->tx,ino,NS_XATTR_NODE_OFFSET,&xnid,&xraw)))goto out;
		ns_put_le32(raw+NS_INODE_XATTR_NID,xnid);
	}
	if((r=ns_xattr_node_validate(xraw,xnid,ino)))goto out;
	memset(xraw,0,NS_XATTR_VALID_SIZE);
	memcpy(xraw,external_output,NS_XATTR_VALID_SIZE);
	(void)inline_used;
	r=0;
out:
	if(inline_output)f2fs_free(inline_output,inline_size);
	if(external_output)f2fs_free(external_output,NS_XATTR_VALID_SIZE);
	return r;
}

static int ns_xattr_set_hook(void*ctx,uint32_t ino,uint8_t index,
	const uint8_t*name,size_t name_length,const void*value,size_t value_length,
	unsigned flags){
	return ns_xattr_update(ctx,ino,index,name,name_length,value,value_length,
		flags,false);
}

static int ns_xattr_remove_hook(void*ctx,uint32_t ino,uint8_t index,
	const uint8_t*name,size_t name_length){
	return ns_xattr_update(ctx,ino,index,name,name_length,NULL,0,0,true);
}

static bool ns_is_encryption_xattr(uint8_t index){
	return index==F2FS_NS_XATTR_INDEX_ENCRYPTION;
}

static int ns_prepare_name_hook(void*ctx,uint32_t dir,const uint8_t*name,
	size_t length,f2fs_ns_name*prepared){
	f2fs_ns_inode inode;
	f2fs_ns_store*store;
	f2fs_volume*volume;
	f2fs_inode_crypt_ref*ref=NULL;
	uint8_t ciphertext[F2FS_NS_NAME_MAX];
	size_t ciphertext_length=0;
	bool casefolded;
	int r;
	if(!prepared)return EINVAL;
	if((r=ns_inode_get_hook(ctx,dir,&inode)))return r;
	casefolded=(inode.flags&F2FS_CASEFOLD_FL)!=0;
	if((r=f2fs_ns_prepare_name(name,length,prepared)))return r;
	if(!casefolded&&!inode.encrypted)return 0;
	if((r=ns_store_tx(ctx,&store)))return r;
	volume=f2fs_volume_of(store->super);
	if(!volume)return EINVAL;
	if(casefolded&&(!(volume->feature&F2FS_FEATURE_CASEFOLD)||
		volume->encoding!=F2FS_ENCODING_UTF8_12_1))return ENOTSUP;
	if(casefolded){
		prepared->casefolded=true;
		if((r=f2fs_ns_casefold_name(&volume->encoding_map,name,length,
			(volume->encoding_flags&F2FS_SB_ENCODING_STRICT_MODE)!=0,
			prepared->folded,&prepared->folded_length)))return r;
	}
	if(!inode.encrypted){
		return f2fs_ns_hash_name(casefolded?prepared->folded:name,
			casefolded?prepared->folded_length:length,&prepared->hash);
	}
	if((length==1U&&name[0]=='.')||
		(length==2U&&name[0]=='.'&&name[1]=='.'))return 0;
	r=ns_inode_crypt_get_mode(store->super,store->tx,dir,false,casefolded,&ref);
	if(r==ENOKEY){
		fscrypt_nokey_name nokey;
		r=fscrypt_fname_from_nokey((const char*)name,length,&nokey);
		if(r)return ENOKEY;
		memset(prepared,0,sizeof(*prepared));
		memcpy(prepared->bytes,name,length);
		prepared->length=length;
		prepared->hash=nokey.hash&~F2FS_HASH_COL_BIT;
		prepared->nokey=nokey;
		prepared->encrypted=true;
		prepared->no_key=true;
		return 0;
	}
	if(r)return r;
	r=fscrypt_fname_encrypt(ref->info,name,length,ciphertext,
		sizeof(ciphertext),&ciphertext_length);
	if(!r){
		if(casefolded)r=f2fs_ns_casefold_hash(ref->info,prepared->folded,
			prepared->folded_length,&prepared->hash);
		else r=f2fs_ns_hash_name(ciphertext,ciphertext_length,&prepared->hash);
	}
	if(!r){
		memcpy(prepared->bytes,ciphertext,ciphertext_length);
		prepared->length=ciphertext_length;
		prepared->encrypted=true;
	}
	crypto_memzero(ciphertext,sizeof(ciphertext));
	f2fs_inode_crypt_put(ref);
	return r;
}

static int ns_prepare_context_hook(void*ctx,uint32_t parent,uint32_t ino,
	fscrypt_context_info*context){
	f2fs_ns_inode inode;
	f2fs_ns_store*store;
	f2fs_volume*volume;
	uint8_t*raw;
	fscrypt_context_info parent_context;
	if(!context)return EINVAL;
	int r=ns_inode_get_hook(ctx,parent,&inode);
	if(r)return r;
	if(!inode.encrypted)return ENODATA;
	if(!ino)return EINVAL;
	if((r=ns_store_tx(ctx,&store)))return r;
	if(!(volume=f2fs_volume_of(store->super))||
		!(volume->feature&F2FS_FEATURE_ENCRYPT))return ENOTSUP;
	if((r=f2fs_tx_node(store->tx,parent,&raw)))return r;
	if((r=ns_inode_context_get(store,parent,raw,&parent_context)))return r;
	if((r=mutex_lock(&volume->fscrypt_lock)))goto out;
	r=fscrypt_prepare_new_inode(&volume->fscrypt_keys,&parent_context.policy,
		parent_context.nonce,context);
	mutex_unlock(&volume->fscrypt_lock);
out:
	memset(&parent_context,0,sizeof(parent_context));
	return r;
}

static int ns_prepare_symlink_hook(void*ctx,uint32_t ino,const uint8_t*target,
	size_t length,uint8_t*out,size_t capacity,size_t*used){
	f2fs_ns_inode inode;
	int r;
	if((length&&!target)||!out||!used)return EINVAL;
	if((r=ns_inode_get_hook(ctx,ino,&inode)))return r;
	if(!S_ISLNK(inode.mode))return EINVAL;
	if(inode.encrypted){
		f2fs_ns_store*store=ctx;
		f2fs_inode_crypt_ref*ref=NULL;
		size_t ciphertext=0;
		if(capacity<19U)return ENAMETOOLONG;
		r=f2fs_inode_crypt_get(store->super,store->tx,ino,&ref);
		if(!r)r=fscrypt_fname_encrypt(ref->info,target,length,out+2,
			capacity-3U,&ciphertext);
		if(!r){
			ns_put_le16(out,ciphertext);
			*used=2U+ciphertext;
		}
		f2fs_inode_crypt_put(ref);
		return r;
	}
	if(length>capacity)return ENAMETOOLONG;
	if(length)memcpy(out,target,length);
	*used=length;
	return 0;
}

static int ns_store_begin_hook(void*ctx){
	f2fs_ns_store*store=ns_store_from_ctx(ctx);
	if(!store||!store->super)return EINVAL;
	if(store->tx)return EBUSY;
	return f2fs_tx_begin(store->super,0,&store->tx);
}

static void ns_store_abort_hook(void*ctx){
	f2fs_ns_store*store=ns_store_from_ctx(ctx);
	f2fs_tx*tx=store?store->tx:NULL;
	if(!tx)return;
	store->tx=NULL;
	f2fs_tx_abort(tx);
}

static int ns_store_commit_hook(void*ctx,uint32_t flags){
	f2fs_ns_store*store=ns_store_from_ctx(ctx);
	f2fs_tx*tx;
	if(!store||!store->tx)return EINVAL;
	if(flags&~F2FS_NS_COMMIT_CHECKPOINT)return EINVAL;
	tx=store->tx;
	store->tx=NULL;
	return f2fs_tx_commit(tx);
}

int f2fs_ns_store_bind(f2fs_ns_store*store,optical_super*super,
	f2fs_ns_store_ops*ops){
	if(!store||!super||!ops)return EINVAL;
	memset(ops,0,sizeof(*ops));
	ops->ctx=store;
	ops->begin=ns_store_begin_hook;
	ops->abort=ns_store_abort_hook;
	ops->commit=ns_store_commit_hook;
	ops->inode_get=ns_inode_get_hook;
	ops->inode_create=ns_inode_create_hook;
	ops->inode_write=ns_inode_write_hook;
	ops->inode_drop=ns_inode_drop_hook;
	ops->inode_orphan=ns_inode_orphan_hook;
	ops->dir_info=ns_dir_info_hook;
	ops->dir_read=ns_dir_read_hook;
	ops->dir_write=ns_dir_write_hook;
	ops->dir_resize=ns_dir_resize_hook;
	ops->dir_convert_inline=ns_dir_convert_inline_hook;
	ops->data_write=ns_data_write_hook;
	ops->write_encoded_symlink=ns_write_encoded_symlink;
	ops->data_truncate=ns_data_truncate_hook;
	ops->xattr_set=ns_xattr_set_hook;
	ops->xattr_remove=ns_xattr_remove_hook;
	ops->prepare_name=ns_prepare_name_hook;
	ops->prepare_context=ns_prepare_context_hook;
	ops->prepare_symlink=ns_prepare_symlink_hook;
	return f2fs_ns_store_init(store,super,ops);
}

static int ns_tx_begin(const f2fs_ns_store_ops*ops,bool*transaction){
	if(!ops||!transaction||!ops->begin||!ops->abort||!ops->commit)return EINVAL;
	*transaction=false;
	int r=ops->begin(ops->ctx);
	if(!r)*transaction=true;
	return r;
}

static void ns_tx_abort(const f2fs_ns_store_ops*ops,bool transaction){
	if(transaction&&ops->abort)ops->abort(ops->ctx);
}

static int ns_tx_finish(const f2fs_ns_store_ops*ops,bool transaction,int result){
	if(result){
		ns_tx_abort(ops,transaction);
		return result;
	}
	if(!transaction)return EINVAL;
	return ops->commit(ops->ctx,F2FS_NS_COMMIT_CHECKPOINT);
}

static void ns_touch(f2fs_ns_inode*inode,bool access,bool modify,bool change){
	timespec now;
	if(!inode||kernel_clock_gettime(CLOCK_REALTIME,&now))return;
	if(modify)change=true;
	if(access)inode->times.access=(int64_t)now.tv_sec,
		inode->times.access_nsec=(uint64_t)now.tv_nsec;
	if(modify)inode->times.modify=(int64_t)now.tv_sec,
		inode->times.modify_nsec=(uint64_t)now.tv_nsec;
	if(change)inode->times.change=(int64_t)now.tv_sec,
		inode->times.change_nsec=(uint64_t)now.tv_nsec;
}

static int ns_name(const f2fs_ns_store_ops*ops,uint32_t dir,const uint8_t*name,
	size_t length,f2fs_ns_name*prepared){
	int r;
	if(ops->prepare_name)return ops->prepare_name(ops->ctx,dir,name,length,prepared);
	if((r=f2fs_ns_prepare_name(name,length,prepared)))return r;
	return 0;
}

static int ns_name_crypto_ref(const f2fs_ns_store_ops*ops,uint32_t dir,
	const f2fs_ns_name*name,f2fs_inode_crypt_ref**ref,
	const fs_unicode_map**unicode,bool*strict){
	f2fs_ns_store*store;
	f2fs_volume*volume;
	int r;
	if(!ops||!name||!ref||!unicode||!strict)return EINVAL;
	*ref=NULL;
	*unicode=NULL;
	*strict=false;
	if(!name->casefolded||name->no_key)return 0;
	if((r=ns_store_tx(ops->ctx,&store)))return r;
	if(!(volume=f2fs_volume_of(store->super))||
		!(volume->feature&F2FS_FEATURE_CASEFOLD)||
		volume->encoding!=F2FS_ENCODING_UTF8_12_1)return ENOTSUP;
	*unicode=&volume->encoding_map;
	*strict=(volume->encoding_flags&F2FS_SB_ENCODING_STRICT_MODE)!=0;
	if(!name->encrypted)return 0;
	return ns_inode_crypt_get_mode(store->super,store->tx,dir,false,true,ref);
}

static void ns_dir_remove_entry(f2fs_ns_dir_view*view,const f2fs_ns_entry*entry){
	size_t slots=(entry->name_length+F2FS_NS_SLOT_SIZE-1U)/F2FS_NS_SLOT_SIZE;
	for(size_t i=0;i<slots;i++){
		ns_bit_clear(ns_dir_bitmap(view),entry->slot+i);
		memset(view->data+ns_dir_dentry_offset(view,entry->slot+i),0,F2FS_NS_DENTRY_SIZE);
		memset(view->data+ns_dir_name_offset(view,entry->slot+i),0,F2FS_NS_SLOT_SIZE);
	}
}

static int ns_dir_find_prepared(const f2fs_ns_store_ops*ops,uint32_t dir,
	const f2fs_ns_name*name,f2fs_ns_entry*entry){
	f2fs_ns_dir_info info;
	f2fs_inode_crypt_ref*ref=NULL;
	const fs_unicode_map*unicode=NULL;
	uint8_t*raw=NULL;
	unsigned depth;
	bool strict=false;
	int r;
	if(entry)memset(entry,0,sizeof(*entry));
	if(!ops->dir_info||!ops->dir_read)return ENOTSUP;
	if((r=ops->dir_info(ops->ctx,dir,&info)))return r;
	if(!info.inline_dir&&!info.blocks)return EUCLEAN;
	if((r=ns_name_crypto_ref(ops,dir,name,&ref,&unicode,&strict)))return r;
	if(info.inline_dir){
		f2fs_ns_dir_view view;
		if(info.inline_bytes<F2FS_NS_INLINE_MIN_SIZE){r=EIO;goto out;}
		if(!(raw=malloc(info.inline_bytes))){r=ENOMEM;goto out;}
		r=ops->dir_read(ops->ctx,dir,0,raw,info.inline_bytes);
		if(!r)r=f2fs_ns_dir_view_init(&view,raw,info.inline_bytes,true);
		if(!r)r=f2fs_ns_dir_lookup_prepared(&view,name,ref?ref->info:NULL,
			unicode,strict,entry);
		goto out;
	}
	if(info.blocks>UINT32_MAX/F2FS_NS_BLOCK_SIZE){r=EOVERFLOW;goto out;}
	if(!(raw=malloc(F2FS_NS_BLOCK_SIZE))){r=ENOMEM;goto out;}
	depth=info.dir_depth?info.dir_depth:1U;
	if(depth>63U){
		r=EIO;
		goto out;
	}
	for(unsigned level=0;level<depth;level++){
		unsigned buckets=f2fs_ns_bucket_count(level,info.dir_level);
		unsigned bucket=(uint32_t)name->hash%buckets;
		unsigned first,blocks=f2fs_ns_bucket_blocks(level);
		if((r=f2fs_ns_dir_block_index(level,info.dir_level,bucket,&first)))goto out;
		for(unsigned slot=0;slot<blocks;slot++){
			uint64_t block=(uint64_t)first+slot;
			f2fs_ns_dir_view view;
			if(block>=info.blocks)continue;
			r=ops->dir_read(ops->ctx,dir,(uint32_t)block,raw,F2FS_NS_BLOCK_SIZE);
			if(r)goto out;
			r=f2fs_ns_dir_view_init(&view,raw,F2FS_NS_BLOCK_SIZE,false);
			if(r)goto out;
			r=f2fs_ns_dir_lookup_prepared(&view,name,ref?ref->info:NULL,
				unicode,strict,entry);
			if(r!=ENOENT)goto out;
		}
	}
out:
	if(raw){
		memset(raw,0,info.inline_dir?info.inline_bytes:F2FS_NS_BLOCK_SIZE);
		free(raw);
	}
	if(ref)f2fs_inode_crypt_put(ref);
	return r;
}

int f2fs_ns_lookup(const f2fs_ns_store_ops*ops,uint32_t dir,
	const uint8_t*name,size_t length,f2fs_ns_entry*entry){
	f2fs_ns_name prepared;
	bool transaction=false;
	int r;
	if(!ops||!ops->dir_info||!ops->dir_read||!entry)return EINVAL;
	if(ops->begin){
		if((r=ns_tx_begin(ops,&transaction)))return r;
		if((r=ns_name(ops,dir,name,length,&prepared))){
			ns_tx_abort(ops,transaction);
			return r;
		}
		r=ns_dir_find_prepared(ops,dir,&prepared,entry);
		ns_tx_abort(ops,transaction);
		return r;
	}
	if((r=ns_name(ops,dir,name,length,&prepared)))return r;
	return ns_dir_find_prepared(ops,dir,&prepared,entry);
}

int f2fs_ns_readdir(const f2fs_ns_store_ops*ops,uint32_t dir,size_t index,
	char*name,size_t capacity,file_dirent_info*dirent){
	static const uint8_t types[]={
		FILE_DT_UNKNOWN,FILE_DT_REG,FILE_DT_DIR,FILE_DT_CHR,
		FILE_DT_BLK,FILE_DT_FIFO,FILE_DT_SOCK,FILE_DT_LNK,
	};
	f2fs_ns_store*store;
	f2fs_ns_inode inode;
	f2fs_ns_dir_info info;
	f2fs_inode_crypt_ref*ref=NULL;
	uint8_t*raw=NULL;
	bool transaction=false;
	int r;
	if(!ops||!name||!capacity||!ops->inode_get||!ops->dir_info||!ops->dir_read)
		return EINVAL;
	name[0]=0;
	if((r=ns_tx_begin(ops,&transaction)))return r;
	if((r=ns_store_tx(ops->ctx,&store)))goto out;
	if((r=ops->inode_get(ops->ctx,dir,&inode)))goto out;
	if(!S_ISDIR(inode.mode)){r=ENOTDIR;goto out;}
	if((r=ops->dir_info(ops->ctx,dir,&info)))goto out;
	if(!info.inline_dir&&!info.blocks){r=EUCLEAN;goto out;}
	if(inode.encrypted){
		r=ns_inode_crypt_get_mode(store->super,store->tx,dir,false,
			(inode.flags&F2FS_CASEFOLD_FL)!=0,&ref);
		if(r==ENOKEY)r=0;
		else if(r)goto out;
	}
	size_t bytes=info.inline_dir?info.inline_bytes:F2FS_NS_BLOCK_SIZE;
	if(!bytes){r=EIO;goto out;}
	if(!(raw=malloc(bytes))){r=ENOMEM;goto out;}
	size_t ordinal=0;
	uint32_t blocks=info.inline_dir?1U:info.blocks;
	for(uint32_t block=0;block<blocks;block++){
		f2fs_ns_dir_view view;
		f2fs_ns_entry entry;
		uint16_t cursor=0;
		if((r=ops->dir_read(ops->ctx,dir,block,raw,bytes)))goto out;
		if((r=f2fs_ns_dir_view_init(&view,raw,bytes,info.inline_dir)))goto out;
		while(!(r=f2fs_ns_dir_next(&view,&cursor,&entry))){
			if(ordinal++!=index)continue;
			if((entry.name_length==1U&&entry.name[0]=='.')||
				(entry.name_length==2U&&entry.name[0]=='.'&&entry.name[1]=='.')){
				if(entry.name_length>=capacity)r=ENAMETOOLONG;
				else{
					memcpy(name,entry.name,entry.name_length);
					name[entry.name_length]=0;
					r=0;
				}
			}else if(inode.encrypted&&!ref){
				r=fscrypt_fname_to_nokey(entry.name,entry.name_length,
					entry.hash&~F2FS_HASH_COL_BIT,0,name,capacity);
				}else if(inode.encrypted){
					size_t length=0;
					uint8_t*decoded=malloc(entry.name_length);
					if(!decoded){r=ENOMEM;goto out;}
					r=fscrypt_fname_decrypt(ref->info,entry.name,entry.name_length,
						decoded,entry.name_length,&length);
					if(!r){
						if(length>=capacity)r=ENAMETOOLONG;
						else if((r=ns_name_check(decoded,length,false)))r=EUCLEAN;
						else{memcpy(name,decoded,length);name[length]=0;}
					}
					crypto_memzero(decoded,entry.name_length);
					free(decoded);
			}else{
				if(entry.name_length>=capacity)r=ENAMETOOLONG;
				else{
					memcpy(name,entry.name,entry.name_length);
					name[entry.name_length]=0;
					r=0;
				}
			}
			if(!r&&dirent){
				dirent->ino=entry.ino;
				dirent->type=entry.type<ARRAY_SIZE(types)?types[entry.type]:FILE_DT_UNKNOWN;
			}
			goto out;
		}
		if(r!=ENOENT)goto out;
	}
	r=ENOENT;
out:
	if(ref)f2fs_inode_crypt_put(ref);
	if(raw){
		memset(raw,0,bytes);
		free(raw);
	}
	ns_tx_abort(ops,transaction);
	return r;
}

static int ns_dir_count_entries(const f2fs_ns_store_ops*ops,uint32_t dir,
	const f2fs_ns_dir_info*info,size_t*count){
	uint8_t*raw=NULL;
	size_t bytes,entries=0;
	uint32_t blocks;
	int r=0;
	if(!ops||!info||!count||!ops->dir_read)return EINVAL;
	bytes=info->inline_dir?info->inline_bytes:F2FS_NS_BLOCK_SIZE;
	blocks=info->inline_dir?1U:info->blocks;
	if(!bytes||!blocks)return EUCLEAN;
	if(!(raw=malloc(bytes)))return ENOMEM;
	for(uint32_t block=0;block<blocks;block++){
		f2fs_ns_dir_view view;
		f2fs_ns_entry entry;
		uint16_t cursor=0;
		if((r=ops->dir_read(ops->ctx,dir,block,raw,bytes)))break;
		if((r=f2fs_ns_dir_view_init(&view,raw,bytes,info->inline_dir)))break;
		while(!(r=f2fs_ns_dir_next(&view,&cursor,&entry))){
			if((entry.name_length==1U&&entry.name[0]=='.')||
				(entry.name_length==2U&&entry.name[0]=='.'&&entry.name[1]=='.'))
				continue;
			entries++;
			if(entries>F2FS_DIRECTORY_ENTRIES_MAX){r=EFBIG;break;}
		}
		if(r!=ENOENT)break;
		r=0;
	}
	memset(raw,0,bytes);
	free(raw);
	if(!r)*count=entries;
	return r;
}

static int ns_dir_write_new(const f2fs_ns_store_ops*ops,uint32_t dir,
	f2fs_ns_dir_info*info,const f2fs_ns_name*name,uint32_t ino,uint8_t type){
	f2fs_inode_crypt_ref*ref=NULL;
	const fs_unicode_map*unicode=NULL;
	uint8_t*raw=NULL;
	size_t inline_bytes=0;
	size_t entry_count=0;
	bool strict=false;
	int r=ENOSPC;
	if((r=ns_dir_count_entries(ops,dir,info,&entry_count)))return r;
	if(entry_count>=F2FS_DIRECTORY_ENTRIES_MAX)return EFBIG;
	if((r=ns_name_crypto_ref(ops,dir,name,&ref,&unicode,&strict)))return r;
	if(info->inline_dir){
		f2fs_ns_dir_view view;
		if(info->inline_bytes<F2FS_NS_INLINE_MIN_SIZE){r=EIO;goto out;}
		inline_bytes=info->inline_bytes;
		if(!(raw=malloc(info->inline_bytes))){r=ENOMEM;goto out;}
		r=ops->dir_read(ops->ctx,dir,0,raw,info->inline_bytes);
		if(r)goto out;
		if((r=f2fs_ns_dir_view_init(&view,raw,info->inline_bytes,true)))goto out;
		if(!r)r=f2fs_ns_dir_insert_prepared(&view,ino,type,name,
			ref?ref->info:NULL,unicode,strict,NULL);
		if(!r)r=ops->dir_write(ops->ctx,dir,0,raw,info->inline_bytes);
		if(r!=ENOSPC)goto out;
		if(!ops->dir_resize||!ops->dir_convert_inline){r=ENOTSUP;goto out;}
		{
			uint8_t*block=calloc(1,F2FS_NS_BLOCK_SIZE);
			if(!block){r=ENOMEM;goto out;}
			r=f2fs_ns_dir_convert(raw,info->inline_bytes,block,F2FS_NS_BLOCK_SIZE);
			if(!r)r=ops->dir_convert_inline(ops->ctx,dir,raw,info->inline_bytes,
				block,F2FS_NS_BLOCK_SIZE);
			memset(block,0,F2FS_NS_BLOCK_SIZE);
			free(block);
		}
		if(!r){
			info->inline_dir=false;
			info->blocks=1;
			info->dir_depth=1;
			info->inline_bytes=0;
			memset(raw,0,inline_bytes);
			free(raw);
			raw=NULL;
		}
		if(r)goto out;
	}
	if(!(raw=malloc(F2FS_NS_BLOCK_SIZE))){r=ENOMEM;goto out;}
	for(unsigned level=0;level<63U;level++){
		unsigned buckets=f2fs_ns_bucket_count(level,info->dir_level);
		unsigned bucket=(uint32_t)name->hash%buckets;
		unsigned first,blocks=f2fs_ns_bucket_blocks(level);
		if((r=f2fs_ns_dir_block_index(level,info->dir_level,bucket,&first)))goto out;
		for(unsigned index=0;index<blocks;index++){
			uint64_t logical=(uint64_t)first+index;
			f2fs_ns_dir_view view;
			if(logical>UINT32_MAX/F2FS_NS_BLOCK_SIZE){r=EFBIG;goto out;}
			if(logical<info->blocks){
				r=ops->dir_read(ops->ctx,dir,(uint32_t)logical,raw,F2FS_NS_BLOCK_SIZE);
				if(r)goto out;
			}else memset(raw,0,F2FS_NS_BLOCK_SIZE);
			if((r=f2fs_ns_dir_view_init(&view,raw,F2FS_NS_BLOCK_SIZE,false)))goto out;
			r=f2fs_ns_dir_insert_prepared(&view,ino,type,name,
				ref?ref->info:NULL,unicode,strict,NULL);
			if(r==ENOSPC)continue;
			if(r)goto out;
			if(logical>=info->blocks){
				if(!ops->dir_resize){r=ENOTSUP;goto out;}
				if((r=ops->dir_resize(ops->ctx,dir,
					(logical+1U)*F2FS_NS_BLOCK_SIZE)))goto out;
				info->blocks=(uint32_t)logical+1U;
			}
			if((r=ops->dir_write(ops->ctx,dir,(uint32_t)logical,raw,
				F2FS_NS_BLOCK_SIZE)))goto out;
			if(level+1U>info->dir_depth){
				f2fs_ns_inode inode;
				if(!ops->inode_get||!ops->inode_write){r=ENOTSUP;goto out;}
				if((r=ops->inode_get(ops->ctx,dir,&inode)))goto out;
				inode.dir_depth=(uint8_t)(level+1U);
				if((r=ops->inode_write(ops->ctx,&inode)))goto out;
				info->dir_depth=inode.dir_depth;
			}
			goto out;
		}
	}
	r=ENOSPC;
out:
	if(raw){memset(raw,0,info->inline_dir?info->inline_bytes:F2FS_NS_BLOCK_SIZE);free(raw);}
	if(ref)f2fs_inode_crypt_put(ref);
	return r;
}

static int ns_dir_remove_name(const f2fs_ns_store_ops*ops,uint32_t dir,
	const f2fs_ns_name*name,f2fs_ns_entry*removed){
	f2fs_ns_dir_info info;
	f2fs_inode_crypt_ref*ref=NULL;
	const fs_unicode_map*unicode=NULL;
	uint8_t*raw=NULL;
	bool strict=false;
	int r;
	if((r=ops->dir_info(ops->ctx,dir,&info)))return r;
	if(!info.inline_dir&&!info.blocks)return EUCLEAN;
	if((r=ns_name_crypto_ref(ops,dir,name,&ref,&unicode,&strict)))return r;
	if(info.inline_dir){
		f2fs_ns_dir_view view;
		f2fs_ns_entry entry;
		if(!(raw=malloc(info.inline_bytes))){r=ENOMEM;goto out;}
		r=ops->dir_read(ops->ctx,dir,0,raw,info.inline_bytes);
		if(!r)r=f2fs_ns_dir_view_init(&view,raw,info.inline_bytes,true);
		if(!r)r=f2fs_ns_dir_lookup_prepared(&view,name,ref?ref->info:NULL,
			unicode,strict,&entry);
		if(!r){
			ns_dir_remove_entry(&view,&entry);
			if(removed)*removed=entry;
		}
		if(!r)r=ops->dir_write(ops->ctx,dir,0,raw,info.inline_bytes);
		goto out;
	}
	if(!(raw=malloc(F2FS_NS_BLOCK_SIZE))){r=ENOMEM;goto out;}
	r=ENOENT;
	for(uint32_t block=0;block<info.blocks;block++){
		f2fs_ns_dir_view view;
		f2fs_ns_entry entry;
		r=ops->dir_read(ops->ctx,dir,block,raw,F2FS_NS_BLOCK_SIZE);
		if(r)break;
		r=f2fs_ns_dir_view_init(&view,raw,F2FS_NS_BLOCK_SIZE,false);
		if(r)break;
		r=f2fs_ns_dir_lookup_prepared(&view,name,ref?ref->info:NULL,
			unicode,strict,&entry);
		if(r==ENOENT)continue;
		if(!r){
			ns_dir_remove_entry(&view,&entry);
			if(removed)*removed=entry;
		}
		if(!r)r=ops->dir_write(ops->ctx,dir,block,raw,F2FS_NS_BLOCK_SIZE);
		break;
	}
	out:
	if(raw){
		memset(raw,0,info.inline_dir?info.inline_bytes:F2FS_NS_BLOCK_SIZE);
		free(raw);
	}
	if(ref)f2fs_inode_crypt_put(ref);
	return r;
}

static __attribute__((unused)) int ns_dir_replace_name(const f2fs_ns_store_ops*ops,uint32_t dir,
	const f2fs_ns_name*name,uint32_t ino,uint8_t type){
	f2fs_ns_dir_info info;
	uint8_t*raw=NULL;
	int r;
	if((r=ops->dir_info(ops->ctx,dir,&info)))return r;
	size_t bytes=info.inline_dir?info.inline_bytes:F2FS_NS_BLOCK_SIZE;
	if(!(raw=malloc(bytes)))return ENOMEM;
	uint32_t blocks=info.inline_dir?1U:info.blocks;
	r=ENOENT;
	for(uint32_t block=0;block<blocks;block++){
		f2fs_ns_dir_view view;
		if((r=ops->dir_read(ops->ctx,dir,block,raw,bytes)))break;
		if((r=f2fs_ns_dir_view_init(&view,raw,bytes,info.inline_dir)))break;
		r=f2fs_ns_dir_replace(&view,name,ino,type);
		if(r==ENOENT)continue;
		if(!r)r=ops->dir_write(ops->ctx,dir,block,raw,bytes);
		break;
	}
	memset(raw,0,bytes);
	free(raw);
	return r;
}

static int ns_dir_empty_store(const f2fs_ns_store_ops*ops,uint32_t dir,bool*empty){
	f2fs_ns_dir_info info;
	uint8_t*raw=NULL;
	int r;
	if(!empty)return EINVAL;
	if((r=ops->dir_info(ops->ctx,dir,&info)))return r;
	*empty=true;
	if(!info.inline_dir&&!info.blocks)return EUCLEAN;
	if(info.inline_dir){
		f2fs_ns_dir_view view;
		if(!(raw=malloc(info.inline_bytes)))return ENOMEM;
		r=ops->dir_read(ops->ctx,dir,0,raw,info.inline_bytes);
		if(!r)r=f2fs_ns_dir_view_init(&view,raw,info.inline_bytes,true);
		if(!r)*empty=f2fs_ns_dir_empty(&view);
		memset(raw,0,info.inline_bytes);
		free(raw);
		return r;
	}
	if(!(raw=malloc(F2FS_NS_BLOCK_SIZE)))return ENOMEM;
	for(uint32_t block=0;block<info.blocks;block++){
		f2fs_ns_dir_view view;
		r=ops->dir_read(ops->ctx,dir,block,raw,F2FS_NS_BLOCK_SIZE);
		if(r)break;
		r=f2fs_ns_dir_view_init(&view,raw,F2FS_NS_BLOCK_SIZE,false);
		if(r)break;
		if(!f2fs_ns_dir_empty(&view)){*empty=false;break;}
	}
	memset(raw,0,F2FS_NS_BLOCK_SIZE);
	free(raw);
	return r;
}

static uint8_t ns_file_type(mode_t mode){
	if(S_ISREG(mode))return 1U;
	if(S_ISDIR(mode))return 2U;
	if(S_ISLNK(mode))return 7U;
	return 0U;
}

static int ns_encode_context(const fscrypt_context_info*context,
	uint8_t wire[FSCRYPT_CONTEXT_V2_SIZE]){
	const fscrypt_policy_info*policy;
	if(!context)return EINVAL;
	policy=&context->policy;
	memset(wire,0,FSCRYPT_CONTEXT_V2_SIZE);
	if(policy->version==FSCRYPT_POLICY_V1){
		wire[0]=FSCRYPT_CONTEXT_V1;
		wire[1]=policy->contents_mode;
		wire[2]=policy->filenames_mode;
		wire[3]=policy->flags;
		if(policy->key_reference_size!=FSCRYPT_KEY_DESCRIPTOR_SIZE)return EINVAL;
		memcpy(wire+4,policy->key_reference,FSCRYPT_KEY_DESCRIPTOR_SIZE);
		memcpy(wire+FSCRYPT_POLICY_V1_SIZE,context->nonce,sizeof(context->nonce));
		return 0;
	}
	if(policy->version!=FSCRYPT_POLICY_V2||
		policy->key_reference_size!=FSCRYPT_KEY_IDENTIFIER_SIZE)return ENOTSUP;
	wire[0]=FSCRYPT_CONTEXT_V2;
	wire[1]=policy->contents_mode;
	wire[2]=policy->filenames_mode;
	wire[3]=policy->flags;
	wire[4]=policy->log2_data_unit_size;
	memcpy(wire+5,policy->reserved,sizeof(policy->reserved));
	memcpy(wire+8,policy->key_reference,FSCRYPT_KEY_IDENTIFIER_SIZE);
	memcpy(wire+FSCRYPT_POLICY_V2_SIZE,context->nonce,sizeof(context->nonce));
	return 0;
}

static int ns_write_context(const f2fs_ns_store_ops*ops,uint32_t parent,
	f2fs_ns_inode*inode){
	fscrypt_context_info context;
	uint8_t wire[FSCRYPT_CONTEXT_V2_SIZE];
	int r;
	if(!inode->encrypted||!ops->prepare_context)return 0;
	memset(&context,0,sizeof(context));
	r=ops->prepare_context(ops->ctx,parent,inode->ino,&context);
	if(r==ENODATA)return 0;
	if(r)return r;
	if((r=ns_encode_context(&context,wire)))return r;
	if(!ops->xattr_set)return ENOTSUP;
	r=ops->xattr_set(ops->ctx,inode->ino,F2FS_NS_XATTR_INDEX_ENCRYPTION,
		(const uint8_t*)F2FS_NS_XATTR_CONTEXT_NAME,1U,wire,sizeof(wire),
		F2FS_NS_XATTR_CREATE);
	memset(wire,0,sizeof(wire));
	if(!r)inode->encrypted=true;
	return r;
}

static int ns_context_permitted(const f2fs_ns_store_ops*ops,
	const f2fs_ns_inode*parent,const f2fs_ns_inode*inode){
	f2fs_ns_store*store;
	fscrypt_context_info parent_context={0},inode_context={0};
	uint8_t*parent_raw,*inode_raw;
	int r;
	if(!ops||!parent||!inode||!parent->ino||!inode->ino)return EINVAL;
	if(parent->encrypted!=inode->encrypted)return EXDEV;
	if(!parent->encrypted)return 0;
	if((r=ns_store_tx(ops->ctx,&store)))return r;
	if((r=f2fs_tx_node(store->tx,parent->ino,&parent_raw)))goto out;
	if((r=f2fs_tx_node(store->tx,inode->ino,&inode_raw)))goto out;
	if((r=ns_inode_context_get(store,parent->ino,parent_raw,&parent_context)))goto out;
	if((r=ns_inode_context_get(store,inode->ino,inode_raw,&inode_context)))goto out;
	r=fscrypt_policies_equal(&parent_context.policy,&inode_context.policy)?0:EXDEV;
out:
	crypto_memzero(&parent_context,sizeof(parent_context));
	crypto_memzero(&inode_context,sizeof(inode_context));
	return r;
}

static int ns_init_directory(const f2fs_ns_store_ops*ops,f2fs_ns_inode*inode,
	uint32_t parent){
	f2fs_ns_dir_info info;
	f2fs_ns_name dot,dotdot;
	uint8_t*raw=NULL;
	int r;
	if((r=ops->dir_info(ops->ctx,inode->ino,&info)))return r;
	if((r=f2fs_ns_prepare_name((const uint8_t*)".",1,&dot)))return r;
	if((r=f2fs_ns_prepare_name((const uint8_t*)"..",2,&dotdot)))return r;
	if(info.inline_dir){
		f2fs_ns_dir_view view;
		if(info.inline_bytes<F2FS_NS_INLINE_MIN_SIZE)return EIO;
		if(!(raw=calloc(1,info.inline_bytes)))return ENOMEM;
		if((r=f2fs_ns_dir_view_init(&view,raw,info.inline_bytes,true)))goto out;
		if((r=f2fs_ns_dir_insert(&view,inode->ino,2U,&dot,NULL)))goto out;
		if((r=f2fs_ns_dir_insert(&view,parent,2U,&dotdot,NULL)))goto out;
		r=ops->dir_write(ops->ctx,inode->ino,0,raw,info.inline_bytes);
		if(!r)inode->size=info.inline_bytes;
		goto out;
	}
	if(!info.blocks){
		if(!ops->dir_resize){r=ENOTSUP;goto out;}
		if((r=ops->dir_resize(ops->ctx,inode->ino,F2FS_NS_BLOCK_SIZE)))goto out;
		info.blocks=1;
	}
	{
		f2fs_ns_dir_view view;
		if(!(raw=calloc(1,F2FS_NS_BLOCK_SIZE))){r=ENOMEM;goto out;}
		if((r=f2fs_ns_dir_view_init(&view,raw,F2FS_NS_BLOCK_SIZE,false)))goto out;
		if((r=f2fs_ns_dir_insert(&view,inode->ino,2U,&dot,NULL)))goto out;
		if((r=f2fs_ns_dir_insert(&view,parent,2U,&dotdot,NULL)))goto out;
		r=ops->dir_write(ops->ctx,inode->ino,0,raw,F2FS_NS_BLOCK_SIZE);
		if(!r)inode->size=F2FS_NS_BLOCK_SIZE;
	}
out:
	if(raw){memset(raw,0,info.inline_dir?info.inline_bytes:F2FS_NS_BLOCK_SIZE);free(raw);}
	return r;
}

static int ns_create_common(const f2fs_ns_store_ops*ops,uint32_t parent,
	const uint8_t*name,size_t length,mode_t mode,const uint8_t*target,
	size_t target_length,f2fs_ns_inode*created){
	f2fs_ns_inode parent_inode,inode;
	f2fs_ns_name prepared;
	bool transaction=false,created_inode=false;
	uint8_t*encoded=NULL;
	size_t encoded_length=0;
	uint8_t type;
	f2fs_ns_dir_info dir_info;
	int r;
	if(!ops||!ops->inode_get||!ops->inode_create||!ops->inode_write||
		!ops->dir_info||!ops->dir_read||!ops->dir_write||!ops->inode_drop)
		return ENOTSUP;
	if((r=ns_tx_begin(ops,&transaction)))return r;
	if((r=ops->inode_get(ops->ctx,parent,&parent_inode)))goto fail;
	if(!S_ISDIR(parent_inode.mode)){r=ENOTDIR;goto fail;}
	if((r=ns_name(ops,parent,name,length,&prepared)))goto fail;
	if((r=ns_dir_find_prepared(ops,parent,&prepared,NULL))!=ENOENT){
		if(!r)r=EEXIST;
		goto fail;
	}
	memset(&inode,0,sizeof(inode));
	if((r=ops->inode_create(ops->ctx,parent,mode,&inode)))goto fail;
	created_inode=true;
	if(!inode.ino){r=EIO;goto fail;}
	inode.parent_ino=parent;
	inode.mode=mode;
	inode.links=S_ISDIR(mode)?2U:1U;
	inode.encrypted=parent_inode.encrypted;
	if(S_ISDIR(mode)&&(parent_inode.flags&F2FS_CASEFOLD_FL))
		inode.flags|=F2FS_CASEFOLD_FL;
	if(!S_ISDIR(mode)&&inode.encrypted){
		inode.inline_flags&=(uint8_t)~(F2FS_INLINE_DATA|F2FS_DATA_EXIST);
	}
	if((r=ns_write_context(ops,parent,&inode)))goto fail;
	if(inode.encrypted&&(r=ops->inode_write(ops->ctx,&inode)))goto fail;
	if(S_ISDIR(mode)&&(r=ns_init_directory(ops,&inode,parent)))goto fail;
	if(target){
		if(target_length>4096U){r=ENAMETOOLONG;goto fail;}
		if(!(encoded=malloc(4096U))){r=ENOMEM;goto fail;}
		if(ops->prepare_symlink)
			r=ops->prepare_symlink(ops->ctx,inode.ino,target,target_length,encoded,4096U,
				&encoded_length);
		else if(inode.encrypted)r=ENOTSUP;
		else{
			if(target_length>4096U){r=ENAMETOOLONG;goto fail;}
			memcpy(encoded,target,target_length);
			encoded_length=target_length;
			r=0;
		}
		if(r)goto fail;
		if(inode.encrypted){
			if(!ops->write_encoded_symlink){r=ENOTSUP;goto fail;}
			r=ops->write_encoded_symlink(ops->ctx,inode.ino,encoded,encoded_length);
		}else if(ops->data_write)r=ops->data_write(ops->ctx,inode.ino,0,encoded,encoded_length);
		else r=ENOTSUP;
		if(r)goto fail;
		inode.size=encoded_length;
	}
	if((r=ops->inode_write(ops->ctx,&inode)))goto fail;
	type=ns_file_type(mode);
	if((r=ops->dir_info(ops->ctx,parent,&dir_info)))goto fail;
	if((r=ns_dir_write_new(ops,parent,&dir_info,&prepared,inode.ino,type)))goto fail;
	if(S_ISDIR(mode)){
		if(parent_inode.links==UINT32_MAX){r=EMLINK;goto fail;}
		parent_inode.links++;
	}
	ns_touch(&parent_inode,false,true,true);
	if((r=ops->inode_write(ops->ctx,&parent_inode)))goto fail;
	if(created)*created=inode;
	if(encoded){memset(encoded,0,4096U);free(encoded);}
	return ns_tx_finish(ops,transaction,0);
fail:
	if(encoded){memset(encoded,0,4096U);free(encoded);}
	if(created_inode&&!transaction)ops->inode_drop(ops->ctx,inode.ino);
	return ns_tx_finish(ops,transaction,r);
}

int f2fs_ns_create(const f2fs_ns_store_ops*ops,uint32_t parent,
	const uint8_t*name,size_t length,mode_t mode,uint32_t flags,
	f2fs_ns_inode*created){
	if(flags&F2FS_NS_CREATE_DIRECTORY)mode=(mode&07777U)|S_IFDIR;
	else if(!(mode&S_IFMT))mode|=S_IFREG;
	return ns_create_common(ops,parent,name,length,mode,NULL,0,created);
}

int f2fs_ns_symlink(const f2fs_ns_store_ops*ops,uint32_t parent,
	const uint8_t*name,size_t length,const uint8_t*target,size_t target_length,
	f2fs_ns_inode*created){
	if(!target&&target_length)return EINVAL;
	return ns_create_common(ops,parent,name,length,S_IFLNK|0777U,target,target_length,created);
}

int f2fs_ns_link(const f2fs_ns_store_ops*ops,uint32_t parent,
	const uint8_t*name,size_t length,uint32_t source){
	f2fs_ns_inode parent_inode,inode;
	f2fs_ns_dir_info dir_info;
	f2fs_ns_name prepared;
	bool transaction=false;
	int r;
	if(!ops||!ops->inode_get||!ops->inode_write)return ENOTSUP;
	if((r=ns_tx_begin(ops,&transaction)))return r;
	if((r=ops->inode_get(ops->ctx,parent,&parent_inode)))goto fail;
	if(!S_ISDIR(parent_inode.mode)){r=ENOTDIR;goto fail;}
	if((r=ops->inode_get(ops->ctx,source,&inode)))goto fail;
	if(!inode.links){r=ENOENT;goto fail;}
	if((r=ns_context_permitted(ops,&parent_inode,&inode)))goto fail;
	if(S_ISDIR(inode.mode)){r=EPERM;goto fail;}
	if((r=ns_name(ops,parent,name,length,&prepared)))goto fail;
	if((r=ns_dir_find_prepared(ops,parent,&prepared,NULL))!=ENOENT){
		if(!r)r=EEXIST;
		goto fail;
	}
	if(inode.links==UINT32_MAX){r=EMLINK;goto fail;}
	if((r=ops->dir_info(ops->ctx,parent,&dir_info)))goto fail;
	if((r=ns_dir_write_new(ops,parent,&dir_info,&prepared,source,
		ns_file_type(inode.mode))))goto fail;
	inode.links++;
	ns_touch(&inode,false,false,true);
	ns_touch(&parent_inode,false,true,true);
	if((r=ops->inode_write(ops->ctx,&inode)))goto fail;
	if((r=ops->inode_write(ops->ctx,&parent_inode)))goto fail;
	return ns_tx_finish(ops,transaction,0);
fail:
	return ns_tx_finish(ops,transaction,r);
}

int f2fs_ns_unlink_expected(const f2fs_ns_store_ops*ops,uint32_t parent,
	const uint8_t*name,size_t length,uint32_t expected_ino,bool directory){
	f2fs_ns_inode parent_inode,inode;
	f2fs_ns_name prepared;
	f2fs_ns_entry entry;
	bool transaction=false,empty;
	int r;
	if(!ops||!ops->inode_get||!ops->inode_write||!ops->inode_orphan)return ENOTSUP;
	if((r=ns_tx_begin(ops,&transaction)))return r;
	if((r=ops->inode_get(ops->ctx,parent,&parent_inode)))goto fail;
	if(!S_ISDIR(parent_inode.mode)){r=ENOTDIR;goto fail;}
	if((r=ns_name(ops,parent,name,length,&prepared)))goto fail;
	if((r=ns_dir_find_prepared(ops,parent,&prepared,&entry)))goto fail;
	if(expected_ino&&entry.ino!=expected_ino){r=ESTALE;goto fail;}
	if((r=ops->inode_get(ops->ctx,entry.ino,&inode)))goto fail;
	if(directory!=S_ISDIR(inode.mode)){r=directory?ENOTDIR:EISDIR;goto fail;}
	if(S_ISDIR(inode.mode)){
		if((r=ns_dir_empty_store(ops,inode.ino,&empty)))goto fail;
		if(!empty){r=ENOTEMPTY;goto fail;}
	}
	if((r=ns_dir_remove_name(ops,parent,&prepared,NULL)))goto fail;
	if(S_ISDIR(inode.mode)){
		if(!parent_inode.links){r=EIO;goto fail;}
		parent_inode.links--;
		inode.links=0;
	}else{
		if(!inode.links){r=EIO;goto fail;}
		inode.links--;
	}
	ns_touch(&parent_inode,false,true,true);
	ns_touch(&inode,false,false,true);
	if((r=ops->inode_write(ops->ctx,&parent_inode)))goto fail;
	if((r=ops->inode_write(ops->ctx,&inode)))goto fail;
	if(!inode.links&&(r=ops->inode_orphan(ops->ctx,inode.ino)))goto fail;
	return ns_tx_finish(ops,transaction,0);
fail:
	return ns_tx_finish(ops,transaction,r);
}

int f2fs_ns_unlink(const f2fs_ns_store_ops*ops,uint32_t parent,
	const uint8_t*name,size_t length,bool directory){
	return f2fs_ns_unlink_expected(ops,parent,name,length,0,directory);
}

static int ns_parent_cycle(const f2fs_ns_store_ops*ops,uint32_t source,
	uint32_t parent){
	f2fs_ns_inode inode;
	for(unsigned depth=0;depth<F2FS_NS_MAX_PARENT_DEPTH;depth++){
		if(parent==source)return EINVAL;
		if(!parent)return 0;
		if(!ops->inode_get)return ENOTSUP;
		if(ops->inode_get(ops->ctx,parent,&inode))return EIO;
		if(!inode.parent_ino||inode.parent_ino==parent)return 0;
		parent=inode.parent_ino;
	}
	return ELOOP;
}

int f2fs_ns_rename_expected_target(const f2fs_ns_store_ops*ops,
	uint32_t old_parent,const uint8_t*old_name,size_t old_length,
	uint32_t expected_ino,bool target_present,uint32_t target_ino,
	uint32_t new_parent,const uint8_t*new_name,size_t new_length){
	f2fs_ns_inode old_dir,new_dir,source,victim={0};
	f2fs_ns_name old_prepared,new_prepared;
	f2fs_ns_entry source_entry,victim_entry;
	f2fs_ns_dir_info dir_info;
	bool transaction=false,empty;
	int r;
	if(!ops||!ops->inode_get||!ops->inode_write)return ENOTSUP;
	if((r=ns_tx_begin(ops,&transaction)))return r;
	if((r=ops->inode_get(ops->ctx,old_parent,&old_dir)))goto fail;
	if((r=ops->inode_get(ops->ctx,new_parent,&new_dir)))goto fail;
	if(!S_ISDIR(old_dir.mode)||!S_ISDIR(new_dir.mode)){r=ENOTDIR;goto fail;}
	if((r=ns_name(ops,old_parent,old_name,old_length,&old_prepared)))goto fail;
	if((r=ns_name(ops,new_parent,new_name,new_length,&new_prepared)))goto fail;
	if((r=ns_dir_find_prepared(ops,old_parent,&old_prepared,&source_entry)))goto fail;
	if(expected_ino&&source_entry.ino!=expected_ino){r=ESTALE;goto fail;}
	if((r=ops->inode_get(ops->ctx,source_entry.ino,&source)))goto fail;
	if((r=ns_context_permitted(ops,&new_dir,&source)))goto fail;
	if(source.ino==0||source.ino==old_dir.ino){r=EINVAL;goto fail;}
	if(source.ino==new_parent&&(S_ISDIR(source.mode))){r=EINVAL;goto fail;}
	if(S_ISDIR(source.mode)&&(r=ns_parent_cycle(ops,source.ino,new_parent)))goto fail;
	if(old_parent==new_parent&&old_prepared.length==new_prepared.length&&
		!memcmp(old_prepared.bytes,new_prepared.bytes,old_prepared.length))
		return ns_tx_finish(ops,transaction,0);
	r=ns_dir_find_prepared(ops,new_parent,&new_prepared,&victim_entry);
	if(target_present){
		if(r==ENOENT){r=ESTALE;goto fail;}
		if(r||victim_entry.ino!=target_ino){r=r? r:ESTALE;goto fail;}
	}else if(r!=ENOENT){
		if(!r)r=ESTALE;
		goto fail;
	}
	if(r!=ENOENT){
		if(r)goto fail;
		if(victim_entry.ino==source.ino)
			return ns_tx_finish(ops,transaction,0);
		if((r=ops->inode_get(ops->ctx,victim_entry.ino,&victim)))goto fail;
		if(S_ISDIR(victim.mode)!=S_ISDIR(source.mode)){
			r=S_ISDIR(victim.mode)?EISDIR:ENOTDIR;
			goto fail;
		}
		if(S_ISDIR(victim.mode)){
			if((r=ns_dir_empty_store(ops,victim.ino,&empty)))goto fail;
			if(!empty){r=ENOTEMPTY;goto fail;}
		}
		if((r=ns_dir_remove_name(ops,new_parent,&new_prepared,NULL)))goto fail;
		if(S_ISDIR(victim.mode)){
			if(!new_dir.links){r=EIO;goto fail;}
			victim.links=0;
		}else{
			if(!victim.links){r=EIO;goto fail;}
			victim.links--;
		}
		ns_touch(&victim,false,false,true);
	}
	if((r=ns_dir_remove_name(ops,old_parent,&old_prepared,NULL)))goto fail;
	if((r=ops->dir_info(ops->ctx,new_parent,&dir_info)))goto fail;
	if((r=ns_dir_write_new(ops,new_parent,&dir_info,&new_prepared,source.ino,
		ns_file_type(source.mode))))goto fail;
	if(S_ISDIR(source.mode)&&old_parent!=new_parent){
		if(!old_dir.links){r=EIO;goto fail;}
		old_dir.links--;
		if(victim.ino){
			if(!S_ISDIR(victim.mode)){r=EIO;goto fail;}
		}else{
			if(new_dir.links==UINT32_MAX){r=EMLINK;goto fail;}
			new_dir.links++;
		}
		f2fs_ns_name dotdot;
		if((r=f2fs_ns_prepare_name((const uint8_t*)"..",2U,&dotdot)))goto fail;
		if((r=ns_dir_replace_name(ops,source.ino,&dotdot,new_parent,2U)))goto fail;
		source.parent_ino=new_parent;
	}
	ns_touch(&old_dir,false,true,true);
	if(new_parent!=old_parent)ns_touch(&new_dir,false,true,true);
	ns_touch(&source,false,false,true);
	if((r=ops->inode_write(ops->ctx,&source)))goto fail;
	if((r=ops->inode_write(ops->ctx,&old_dir)))goto fail;
	if(new_parent!=old_parent&&(r=ops->inode_write(ops->ctx,&new_dir)))goto fail;
	if(victim.ino){
		if((r=ops->inode_write(ops->ctx,&victim)))goto fail;
		if(!victim.links&&(r=ops->inode_orphan(ops->ctx,victim.ino)))goto fail;
	}
	if(r)goto fail;
	return ns_tx_finish(ops,transaction,0);
fail:
	return ns_tx_finish(ops,transaction,r);
}

int f2fs_ns_rename_expected(const f2fs_ns_store_ops*ops,uint32_t old_parent,
	const uint8_t*old_name,size_t old_length,uint32_t expected_ino,
	uint32_t new_parent,const uint8_t*new_name,size_t new_length){
	return f2fs_ns_rename_expected_target(ops,old_parent,old_name,old_length,
		expected_ino,false,0,new_parent,new_name,new_length);
}

int f2fs_ns_rename(const f2fs_ns_store_ops*ops,uint32_t old_parent,
	const uint8_t*old_name,size_t old_length,uint32_t new_parent,
	const uint8_t*new_name,size_t new_length){
	return f2fs_ns_rename_expected(ops,old_parent,old_name,old_length,0,
		new_parent,new_name,new_length);
}

int f2fs_ns_truncate(const f2fs_ns_store_ops*ops,uint32_t ino,uint64_t size){
	f2fs_ns_inode inode;
	bool transaction=false;
	int r;
	if(!ops||!ops->inode_get||!ops->inode_write||!ops->data_truncate)return ENOTSUP;
	if((r=ns_tx_begin(ops,&transaction)))return r;
	if((r=ops->inode_get(ops->ctx,ino,&inode)))goto fail;
	if(!S_ISREG(inode.mode)&&!S_ISLNK(inode.mode)){r=EISDIR;goto fail;}
	if((r=ops->data_truncate(ops->ctx,ino,size)))goto fail;
	/* The data hook may change inline flags while clearing or growing data. */
	if((r=ops->inode_get(ops->ctx,ino,&inode)))goto fail;
	inode.size=size;
	ns_touch(&inode,false,true,true);
	if((r=ops->inode_write(ops->ctx,&inode)))goto fail;
	return ns_tx_finish(ops,transaction,0);
fail:
	return ns_tx_finish(ops,transaction,r);
}

int f2fs_ns_set_xattr(const f2fs_ns_store_ops*ops,uint32_t ino,
	uint8_t index,const uint8_t*name,size_t name_length,const void*value,
	size_t value_length,unsigned flags){
	f2fs_ns_inode inode;
	bool transaction=false;
	int r;
	if(!ops||!ops->inode_get||!ops->inode_write||!ops->xattr_set)return ENOTSUP;
	if(ns_is_encryption_xattr(index))return EPERM;
	if((r=ns_tx_begin(ops,&transaction)))return r;
	if((r=ops->inode_get(ops->ctx,ino,&inode)))goto fail;
	if((r=ops->xattr_set(ops->ctx,ino,index,name,name_length,value,value_length,flags)))goto fail;
	ns_touch(&inode,false,false,true);
	if((r=ops->inode_write(ops->ctx,&inode)))goto fail;
	return ns_tx_finish(ops,transaction,0);
fail:
	return ns_tx_finish(ops,transaction,r);
}

int f2fs_ns_remove_xattr(const f2fs_ns_store_ops*ops,uint32_t ino,
	uint8_t index,const uint8_t*name,size_t name_length){
	f2fs_ns_inode inode;
	bool transaction=false;
	int r;
	if(!ops||!ops->inode_get||!ops->inode_write||!ops->xattr_remove)return ENOTSUP;
	if(ns_is_encryption_xattr(index))return EPERM;
	if((r=ns_tx_begin(ops,&transaction)))return r;
	if((r=ops->inode_get(ops->ctx,ino,&inode)))goto fail;
	if((r=ops->xattr_remove(ops->ctx,ino,index,name,name_length)))goto fail;
	ns_touch(&inode,false,false,true);
	if((r=ops->inode_write(ops->ctx,&inode)))goto fail;
	return ns_tx_finish(ops,transaction,0);
fail:
	return ns_tx_finish(ops,transaction,r);
}

int f2fs_ns_set_acl(const f2fs_ns_store_ops*ops,uint32_t ino,bool default_acl,
	const void*value,size_t value_length,unsigned flags){
	f2fs_ns_inode inode;
	perm_acl*acl=NULL;
	bool transaction=false;
	uint8_t index=default_acl?F2FS_NS_XATTR_INDEX_POSIX_ACL_DEFAULT:
		F2FS_NS_XATTR_INDEX_POSIX_ACL_ACCESS;
	int r;
	if(!ops||!ops->inode_get||!ops->inode_write||!ops->xattr_set||
		!ops->xattr_remove)return ENOTSUP;
	if(value_length&&!value)return EINVAL;
	if((r=ns_tx_begin(ops,&transaction)))return r;
	if((r=ops->inode_get(ops->ctx,ino,&inode)))goto fail;
	if(default_acl&&!S_ISDIR(inode.mode)){r=ENOTDIR;goto fail;}
	if(value_length){
		if((r=perm_acl_parse(value,value_length,&acl)))goto fail;
		r=ops->xattr_set(ops->ctx,ino,index,NULL,0,value,value_length,flags);
		if(r)goto fail;
		if(!default_acl&&acl){
			inode.mode=(inode.mode&~(mode_t)PERM_MODE_BITS)|
				(mode_t)perm_acl_mode(acl);
		}
	}else if((r=ops->xattr_remove(ops->ctx,ino,index,NULL,0)))goto fail;
	ns_touch(&inode,false,false,true);
	if((r=ops->inode_write(ops->ctx,&inode)))goto fail;
	perm_acl_put(acl);
	return ns_tx_finish(ops,transaction,0);
fail:
	perm_acl_put(acl);
	return ns_tx_finish(ops,transaction,r);
}

int f2fs_ns_sync(const f2fs_ns_store*store){
	if(!store||!store->super)return EINVAL;
	if(store->tx)return EBUSY;
	return f2fs_writer_sync(store->super);
}
