/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "f2fs"
#include"f2fs.h"
#include<kernel/core/log.h>

static file_type f2fs_file_type(uint16_t mode){
	if(S_ISDIR(mode))return FILE_FOLDER;
	if(S_ISLNK(mode))return FILE_SYMLINK;
	return FILE_NORMAL;
}

static bool f2fs_xattr_encryption(const uint8_t*data,size_t size){
	size_t offset=24U;
	if(size<offset+sizeof(uint32_t)||optical_le32(data)!=F2FS_XATTR_MAGIC)return false;
	while(offset+sizeof(uint32_t)<=size&&optical_le32(data+offset)){
		uint8_t index=data[offset],name_length=data[offset+1];
		uint16_t value_length=optical_le16(data+offset+2);
		size_t length=4U+name_length+value_length;
		if(length>size-offset)return false;
		if(index==F2FS_XATTR_INDEX_ENCRYPTION&&name_length==1U&&data[offset+4]=='c')return true;
		offset+=(length+3U)&~3U;
	}
	return false;
}

static bool f2fs_inode_encrypted(optical_super*super,const uint8_t*raw,uint16_t inline_xattr){
	uint8_t*block=NULL;
	bool encrypted=false;
	if(inline_xattr){
		size_t offset=F2FS_INODE_ADDR_OFFSET+
			(F2FS_DEF_ADDRS_PER_INODE-inline_xattr)*sizeof(uint32_t);
		size_t size=(size_t)inline_xattr*sizeof(uint32_t);
		if(offset+size<=F2FS_INODE_NID_OFFSET&&f2fs_xattr_encryption(raw+offset,size))return true;
	}
	if(!optical_le32(raw+76))return false;
	if(!(block=malloc(F2FS_BLOCK_SIZE)))return false;
	if(!f2fs_node_read(super,optical_le32(raw+76),block))
		encrypted=f2fs_xattr_encryption(block,F2FS_BLOCK_SIZE);
	f2fs_free(block,F2FS_BLOCK_SIZE);
	return encrypted;
}

static int f2fs_strict_xattr_check(const uint8_t*p,size_t size){
	size_t at=24U;
	if(size<28U)return EINVAL;
	if(!optical_le32(p)){
		for(size_t i=0;i<size;i++)if(p[i])return EINVAL;
		return 0;
	}
	if(optical_le32(p)!=F2FS_XATTR_MAGIC)return EINVAL;
	while(at+4U<=size){
		if(!optical_le32(p+at))return 0;
		size_t length=4U+p[at+1]+optical_le16(p+at+2);
		if(length>size-at)return EINVAL;
		if(p[at]==F2FS_XATTR_INDEX_ENCRYPTION&&p[at+1]==1U&&p[at+4]=='c')return ENOKEY;
		at+=(length+3U)&~3U;
	}
	return EINVAL;
}

static int f2fs_strict_root(optical_super*super,const uint8_t*raw,uint32_t nid,uint32_t xattr){
	size_t offset=F2FS_INODE_ADDR_OFFSET+(F2FS_DEF_ADDRS_PER_INODE-xattr)*4U;
	size_t size=(size_t)xattr*4U;
	uint32_t xnid=optical_le32(raw+76);
	int r=0;
	if(!optical_option(super->mount_options,"clean_checkpoint"))return 0;
	if(nid!=f2fs_volume_of(super)->root_ino||!S_ISDIR(optical_le16(raw)))return EPERM;
	if(raw[2]&4U)return ENOKEY;
	if(xattr){
		if(offset>F2FS_INODE_NID_OFFSET||size>F2FS_INODE_NID_OFFSET-offset)return EINVAL;
		if((r=f2fs_strict_xattr_check(raw+offset,size)))return r;
	}
	if(xnid){
		uint8_t*block=malloc(F2FS_BLOCK_SIZE);
		if(!block)return ENOMEM;
		if(f2fs_node_read(super,xnid,block))r=ENOTSUP;
		else if(optical_le32(block+F2FS_NODE_FOOTER_OFFSET+4U)!=nid)r=EIO;
		else r=f2fs_strict_xattr_check(block,F2FS_NODE_FOOTER_OFFSET);
		f2fs_free(block,F2FS_BLOCK_SIZE);
	}
	return r;
}

