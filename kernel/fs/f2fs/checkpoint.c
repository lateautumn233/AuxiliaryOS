/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "f2fs"
#include"f2fs.h"
#include<kernel/core/log.h>
#include<stdc/crc.h>

uint32_t f2fs_crc32(uint32_t seed,const void*data,size_t length){
	return crc32_update(seed^0xffffffffU,data,length)^0xffffffffU;
}

static int f2fs_checkpoint_crc(const uint8_t*block){
	uint32_t offset=optical_le32(block+164),crc;
	if(offset<F2FS_CP_MIN_CHECKSUM||offset>F2FS_CP_CHECKSUM)return EINVAL;
	crc=f2fs_crc32(F2FS_MAGIC,block,offset);
	if(offset<F2FS_CP_CHECKSUM){
		offset+=sizeof(uint32_t);
		crc=f2fs_crc32(crc,block+offset,F2FS_BLOCK_SIZE-offset);
	}
	return optical_le32(block+optical_le32(block+164))==crc?0:EINVAL;
}

int f2fs_verify_checkpoint_copy(gendisk*disk,uint32_t start,uint32_t payload,
	uint64_t block_count,uint64_t*version
){
	uint8_t*first=NULL,*last=NULL,*scratch=NULL;
	uint32_t total,start_sum;
	uint64_t last_address;
	int r;
	if(!disk||!version)return EINVAL;
	if(!(first=malloc(F2FS_BLOCK_SIZE))||!(last=malloc(F2FS_BLOCK_SIZE))){
		r=ENOMEM;
		goto out;
	}
	if((r=blk_read(disk,(sector_t)start*F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE,first,F2FS_BLOCK_SIZE)))goto out;
	if((r=f2fs_checkpoint_crc(first))){r=EBADMSG;goto out;}
	total=optical_le32(first+136);
	start_sum=optical_le32(first+140);
	if(total<=2U||total>F2FS_BLOCKS_PER_SEG||payload>=total-2U||
		start_sum<payload+1U||start_sum>=total-1U||(optical_le32(first+132)&0x8U)){
		r=EBADMSG;
		goto out;
	}
	last_address=(uint64_t)start+total-1U;
	if(last_address>=block_count){r=EBADMSG;goto out;}
	if((r=blk_read(disk,(sector_t)last_address*F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE,last,F2FS_BLOCK_SIZE)))goto out;
	if(f2fs_checkpoint_crc(last)||optical_le64(last)!=optical_le64(first)||
		memcmp(first,last,F2FS_BLOCK_SIZE)){r=EBADMSG;goto out;}
	if(payload){
		if(!(scratch=malloc(F2FS_BLOCK_SIZE))){r=ENOMEM;goto out;}
		for(uint32_t index=1;index<=payload;index++)
			if((r=blk_read(disk,((sector_t)start+index)*F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE,
				scratch,F2FS_BLOCK_SIZE)))goto out;
	}
	*version=optical_le64(first);
out:
	f2fs_free(first,F2FS_BLOCK_SIZE);
	f2fs_free(last,F2FS_BLOCK_SIZE);
	f2fs_free(scratch,F2FS_BLOCK_SIZE);
	return r;
}

