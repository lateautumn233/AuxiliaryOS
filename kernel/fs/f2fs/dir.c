/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "f2fs"
#include"f2fs.h"

static int f2fs_entry_add(f2fs_inode*inode,uint32_t ino,const uint8_t*name,size_t length,const uint8_t*hash){
	f2fs_dirent*entry;
	if(!ino||!length||length>F2FS_NAME_MAX||length>=FILE_NAME_MAX)return EIO;
	if((length==1U&&name[0]=='.')||(length==2U&&name[0]=='.'&&name[1]=='.'))return 0;
	if(!inode->encrypted&&(memchr(name,0,length)||memchr(name,'/',length)))return EIO;
	if(optical_option(inode->super->mount_options,"clean_checkpoint")&&inode->entry_count>=64U){
		inode->truncated=true;
		return ENOSPC;
	}
	if(inode->entry_count>=F2FS_DIRECTORY_ENTRIES_MAX)return EFBIG;
	if(inode->entry_count==inode->entry_capacity){
		size_t capacity=inode->entry_capacity?inode->entry_capacity*2U:32U;
		if(optical_option(inode->super->mount_options,"clean_checkpoint"))capacity=64U;
		f2fs_dirent*entries;
		if(capacity>F2FS_DIRECTORY_ENTRIES_MAX)capacity=F2FS_DIRECTORY_ENTRIES_MAX;
		if(capacity<=inode->entry_capacity||capacity>SIZE_MAX/sizeof(*entries))return EFBIG;
		if(!(entries=realloc(inode->entries,capacity*sizeof(*entries))))return ENOMEM;
		inode->entries=entries;
		inode->entry_capacity=capacity;
	}
	entry=&inode->entries[inode->entry_count];
	entry->ino=ino;
	entry->type=hash[10];
	/* Keep ciphertext so an open directory follows key installation/removal. */
	entry->hash=optical_le32(hash);
	entry->length=length;
	memcpy(entry->name,name,length);
	entry->name[length]=0;
	inode->entry_count++;
	return 0;
}

static int f2fs_dentry_block(f2fs_inode*inode,const uint8_t*block,size_t bitmap_size,size_t reserved,size_t count){
	const uint8_t*dentries=block+bitmap_size+reserved;
	const uint8_t*names=dentries+count*F2FS_DENTRY_SIZE;
	for(size_t i=0;i<count;){
		const uint8_t*entry;
		size_t length,slots;
		uint32_t ino;
		int r;
		if(!(block[i/8U]&(1U<<(i&7U)))){
			i++;
			continue;
		}
		entry=dentries+i*F2FS_DENTRY_SIZE;
		length=optical_le16(entry+8);
		ino=optical_le32(entry+4);
		if(!length){
			i++;
			continue;
		}
		if(length>F2FS_NAME_MAX)return EIO;
		slots=(length+F2FS_SLOT_SIZE-1U)/F2FS_SLOT_SIZE;
		if(i+slots>count)return EIO;
		for(size_t j=i;j<i+slots;j++)if(!(block[j/8U]&(1U<<(j&7U))))return EIO;
		if((r=f2fs_entry_add(inode,ino,names+i*F2FS_SLOT_SIZE,length,entry)))return r;
		i+=slots;
	}
	return 0;
}

static int f2fs_inline_directory(f2fs_inode*inode){
	uint32_t addresses=F2FS_DEF_ADDRS_PER_INODE-inode->extra_bytes/4U-inode->inline_xattr;
	size_t region,count,bitmap_size,reserved,offset;
	if(!addresses)return EINVAL;
	region=(size_t)(addresses-1U)*sizeof(uint32_t);
	count=region*8U/((F2FS_DENTRY_SIZE+F2FS_SLOT_SIZE)*8U+1U);
	bitmap_size=(count+7U)/8U;
	if((F2FS_DENTRY_SIZE+F2FS_SLOT_SIZE)*count+bitmap_size>region)return EIO;
	reserved=region-((F2FS_DENTRY_SIZE+F2FS_SLOT_SIZE)*count+bitmap_size);
	offset=F2FS_INODE_ADDR_OFFSET+inode->extra_bytes+sizeof(uint32_t);
	if(offset+region>F2FS_INODE_NID_OFFSET)return EIO;
	return f2fs_dentry_block(inode,inode->raw+offset,bitmap_size,reserved,count);
}

static int f2fs_block_directory(f2fs_inode*inode){
	uint8_t*block;
	uint64_t blocks;
	int r=0;
	if(inode->size>F2FS_DIRECTORY_MAX)return EFBIG;
	blocks=(inode->size+F2FS_BLOCK_SIZE-1U)/F2FS_BLOCK_SIZE;
	if(!(block=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
	for(uint64_t i=0;i<blocks;i++){
		if((r=f2fs_plain_read(inode,i*F2FS_BLOCK_SIZE,block,F2FS_BLOCK_SIZE)))break;
		if((r=f2fs_dentry_block(inode,block,F2FS_DENTRY_BITMAP_SIZE,F2FS_DENTRY_RESERVED_SIZE,F2FS_DENTRY_PER_BLOCK)))break;
	}
	f2fs_free(block,F2FS_BLOCK_SIZE);
	return r;
}

int f2fs_directory_load(optical_node*node,f2fs_inode*inode){
	(void)node;
	int r=inode->inline_flags&F2FS_INLINE_DENTRY?f2fs_inline_directory(inode):f2fs_block_directory(inode);
	return r==ENOSPC&&inode->truncated?0:r;
}

int f2fs_next(optical_node*directory,uint64_t*cursor,optical_entry*entry){
	f2fs_inode*inode=directory?directory->private:NULL;
	if(!inode||!cursor||!entry)return EINVAL;
	if(*cursor>=inode->entry_count)return ENOENT;
	f2fs_dirent*dirent=&inode->entries[(*cursor)++];
	if(inode->encrypted){
		f2fs_inode_crypt_ref*ref=NULL;
		size_t length=0;
		int r=f2fs_inode_crypt_from_node(inode->super,NULL,inode->ino,inode->raw,&ref);
		if(r==ENOKEY){
			r=fscrypt_fname_to_nokey(dirent->name,dirent->length,dirent->hash,
				0,entry->name,sizeof(entry->name));
		}else if(!r){
			r=fscrypt_fname_decrypt(ref->info,dirent->name,dirent->length,
				entry->name,sizeof(entry->name)-1U,&length);
			f2fs_inode_crypt_put(ref);
			if(!r){
				entry->name[length]=0;
				if(memchr(entry->name,'/',length)||!strcmp(entry->name,".")||
					!strcmp(entry->name,".."))r=EUCLEAN;
			}
		}
		if(r)return r;
	}else strlcpy(entry->name,dirent->name,sizeof(entry->name));
	entry->location=dirent->ino;
	return 0;
}