static int f2fs_inode_checksum(optical_super*super,const uint8_t*raw){
	f2fs_volume*volume=f2fs_volume_of(super);
	uint32_t checksum,seed,dummy=0;
	seed=f2fs_crc32(0xffffffffU,volume->uuid,sizeof(volume->uuid));
	checksum=f2fs_crc32(seed,raw+F2FS_NODE_FOOTER_OFFSET+4U,sizeof(uint32_t));
	checksum=f2fs_crc32(checksum,raw+68,sizeof(uint32_t));
	checksum=f2fs_crc32(checksum,raw,368U);
	checksum=f2fs_crc32(checksum,&dummy,sizeof(dummy));
	checksum=f2fs_crc32(checksum,raw+372U,F2FS_BLOCK_SIZE-372U);
	return checksum==optical_le32(raw+368)?0:EIO;
}

static int f2fs_inode_parse(optical_super*super,uint32_t nid,const uint8_t*raw,f2fs_inode*inode){
	f2fs_volume*volume=f2fs_volume_of(super);
	uint32_t extra_words=0,xattr=0,direct;
	uint16_t extra_bytes=0;
	uint8_t inline_flags=raw[3];
	bool compressed=false;
	inode->super=super;
	inode->ino=nid;
	inode->raw=(uint8_t*)raw;
	inode->mode=optical_le16(raw);
	inode->flags=optical_le32(raw+80);
	inode->size=optical_le64(raw+16);
	inode->inline_flags=inline_flags;
	if(optical_le32(raw+F2FS_NODE_FOOTER_OFFSET+4U)!=nid)return EIO;
	if(inode->flags&F2FS_COMPR_FL)compressed=true;
	if(compressed&&!(inline_flags&F2FS_EXTRA_ATTR))return EINVAL;
	if(inline_flags&F2FS_EXTRA_ATTR){
		if(!(volume->feature&F2FS_FEATURE_EXTRA_ATTR))return EINVAL;
		extra_bytes=optical_le16(raw+F2FS_INODE_ADDR_OFFSET);
		if(extra_bytes<4U||extra_bytes>36U||(extra_bytes&3U))return EINVAL;
		extra_words=extra_bytes/4U;
		if(compressed){
			if(!(volume->feature&F2FS_FEATURE_COMPRESSION)||extra_bytes<36U)return EINVAL;
			inode->compress_algorithm=raw[392];
			inode->log_cluster_size=raw[393];
			inode->compress_flag=optical_le16(raw+394);
			if(!inode->log_cluster_size||inode->log_cluster_size>4U)return ENOTSUP;
		}
		if((volume->feature&F2FS_FEATURE_INODE_CHKSUM)&&extra_bytes>=12U)
			if(f2fs_inode_checksum(super,raw))return EIO;
	}
	if(volume->feature&F2FS_FEATURE_FLEXIBLE_INLINE_XATTR){
		if(extra_words)xattr=optical_le16(raw+362);
	}else if(inline_flags&(F2FS_INLINE_XATTR|F2FS_INLINE_DENTRY))xattr=F2FS_DEFAULT_INLINE_XATTR_ADDRS;
	if(extra_words+xattr>=F2FS_DEF_ADDRS_PER_INODE)return EINVAL;
	int r=f2fs_strict_root(super,raw,nid,xattr);
	if(r)return r;
	inode->encrypted=(raw[2]&0x04U)||f2fs_inode_encrypted(super,raw,xattr);
	direct=F2FS_DEF_ADDRS_PER_INODE-extra_words-xattr;
	if(compressed)direct&=~(1U<<inode->log_cluster_size)-1U;
	inode->extra_bytes=extra_bytes;
	inode->inline_xattr=xattr;
	inode->direct_addrs=direct;
	inode->compressed=compressed;
	if(inode->size>(uint64_t)UINT32_MAX*F2FS_BLOCK_SIZE)return EFBIG;
	uint64_t blocks=optical_le64(raw+24);
	if(!blocks||blocks-1U>UINT64_MAX/F2FS_BLOCK_SIZE)return EIO;
	inode->allocated=(blocks-1U)*F2FS_BLOCK_SIZE;
	return 0;
}