static int f2fs_checkpoint_copy(optical_super*super,uint32_t start,uint8_t**output,uint64_t*version){
	f2fs_volume*volume=f2fs_volume_of(super);
	uint8_t*first=NULL,*last=NULL,*copy=NULL;
	uint32_t total,payload=volume->cp_payload,start_sum;
	uint64_t last_address;
	int r;
	*output=NULL;
	if(!(first=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
	if((r=optical_read(super,(uint64_t)start*F2FS_BLOCK_SIZE,first,F2FS_BLOCK_SIZE)))goto out;
	if((r=f2fs_checkpoint_crc(first)))goto out;
	total=optical_le32(first+136);
	start_sum=optical_le32(first+140);
	if(total<=2U||total>F2FS_BLOCKS_PER_SEG||payload>=total-2U||
		start_sum<payload+1U||start_sum>=total-1U){
		r=EINVAL;
		goto out;
	}
	last_address=(uint64_t)start+total-1U;
	if(last_address>=volume->block_count){
		r=EINVAL;
		goto out;
	}
	if(!(last=malloc(F2FS_BLOCK_SIZE))){
		r=ENOMEM;
		goto out;
	}
	if((r=optical_read(super,last_address*F2FS_BLOCK_SIZE,last,F2FS_BLOCK_SIZE)))goto out;
	if((r=f2fs_checkpoint_crc(last))||optical_le64(last)!=optical_le64(first)){
		r=EINVAL;
		goto out;
	}
	if((volume->shrink_recovery||optical_option(super->mount_options,"clean_checkpoint"))&&
		memcmp(first,last,F2FS_BLOCK_SIZE)){
		r=EINVAL;
		goto out;
	}
	if(payload>UINT32_MAX/2U-1U){
		r=EOVERFLOW;
		goto out;
	}
	if(!(copy=malloc((size_t)(payload+1U)*F2FS_BLOCK_SIZE))){
		r=ENOMEM;
		goto out;
	}
	memcpy(copy,first,F2FS_BLOCK_SIZE);
	for(uint32_t i=1;i<=payload;i++)
		if((r=optical_read(super,((uint64_t)start+i)*F2FS_BLOCK_SIZE,copy+(size_t)i*F2FS_BLOCK_SIZE,F2FS_BLOCK_SIZE)))goto out;
	*version=optical_le64(first);
	*output=copy;
	copy=NULL;
out:
	f2fs_free(first,F2FS_BLOCK_SIZE);
	f2fs_free(last,F2FS_BLOCK_SIZE);
	f2fs_free(copy,(size_t)(payload+1U)*F2FS_BLOCK_SIZE);
	return r;
}

static int f2fs_journal_nat(f2fs_volume*volume,const uint8_t*data,size_t size){
	uint16_t count;
	size_t maximum;
	if(size<2U)return EINVAL;
	count=optical_le16(data);
	maximum=(size-2U)/F2FS_NAT_JOURNAL_ENTRY_SIZE;
	if(count>maximum||count>volume->max_nid)return EINVAL;
	f2fs_free(volume->nat_journal,volume->nat_journal_count*sizeof(*volume->nat_journal));
	volume->nat_journal=NULL;
	volume->nat_journal_count=0;
	if(!count)return 0;
	if(!(volume->nat_journal=calloc(count,sizeof(*volume->nat_journal))))return ENOMEM;
	for(uint16_t i=0;i<count;i++){
		const uint8_t*entry=data+2U+(size_t)i*F2FS_NAT_JOURNAL_ENTRY_SIZE;
		f2fs_nat_journal*journal=&volume->nat_journal[i];
		journal->nid=optical_le32(entry);
		if(journal->nid>=volume->max_nid)goto fail;
		journal->entry.version=entry[4];
		journal->entry.ino=optical_le32(entry+5);
		journal->entry.block=optical_le32(entry+9);
	}
	volume->nat_journal_count=count;
	return 0;
fail:
	f2fs_free(volume->nat_journal,count*sizeof(*volume->nat_journal));
	volume->nat_journal=NULL;
	return EINVAL;
}

static int f2fs_sit_check(const f2fs_sit_entry*entry){
	unsigned valid=0,vblocks=entry->vblocks&F2FS_SIT_VBLOCKS_MASK;
	if(vblocks>F2FS_BLOCKS_PER_SEG)return EIO;
	for(size_t i=0;i<sizeof(entry->valid);i++)valid+=__builtin_popcount(entry->valid[i]);
	return valid==vblocks?0:EIO;
}

static int f2fs_journal_sit(f2fs_volume*volume,const uint8_t*data,size_t size){
	uint16_t count;
	size_t maximum;
	if(size<2U)return EINVAL;
	count=optical_le16(data);
	maximum=(size-2U)/F2FS_SIT_JOURNAL_ENTRY_SIZE;
	if(count>maximum)return EINVAL;
	f2fs_free(volume->sit_journal,volume->sit_journal_count*sizeof(*volume->sit_journal));
	volume->sit_journal=NULL;
	volume->sit_journal_count=0;
	if(!count)return 0;
	if(!(volume->sit_journal=calloc(count,sizeof(*volume->sit_journal))))return ENOMEM;
	for(uint16_t i=0;i<count;i++){
		const uint8_t*entry=data+2U+(size_t)i*F2FS_SIT_JOURNAL_ENTRY_SIZE;
		f2fs_sit_journal*journal=&volume->sit_journal[i];
		journal->segno=optical_le32(entry);
		if(journal->segno>=volume->segment_count_main)goto fail;
		journal->entry.vblocks=optical_le16(entry+4);
		memcpy(journal->entry.valid,entry+6,sizeof(journal->entry.valid));
		journal->entry.mtime=optical_le64(entry+70);
		if(f2fs_sit_check(&journal->entry))goto fail;
	}
	volume->sit_journal_count=count;
	return 0;
fail:
	f2fs_free(volume->sit_journal,count*sizeof(*volume->sit_journal));
	volume->sit_journal=NULL;
	return EINVAL;
}

static int f2fs_load_journals(optical_super*super){
	f2fs_volume*volume=f2fs_volume_of(super);
	uint8_t*block=NULL;
	int r=0;
	if(!(block=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
	if(volume->cp_flags&F2FS_CP_COMPACT_SUM){
		uint32_t address=volume->cp_start+volume->cp_pack_start;
		if((r=optical_read(super,(uint64_t)address*F2FS_BLOCK_SIZE,block,F2FS_BLOCK_SIZE)))goto out;
		if((r=f2fs_journal_nat(volume,block,F2FS_SUM_JOURNAL_SIZE)))goto out;
		r=f2fs_journal_sit(volume,block+F2FS_SUM_JOURNAL_SIZE,F2FS_SUM_JOURNAL_SIZE);
	}else{
		uint32_t base=(volume->cp_flags&(F2FS_CP_UMOUNT|F2FS_CP_FASTBOOT))?6U:3U;
		uint32_t hot=volume->cp_start+volume->cp_pack_total-base-1U;
		uint32_t cold=hot+2U;
		if(volume->cp_pack_total<base+1U||
			hot<volume->cp_start+volume->cp_pack_start||
			cold>=volume->cp_start+volume->cp_pack_total-1U){
			r=EINVAL;
			goto out;
		}
		if((r=optical_read(super,(uint64_t)hot*F2FS_BLOCK_SIZE,block,F2FS_BLOCK_SIZE)))goto out;
		if((r=f2fs_journal_nat(volume,block+F2FS_ENTRIES_IN_SUM*F2FS_SUMMARY_SIZE,F2FS_SUM_JOURNAL_SIZE)))goto out;
		if((r=optical_read(super,(uint64_t)cold*F2FS_BLOCK_SIZE,block,F2FS_BLOCK_SIZE)))goto out;
		r=f2fs_journal_sit(volume,block+F2FS_ENTRIES_IN_SUM*F2FS_SUMMARY_SIZE,F2FS_SUM_JOURNAL_SIZE);
	}
out:
	f2fs_free(block,F2FS_BLOCK_SIZE);
	return r;
}

int f2fs_load_checkpoint(optical_super*super){
	f2fs_volume*volume=f2fs_volume_of(super);
	uint8_t*cp1=NULL,*cp2=NULL,*chosen;
	uint64_t v1=0,v2=0;
	uint32_t sit_size,nat_size,needed_sit,needed_nat;
	uint8_t*tmp;
	size_t cp_size,remain;
	int r1,r2,r=0;
	r1=f2fs_checkpoint_copy(super,volume->cp_blkaddr,&cp1,&v1);
	if(r1&&optical_option(super->mount_options,"clean_checkpoint"))return r1;
	r2=f2fs_checkpoint_copy(super,volume->cp_blkaddr+F2FS_BLOCKS_PER_SEG,&cp2,&v2);
	if(volume->shrink_recovery&&((r1&&r1!=EINVAL)||(r2&&r2!=EINVAL))){
		cp_size=(size_t)(volume->cp_payload+1U)*F2FS_BLOCK_SIZE;
		f2fs_free(cp1,cp_size);
		f2fs_free(cp2,cp_size);
		return r1&&r1!=EINVAL?r1:r2;
	}
	if(!r1&&!r2)chosen=(int64_t)(v2-v1)>0?cp2:cp1;
	else if(!r1)chosen=cp1;
	else if(!r2)chosen=cp2;
	else return r1;
	cp_size=(size_t)(volume->cp_payload+1U)*F2FS_BLOCK_SIZE;
	if(optical_option(super->mount_options,"clean_checkpoint")){
		uint32_t flags1=cp1?optical_le32(cp1+132):0U,flags2=cp2?optical_le32(cp2+132):0U;
		/* allow_mounted: a read-only look at a volume another OS has mounted,
		 * whose checkpoint lacks UMOUNT and may list orphans. */
		bool allow_mounted=optical_option(super->mount_options,"allow_mounted");
		uint32_t supported=F2FS_CP_SUPPORTED_FLAGS|(allow_mounted?F2FS_CP_ORPHAN_PRESENT:0U);
		uint32_t need=allow_mounted?0U:F2FS_CP_UMOUNT;
		if(r1||r2||(flags1&~F2FS_CP_KNOWN_FLAGS)||(flags2&~F2FS_CP_KNOWN_FLAGS)||
			(flags1&need)!=need||(flags2&need)!=need||
			(flags1&F2FS_CP_KNOWN_FLAGS&~supported)||
			(flags2&F2FS_CP_KNOWN_FLAGS&~supported)){
			log_error("metadata f2fs reject field=ckpt_flags value=%#x,%#x allow_mounted=%u",flags1,flags2,allow_mounted);
			f2fs_free(cp1,cp_size);f2fs_free(cp2,cp_size);
			return ((flags1|flags2)&~F2FS_CP_KNOWN_FLAGS)?ENOTSUP:EUCLEAN;
		}
	}
	if(chosen==cp1)f2fs_free(cp2,cp_size);
	else f2fs_free(cp1,cp_size);
	volume->cp=chosen;
	volume->cp_size=cp_size;
	volume->cp_start=chosen==cp2?volume->cp_blkaddr+F2FS_BLOCKS_PER_SEG:volume->cp_blkaddr;
	volume->cp_flags=optical_le32(chosen+132);
	volume->cp_version=optical_le64(chosen);
	volume->cp_pack_total=optical_le32(chosen+136);
	volume->cp_pack_start=optical_le32(chosen+140);
	volume->user_block_count=optical_le64(chosen+8);
	volume->valid_block_count=optical_le64(chosen+16);
	volume->free_segment_count=optical_le32(chosen+28);
	volume->valid_node_count=optical_le32(chosen+144);
	volume->valid_inode_count=optical_le32(chosen+148);
	sit_size=optical_le32(chosen+156);
	nat_size=optical_le32(chosen+160);
	needed_sit=volume->sit_blocks/8U;
	needed_nat=volume->nat_blocks/8U;
	if(!volume->user_block_count||
		volume->user_block_count>=(uint64_t)volume->segment_count_main*F2FS_BLOCKS_PER_SEG||
		volume->valid_block_count>volume->user_block_count||
		volume->free_segment_count>volume->segment_count_main||
		volume->valid_node_count>volume->max_nid||
		volume->valid_inode_count>volume->valid_node_count||
		!sit_size||!nat_size||sit_size!=needed_sit||nat_size!=needed_nat||
		(uint64_t)sit_size*8U<((uint64_t)volume->segment_count_main+F2FS_SIT_ENTRY_PER_BLOCK-1U)/F2FS_SIT_ENTRY_PER_BLOCK){
		log_error("metadata f2fs reject field=checkpoint_counters value=%"FMT_U64",%"FMT_U64",%u,%u,%u,%u",
			volume->user_block_count,volume->valid_block_count,volume->free_segment_count,
			volume->valid_node_count,volume->valid_inode_count,sit_size);
		r=EUCLEAN;
		goto fail;
	}
	tmp=chosen+F2FS_CP_MIN_CHECKSUM;
	remain=volume->cp_size-F2FS_CP_MIN_CHECKSUM;
	if(volume->cp_flags&F2FS_CP_LARGE_NAT_BITMAP){
		if(optical_le32(chosen+164)!=F2FS_CP_MIN_CHECKSUM||remain<4ULL+sit_size+nat_size)goto invalid;
		volume->nat_bitmap=tmp+4U;
		volume->sit_bitmap=tmp+4U+nat_size;
	}else if(volume->cp_payload){
		if(F2FS_CP_CHECKSUM-F2FS_CP_MIN_CHECKSUM<nat_size||
			volume->cp_size-F2FS_BLOCK_SIZE<sit_size)goto invalid;
		volume->nat_bitmap=tmp;
		volume->sit_bitmap=chosen+F2FS_BLOCK_SIZE;
	}else{
		if(F2FS_CP_CHECKSUM-F2FS_CP_MIN_CHECKSUM<(uint64_t)sit_size+nat_size)goto invalid;
		volume->sit_bitmap=tmp;
		volume->nat_bitmap=tmp+sit_size;
	}
	volume->sit_bitmap_size=sit_size;
	volume->nat_bitmap_size=nat_size;
	if((r=f2fs_load_journals(super)))goto fail;
	return 0;
invalid:
	r=EINVAL;
fail:
	f2fs_free(volume->cp,volume->cp_size);
	volume->cp=NULL;
	return r;
}

int f2fs_nat_lookup(optical_super*super,uint32_t nid,f2fs_nat_entry*entry){
	f2fs_volume*volume=f2fs_volume_of(super);
	uint8_t*block;
	uint32_t block_offset;
	uint64_t address;
	size_t offset;
	int r;
	if(!entry||nid>=volume->max_nid)return EINVAL;
	for(size_t i=0;i<volume->nat_journal_count;i++)if(volume->nat_journal[i].nid==nid){
		*entry=volume->nat_journal[i].entry;
		return 0;
	}
	block_offset=nid/F2FS_NAT_ENTRY_PER_BLOCK;
	if(block_offset>=volume->nat_blocks)return EIO;
	address=(uint64_t)volume->nat_blkaddr+(block_offset<<1)-(block_offset&(F2FS_BLOCKS_PER_SEG-1U));
	if(f2fs_test_bit(block_offset,volume->nat_bitmap))address+=F2FS_BLOCKS_PER_SEG;
	if(address<volume->nat_blkaddr||address>=volume->nat_blkaddr+(uint64_t)volume->segment_count_nat*F2FS_BLOCKS_PER_SEG)return EIO;
	if(!(block=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
	if((r=optical_read(super,address*F2FS_BLOCK_SIZE,block,F2FS_BLOCK_SIZE))){
		f2fs_free(block,F2FS_BLOCK_SIZE);
		return r;
	}
	offset=(nid%F2FS_NAT_ENTRY_PER_BLOCK)*F2FS_NAT_ENTRY_SIZE;
	entry->version=block[offset];
	entry->ino=optical_le32(block+offset+1);
	entry->block=optical_le32(block+offset+5);
	f2fs_free(block,F2FS_BLOCK_SIZE);
	return 0;
}

int f2fs_sit_lookup(optical_super*super,uint32_t segno,f2fs_sit_entry*entry){
	f2fs_volume*volume=f2fs_volume_of(super);
	uint8_t*block;
	uint32_t block_offset;
	uint64_t address;
	size_t offset;
	int r;
	if(!entry||segno>=volume->segment_count_main)return EINVAL;
	for(size_t i=0;i<volume->sit_journal_count;i++)if(volume->sit_journal[i].segno==segno){
		if(f2fs_sit_check(&volume->sit_journal[i].entry))return EIO;
		*entry=volume->sit_journal[i].entry;
		return 0;
	}
	block_offset=segno/F2FS_SIT_ENTRY_PER_BLOCK;
	if(block_offset>=volume->sit_blocks)return EIO;
	address=(uint64_t)volume->sit_blkaddr+block_offset;
	if(volume->sit_bitmap&&f2fs_test_bit(block_offset,volume->sit_bitmap))
		address+=volume->sit_blocks;
	if(address<volume->sit_blkaddr||address>=volume->sit_blkaddr+(uint64_t)volume->segment_count_sit*F2FS_BLOCKS_PER_SEG)return EIO;
	if(!(block=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
	if((r=optical_read(super,address*F2FS_BLOCK_SIZE,block,F2FS_BLOCK_SIZE))){
		f2fs_free(block,F2FS_BLOCK_SIZE);
		return r;
	}
	offset=(segno%F2FS_SIT_ENTRY_PER_BLOCK)*F2FS_SIT_ENTRY_SIZE;
	entry->vblocks=optical_le16(block+offset);
	memcpy(entry->valid,block+offset+2,sizeof(entry->valid));
	entry->mtime=optical_le64(block+offset+66);
	f2fs_free(block,F2FS_BLOCK_SIZE);
	return f2fs_sit_check(entry);
}

int f2fs_valid_block(optical_super*super,uint32_t block){
	f2fs_volume*volume=f2fs_volume_of(super);
	f2fs_sit_entry entry;
	uint32_t segment,offset;
	int r;
	if(block<volume->main_blkaddr||block>=volume->block_count)return EIO;
	segment=(block-volume->main_blkaddr)/F2FS_BLOCKS_PER_SEG;
	offset=(block-volume->main_blkaddr)%F2FS_BLOCKS_PER_SEG;
	if(segment>=volume->segment_count_main)return EIO;
	if((r=f2fs_sit_lookup(super,segment,&entry)))return r;
	if(!f2fs_test_bit(offset,entry.valid))return EIO;
	return 0;
}

int f2fs_node_read(optical_super*super,uint32_t nid,uint8_t*block){
	f2fs_nat_entry entry;
	int r;
	if((r=f2fs_nat_lookup(super,nid,&entry)))return r;
	if(!entry.block||entry.block==F2FS_NEW_ADDR||entry.block==F2FS_COMPRESS_ADDR)return EIO;
	if((r=f2fs_valid_block(super,entry.block)))return r;
	if((r=optical_read(super,(uint64_t)entry.block*F2FS_BLOCK_SIZE,block,F2FS_BLOCK_SIZE)))return r;
	if(optical_le32(block+F2FS_NODE_FOOTER_OFFSET)!=nid)return EIO;
	if(!entry.ino||entry.ino>=f2fs_volume_of(super)->max_nid||
		optical_le32(block+F2FS_NODE_FOOTER_OFFSET+4U)!=entry.ino)return EIO;
	return 0;
}