static int f2fs_inline_copy(optical_node*node,f2fs_inode*inode){
	uint32_t addresses=F2FS_DEF_ADDRS_PER_INODE-inode->extra_bytes/4U-inode->inline_xattr;
	size_t maximum,offset;
	if(!addresses)return EINVAL;
	maximum=(size_t)(addresses-1U)*sizeof(uint32_t);
	if(inode->size>maximum)return EFBIG;
	offset=F2FS_INODE_ADDR_OFFSET+inode->extra_bytes+sizeof(uint32_t);
	if(!(node->inline_data=malloc(inode->size?inode->size:1U)))return ENOMEM;
	if(inode->size)memcpy(node->inline_data,inode->raw+offset,inode->size);
	node->inline_size=inode->size;
	return 0;
}

static void f2fs_release(optical_node*node){
	f2fs_inode*inode=node?node->private:NULL;
	size_t inline_size,link_size;
	if(!inode)return;
	inline_size=node->inline_data?(node->inline_size?:1U):0;
	link_size=node->link?inode->size+1U:0;
	f2fs_wipe(node->inline_data,inline_size);
	f2fs_wipe(node->link,link_size);
	f2fs_free(inode->entries,inode->entry_capacity*sizeof(*inode->entries));
	f2fs_free(inode->raw,F2FS_BLOCK_SIZE);
	f2fs_free(inode,sizeof(*inode));
	node->private=NULL;
}

static int f2fs_symlink_load(optical_node*node){
	f2fs_inode*inode=node->private;
	int r;
	if(inode->encrypted||!inode->size||inode->size>F2FS_SYMLINK_MAX)return 0;
	if(!(node->link=malloc(inode->size+1U)))return ENOMEM;
	if((r=f2fs_read(node,0,node->link,inode->size))){
		f2fs_free(node->link,inode->size+1U);
		node->link=NULL;
		return r;
	}
	node->link[inode->size]=0;
	return 0;
}

int f2fs_load(optical_super*super,uint64_t nid,optical_node**output){
	uint8_t*raw=NULL;
	f2fs_inode*inode;
	optical_node*node;
	int r;
	if(!output||nid>UINT32_MAX)return EINVAL;
	*output=NULL;
	if(!(raw=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
	if((r=f2fs_node_read(super,nid,raw)))goto fail;
	if(!(inode=zalloc(sizeof(*inode)))){
		r=ENOMEM;
		goto fail;
	}
	if((r=f2fs_inode_parse(super,nid,raw,inode)))goto inode_fail;
	if(!(node=optical_node_new(super,nid))){
		r=ENOMEM;
		goto inode_fail;
	}
	node->private=inode;
	node->release=f2fs_release;
	node->type=f2fs_file_type(inode->mode);
	if(f2fs_volume_of(super)->write_claim)node->ino=nid;
	if(f2fs_volume_of(super)->write_claim||optical_option(super->mount_options,"disk_owners")){
		node->uid=optical_le32(raw+4);
		node->gid=optical_le32(raw+8);
		node->owner_valid=true;
	}
	node->mode=(inode->mode&07777)|(inode->mode&S_IFMT);
	node->size=inode->size;
	node->allocated=inode->allocated;
	node->times.access=(int64_t)optical_le64(raw+32);
	node->times.access_nsec=optical_le32(raw+56);
	node->times.modify=(int64_t)optical_le64(raw+48);
	node->times.modify_nsec=optical_le32(raw+64);
	node->times.change=(int64_t)optical_le64(raw+40);
	node->times.change_nsec=optical_le32(raw+60);
	if(optical_option(super->mount_options,"clean_checkpoint")&&
		(nid!=f2fs_volume_of(super)->root_ino||node->type!=FILE_FOLDER||inode->encrypted||inode->compressed)){
		r=inode->encrypted?ENOKEY:EPERM;
		goto node_fail;
	}
	if((f2fs_volume_of(super)->feature&F2FS_FEATURE_INODE_CRTIME)&&inode->extra_bytes>=20U)
		node->birth=(int64_t)optical_le64(raw+372);
	if(node->type==FILE_FOLDER){
		if((r=f2fs_directory_load(node,inode)))goto node_fail;
	}else if(node->type==FILE_SYMLINK||node->type==FILE_NORMAL){
		node->read=f2fs_read;
		if(!inode->encrypted&&!inode->compressed&&(inode->inline_flags&F2FS_INLINE_DATA)){
			if((r=f2fs_inline_copy(node,inode)))goto node_fail;
			if(node->type==FILE_SYMLINK){
				if(inode->size>F2FS_SYMLINK_MAX){r=EFBIG;goto node_fail;}
				if(!(node->link=malloc(inode->size+1U))){r=ENOMEM;goto node_fail;}
				memcpy(node->link,node->inline_data,inode->size);
				node->link[inode->size]=0;
			}
		}else if(node->type==FILE_SYMLINK&&(r=f2fs_symlink_load(node)))goto node_fail;
	}
	*output=node;
	return 0;
node_fail:
	optical_node_put(node);
	return r;
inode_fail:
	f2fs_free(inode,sizeof(*inode));
fail:
	f2fs_free(raw,F2FS_BLOCK_SIZE);
	return r;
}

int f2fs_load_root(optical_super*super){
	optical_node*root=NULL;
	int r;
	if((r=f2fs_load(super,f2fs_volume_of(super)->root_ino,&root)))return r;
	if(root->type!=FILE_FOLDER){
		optical_node_put(root);
		return EIO;
	}
	super->root=root;
	return 0;
}

static uint32_t f2fs_nid_at(f2fs_inode*inode,unsigned index){
	if(index>=5U)return 0;
	return optical_le32(inode->raw+F2FS_INODE_NID_OFFSET+index*sizeof(uint32_t));
}

static int f2fs_node_value(f2fs_inode*inode,uint32_t nid,unsigned index,bool indirect,uint32_t*value){
	uint8_t*block;
	uint32_t maximum=indirect?F2FS_ADDRS_PER_BLOCK:F2FS_ADDRS_PER_BLOCK;
	int r;
	if(!nid||index>=maximum){
		*value=0;
		return 0;
	}
	if(!(block=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
	if((r=f2fs_node_read(inode->super,nid,block))){
		f2fs_free(block,F2FS_BLOCK_SIZE);
		return r;
	}
	if(optical_le32(block+F2FS_NODE_FOOTER_OFFSET+4U)!=inode->ino){
		f2fs_free(block,F2FS_BLOCK_SIZE);
		return EIO;
	}
	*value=optical_le32(block+index*sizeof(uint32_t));
	f2fs_free(block,F2FS_BLOCK_SIZE);
	return 0;
}

int f2fs_map_block(f2fs_inode*inode,uint32_t logical,uint32_t*block){
	uint32_t direct,value,nid,index;
	uint64_t position=logical;
	const uint32_t dnodes=F2FS_ADDRS_PER_BLOCK,nids=F2FS_ADDRS_PER_BLOCK;
	int r;
	if(!inode||!block)return EINVAL;
	direct=inode->direct_addrs;
	if(position<direct){
		*block=optical_le32(inode->raw+F2FS_INODE_ADDR_OFFSET+inode->extra_bytes+position*sizeof(uint32_t));
		return 0;
	}
	position-=direct;
	if(position<dnodes){
		nid=f2fs_nid_at(inode,0);
		return f2fs_node_value(inode,nid,position,false,block);
	}
	position-=dnodes;
	if(position<dnodes){
		nid=f2fs_nid_at(inode,1);
		return f2fs_node_value(inode,nid,position,false,block);
	}
	position-=dnodes;
	if(position<(uint64_t)dnodes*nids){
		nid=f2fs_nid_at(inode,2);
		if((r=f2fs_node_value(inode,nid,position/dnodes,true,&value)))return r;
		return f2fs_node_value(inode,value,position%dnodes,false,block);
	}
	position-=(uint64_t)dnodes*nids;
	if(position<(uint64_t)dnodes*nids){
		nid=f2fs_nid_at(inode,3);
		if((r=f2fs_node_value(inode,nid,position/dnodes,true,&value)))return r;
		return f2fs_node_value(inode,value,position%dnodes,false,block);
	}
	position-=(uint64_t)dnodes*nids;
	if(position<(uint64_t)dnodes*nids*nids){
		nid=f2fs_nid_at(inode,4);
		index=position/((uint64_t)dnodes*nids);
		if((r=f2fs_node_value(inode,nid,index,true,&value)))return r;
		index=(position/dnodes)%nids;
		if((r=f2fs_node_value(inode,value,index,true,&value)))return r;
		return f2fs_node_value(inode,value,position%dnodes,false,block);
	}
	return EFBIG;
}

typedef struct block_walk{
	f2fs_inode*inode;
	uint64_t logical,end;
	int(*fn)(void*arg,uint64_t logical,uint32_t block);
	void*arg;
	uint32_t segment;           /* of sit, UINT32_MAX: none yet */
	f2fs_sit_entry sit;
}block_walk;

static int walk_address(block_walk*w,uint32_t block){
	f2fs_volume*volume=f2fs_volume_of(w->inode->super);
	int r;
	if(block){
		uint32_t segment,offset;
		if(block==F2FS_NEW_ADDR||block==F2FS_COMPRESS_ADDR||block<volume->main_blkaddr||
			block>=volume->block_count)return EIO;
		segment=(block-volume->main_blkaddr)/F2FS_BLOCKS_PER_SEG;
		offset=(block-volume->main_blkaddr)%F2FS_BLOCKS_PER_SEG;
		if(segment>=volume->segment_count_main)return EIO;
		if(segment!=w->segment){
			if((r=f2fs_sit_lookup(w->inode->super,segment,&w->sit)))return r;
			w->segment=segment;
		}
		if(!f2fs_test_bit(offset,w->sit.valid))return EIO;
	}
	return w->fn(w->arg,w->logical++,block);
}

/* levels 0: a direct node of addresses; 1: an indirect node of direct nodes; 2: double indirect. */
static int walk_node(block_walk*w,uint32_t nid,unsigned levels){
	uint8_t*block=NULL;
	int r=0;
	if(w->logical>=w->end)return 0;
	if(nid){
		if(!(block=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
		if((r=f2fs_node_read(w->inode->super,nid,block)))goto out;
		if(optical_le32(block+F2FS_NODE_FOOTER_OFFSET+4U)!=w->inode->ino){r=EIO;goto out;}
	}
	for(unsigned i=0;!r&&i<F2FS_ADDRS_PER_BLOCK&&w->logical<w->end;i++){
		uint32_t value=block?optical_le32(block+i*sizeof(uint32_t)):0;
		r=levels?walk_node(w,value,levels-1):walk_address(w,value);
	}
out:
	if(block)f2fs_free(block,F2FS_BLOCK_SIZE);
	return r;
}

int f2fs_for_each_block(f2fs_inode*inode,int(*fn)(void*arg,uint64_t logical,uint32_t block),void*arg){
	static const unsigned levels[5]={0,0,1,1,2};
	block_walk w={.inode=inode,.fn=fn,.arg=arg,.segment=UINT32_MAX};
	int r=0;
	if(!inode||!fn)return EINVAL;
	if(inode->encrypted||inode->compressed||(inode->inline_flags&F2FS_INLINE_DATA))return ENOTSUP;
	w.end=(inode->size+F2FS_BLOCK_SIZE-1U)/F2FS_BLOCK_SIZE;
	for(uint32_t i=0;!r&&i<inode->direct_addrs&&w.logical<w.end;i++)
		r=walk_address(&w,optical_le32(inode->raw+F2FS_INODE_ADDR_OFFSET+inode->extra_bytes+i*sizeof(uint32_t)));
	for(unsigned i=0;!r&&i<5U;i++)r=walk_node(&w,f2fs_nid_at(inode,i),levels[i]);
	if(!r&&w.logical<w.end)r=EFBIG;
	return r;
}

int f2fs_plain_read(f2fs_inode*inode,uint64_t offset,void*data,size_t length){
	uint8_t*bytes=data;
	while(length){
		uint64_t logical=offset/F2FS_BLOCK_SIZE;
		size_t inside=(size_t)(offset%F2FS_BLOCK_SIZE),part=MIN(length,F2FS_BLOCK_SIZE-inside);
		uint32_t block;
		int r;
		if(logical>UINT32_MAX)return EFBIG;
		if((r=f2fs_map_block(inode,logical,&block)))return r;
		if(!block)memzero(bytes,part);
		else{
			if(block==F2FS_NEW_ADDR||block==F2FS_COMPRESS_ADDR)return EIO;
			if((r=f2fs_valid_block(inode->super,block)))return r;
			if((r=optical_read(inode->super,(uint64_t)block*F2FS_BLOCK_SIZE+inside,bytes,part)))return r;
		}
		bytes+=part;
		offset+=part;
		length-=part;
	}
	return 0;
}

int f2fs_read(optical_node*node,uint64_t offset,void*data,size_t length){
	f2fs_inode*inode=node?node->private:NULL;
	if(!inode)return EINVAL;
	if(inode->encrypted)return ENOKEY;
	if(inode->compressed)return f2fs_compressed_read(node,offset,data,length);
	return f2fs_plain_read(inode,offset,data,length);
}
