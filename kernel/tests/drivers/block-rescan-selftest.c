/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include<crc.h>
#include<kernel/core/log.h>
#include<kernel/fs/block-volume.h>
#include<kernel/fs/tmpfs.h>
#include<kernel/storage/block.h>
#include<kernel/storage/block-registry.h>
#include<kernel/storage/device-mapper.h>
#include<kernel/task/task-api.h>
#include<kernel/tests/selftest.h>
#include<stdio.h>
#include"../fs/fat-selftest/fat-selftest-private.h"
#undef TAG
#define TAG "block-rescan-test"

extern int blk_rescan_partitions(gendisk*disk);

typedef struct reservation_race{
	completion entered,release;
	file node;
	bool block;
	int result;
}reservation_race;

static int reservation_open(file*node,void*data){
	reservation_race*race=data;
	(void)node;
	if(race->block){
		complete(&race->entered);
		(void)wait_for_completion(&race->release);
	}
	return 0;
}

static int reservation_bind(void*data){
	reservation_race*race=data;
	race->result=devfs_bind(&race->node);
	return 0;
}

static void put32(uint8_t*data,uint32_t value){
	for(unsigned i=0;i<4;i++)data[i]=(uint8_t)(value>>(i*8));
}

static void put64(uint8_t*data,uint64_t value){
	put32(data,(uint32_t)value),put32(data+4,(uint32_t)(value>>32));
}

static int write_table(gendisk*disk,unsigned mode){
	uint8_t *mbr=zalloc(512),*header=zalloc(512),*entries=zalloc(2048);
	int r=ENOMEM;
	if(!mbr||!header||!entries)goto out;
	mbr[450]=0xee,mbr[510]=0x55,mbr[511]=0xaa;
	put32(mbr+454,1),put32(mbr+458,63);
	if(mode!=5&&mode!=6&&mode!=13){
		entries[0]=mode==12?3:1,entries[16]=mode==10?0:mode==11?3:1;
		put64(entries+32,8),put64(entries+40,mode==4?12:mode==7?63:15);
		if(mode==12)put64(entries+48,0x40);
		entries[56]=mode?'n':'o';
	}
	if(mode==2||mode==3||mode==6||mode==8||mode==9||mode==13){
		entries[128]=2,entries[144]=mode==9?1:2;
		put64(entries+160,mode==8?12:20),put64(entries+168,mode==6?23:27);
	}
	if(mode==13){
		entries[256]=3,entries[272]=3;
		put64(entries+288,32),put64(entries+296,39);
	}
	memcpy(header,"EFI PART",8);
	put32(header+8,0x10000),put32(header+12,92);
	put64(header+24,1),put64(header+32,63),put64(header+40,6),put64(header+48,61);
	header[56]=1;
	put64(header+72,2),put32(header+80,16),put32(header+84,128);
	put32(header+88,crc32(entries,2048)),put32(header+16,crc32(header,92));
	if((r=blk_write(disk,0,mbr,512)))goto out;
	if((r=blk_write(disk,1,header,512)))goto out;
	r=blk_write(disk,2,entries,2048);
out:
	free(mbr),free(header),free(entries);
	return r;
}

static int write_mounted_table(gendisk*disk,bool shrink){
	uint8_t *mbr=zalloc(512),*header=zalloc(512),*entries=zalloc(2048);
	int r=ENOMEM;
	if(!mbr||!header||!entries)goto out;
	mbr[450]=0xee,mbr[510]=0x55,mbr[511]=0xaa;
	put32(mbr+454,1),put32(mbr+458,2047);
	entries[0]=1,entries[16]=1;
	put64(entries+32,16),put64(entries+40,shrink?1038:1039);
	memcpy(header,"EFI PART",8);
	put32(header+8,0x10000),put32(header+12,92);
	put64(header+24,1),put64(header+32,2047),put64(header+40,6),put64(header+48,2045);
	header[56]=1;
	put64(header+72,2),put32(header+80,16),put32(header+84,128);
	put32(header+88,crc32(entries,2048)),put32(header+16,crc32(header,92));
	if((r=blk_write(disk,0,mbr,512)))goto out;
	if((r=blk_write(disk,1,header,512)))goto out;
	r=blk_write(disk,2,entries,2048);
out:
	free(mbr),free(header),free(entries);
	return r;
}

typedef struct rescan_mount{
	gendisk*part;
	/* Mounted here, or opened as an unnamed volume without one. */
	file*folder,*root;
	int result;
	bool done;
}rescan_mount;

static int mount_during_rescan(void*data){
	rescan_mount*mount=data;
	mount->result=mount->folder?filesystem_mount(mount->folder,"fat","rescan-fat-mount",mount->part,NULL):
		file_open_block_volume(fs_driver_lookup("fat"),mount->part->registry_id,true,&mount->root);
	__atomic_store_n(&mount->done,true,__ATOMIC_RELEASE);
	return 0;
}

/* Both ways to mount a partition wait for a rescan of its disk; folder stays mounted. */
static bool mounts_wait_for_rescan(gendisk*disk,gendisk*part,file*folder,bool*mounted){
	rescan_mount mounts[2]={{.part=part,.folder=folder},{.part=part}};
	task*workers[2]={0};
	bool ok=true;
	if(mutex_lock(&disk->partition_lock))return false;
	spinlock_lock(&disk->claim_lock);
	disk->rescan_active=true;
	spinlock_unlock(&disk->claim_lock);
	for(unsigned i=0;i<2;i++){
		workers[i]=task_create_kernel_ex("rescan-mount",mount_during_rescan,&mounts[i],TASK_PRIORITY_DEFAULT,false);
		if(workers[i]&&task_start(workers[i])){task_free(workers[i]);workers[i]=NULL;}
	}
	task_msleep(50);
	for(unsigned i=0;i<2;i++)
		if(!workers[i]||__atomic_load_n(&mounts[i].done,__ATOMIC_ACQUIRE))ok=false;
	spinlock_lock(&disk->claim_lock);
	disk->rescan_active=false;
	spinlock_unlock(&disk->claim_lock);
	mutex_unlock(&disk->partition_lock);
	for(unsigned i=0;i<2;i++)
		if(!workers[i]||task_join(workers[i],NULL)||mounts[i].result)ok=false;
	*mounted=workers[0]&&!mounts[0].result;
	if(mounts[1].root)file_unref(mounts[1].root);
	return ok;
}

static bool mapped_partition_minors_test(void){
	gendisk *source=NULL,*first=NULL,*second=NULL,*backing;
	file *whole=NULL,*partition=NULL;
	dm_target target;
	char path[FILE_NAME_MAX+6];
	size_t bytes;
	bool ok=false;
	if(ramdisk_create("rescan-dm",makedev(245,208),64U*BLOCK_SECTOR_SIZE,&source)||
	   write_table(source,0))goto out;
	if(!(backing=blk_disk_get(source)))goto out;
	if(dm_target_linear(&target,0,source->capacity,backing,0)){
		blk_disk_put(backing);
		goto out;
	}
	if(dm_create_flags("rescan-parts",NULL,&target,1,true,true,&first)||!first->partitions[0])goto out;
	dm_target_zero(&target,0,64);
	if(dm_create_flags("rescan-next",NULL,&target,1,true,false,&second))goto out;
	snprintf(path,sizeof(path),"/dev/%s",second->name);
	if(file_open(NULL,&whole,path,FILE_READ))goto out;
	snprintf(path,sizeof(path),"/dev/%s",first->partitions[0]->name);
	if(file_open(NULL,&partition,path,FILE_READ))goto out;
	ok=blk_file_disk(whole)==second&&blk_file_disk(partition)==first->partitions[0]&&
	   !file_get_size(whole,&bytes)&&bytes==64U*BLOCK_SECTOR_SIZE;
out:
	if(partition)file_unref(partition);
	if(whole)file_unref(whole);
	if(second&&dm_remove(second))ok=false;
	if(first&&dm_remove(first))ok=false;
	if(source&&del_disk(source))ok=false;
	return ok;
}

static bool mounted_partition_test(void){
	fat_test_disk*image=zalloc(sizeof(*image));
	gendisk *disk=NULL,*part;
	file *folder=NULL,*node=NULL,*again=NULL,*root=NULL,*editor=NULL;
	bool mounted=false,ok=false;
	uint64_t inode;
	if(!image||fat_test_disk_init(image,FAT_KIND_12)||
	   ramdisk_create("rescan-fat",makedev(245,0),2048U*512U,&disk)||
	   write_mounted_table(disk,false))goto out;
	for(fat_test_sector*sector=image->sectors;sector;sector=sector->next)
		if(blk_write(disk,16+sector->sector,sector->data,512))goto out;
	if(blk_parse_partitions(disk)||!(part=disk->partitions[0])||
	   file_open(NULL,&editor,"/dev/rescan-fat",FILE_RW)||
	   file_open(NULL,&node,"/dev/rescan-fat1",FILE_READ|FILE_PATH)||
	   file_mkdir(filesystem_get_root(),&folder,"rescan-fat-mount",0755))goto out;
	if(!mounts_wait_for_rescan(disk,part,folder,&mounted)){
		log_error("a mount did not wait for the rescan of its disk");
		goto out;
	}
	inode=node->ino;
	if(blk_partition_edit(editor,true)!=EBUSY||
	   write_mounted_table(disk,true)||blk_rescan_partitions(disk)!=EBUSY||
	   disk->partitions[0]!=part||part->partition.size_lba!=1024||
	   file_open(NULL,&again,"/dev/rescan-fat1",FILE_READ|FILE_PATH)||
	   again->ino!=inode||file_open(NULL,&root,"/rescan-fat-mount",FILE_READ|FILE_DIR))goto out;
	ok=true;
out:
	if(root)file_unref(root);
	if(again)file_unref(again);
	if(mounted&&filesystem_umount(folder))ok=false;
	if(folder){(void)file_remove(folder);file_unref(folder);}
	if(node)file_unref(node);
	if(editor)file_unref(editor);
	if(disk&&(del_disk(disk)))ok=false;
	if(image){fat_test_disk_destroy(image);free(image);}
	return ok;
}

/* Keep a probe going until it is told to stop, for a second at most. */
static int hold_probe(void*data){
	gendisk*disk=data;
	bool stopped=false;
	for(unsigned i=0;i<1000&&!stopped;i++){
		task_msleep(1);
		spinlock_lock(&disk->lifetime_lock);
		stopped=disk->probe_stopped;
		spinlock_unlock(&disk->lifetime_lock);
	}
	blk_disk_probe_put(disk);
	return 0;
}

static int block_rescan_selftest(void){
	gendisk*disk=NULL,*first=NULL,*second=NULL;
	unsigned passed=0,failed=0;
	uint8_t holder,owner,other;
	reservation_race race={.node={.type=FILE_CHAR,.rdev=makedev(244,200),.flags=FILE_READ},.block=true};
	static const file_operations reservation_ops={.open=reservation_open};
	file node={.type=FILE_CHAR,.rdev=makedev(244,200),.flags=FILE_READ};
	file*path_a=NULL,*path_b=NULL;
	devfs_unregister_item items[]={
		{.name="rescan-batch-a",.type=FILE_CHAR,.rdev=makedev(244,201)},
		{.name="rescan-batch-b",.type=FILE_CHAR,.rdev=makedev(244,202)},
	};
	task*worker;
	int r;
#define CHECK(condition,message) do{if(condition)passed++;else{failed++;log_error("FAIL: %s",message);}}while(0)
	completion_init(&race.entered,"rescan-bind-entered");
	completion_init(&race.release,"rescan-bind-release");
	r=devfs_register("rescan-reservation",FILE_CHAR,node.rdev,0600,&reservation_ops,&race);
	CHECK(!r,"register a device for removal reservation");
	if(r)return r;
	worker=task_create_kernel_ex("rescan-bind-race",reservation_bind,&race,TASK_PRIORITY_DEFAULT,false);
	if(worker&&task_start(worker)){task_free(worker);worker=NULL;}
	CHECK(worker&&!wait_for_completion_timeout(&race.entered,1000)&&
		devfs_reserve_unregister("rescan-reservation",FILE_CHAR,node.rdev,&owner)==EBUSY,
		"an in-flight binder prevents reservation");
	complete(&race.release);
	if(worker)CHECK(!task_join(worker,NULL)&&!race.result,"finish the in-flight binder");
	race.block=false;
	CHECK(!devfs_reserve_unregister("rescan-reservation",FILE_CHAR,node.rdev,&owner)&&
		devfs_bind(&node)==ENXIO&&devfs_unregister("rescan-reservation",FILE_CHAR,node.rdev)==EBUSY&&
		devfs_cancel_unregister("rescan-reservation",FILE_CHAR,node.rdev,&other)==EBUSY,
		"reservation prevents new binders and unrelated removal");
	CHECK(!devfs_cancel_unregister("rescan-reservation",FILE_CHAR,node.rdev,&owner)&&!devfs_bind(&node),
		"cancelling a reservation allows binding again");
	node.ops=NULL;
	CHECK(!devfs_reserve_unregister("rescan-reservation",FILE_CHAR,node.rdev,&owner)&&
		!devfs_unregister_reserved("rescan-reservation",FILE_CHAR,node.rdev,&owner)&&
		devfs_bind(&node)==ENXIO,"remove a reserved device");
	CHECK(!devfs_register(items[0].name,items[0].type,items[0].rdev,0600,&reservation_ops,&race)&&
		!devfs_register(items[1].name,items[1].type,items[1].rdev,0600,&reservation_ops,&race),
		"register devices for batched removal");
	CHECK(!devfs_reserve_unregister(items[0].name,items[0].type,items[0].rdev,&owner)&&
		devfs_unregister_batch(items,2,&owner)==EBUSY,
		"refuse a batch containing an unreserved device");
	node.rdev=items[1].rdev;
	CHECK(!devfs_bind(&node),"an invalid batch leaves other devices registered");
	node.ops=NULL;
	CHECK(!devfs_reserve_unregister(items[1].name,items[1].type,items[1].rdev,&owner),
		"reserve the second batch entry");
	CHECK(!file_open(NULL,&path_a,"/dev/rescan-batch-a",FILE_READ|FILE_PATH)&&
		!file_open(NULL,&path_b,"/dev/rescan-batch-b",FILE_READ|FILE_PATH),
		"keep path handles to both reserved nodes");
	if(path_a&&path_b){
		file*batch_nodes[]={path_a,path_b,path_a};
		file*again=NULL;
		uint64_t original_ino=path_a->ino;
		CHECK(tmpfs_remove_files_atomic(batch_nodes,3)==EINVAL,
			"reject duplicate nodes before atomically unlinking anything");
		CHECK(!file_open(NULL,&again,"/dev/rescan-batch-a",FILE_READ|FILE_PATH)&&
			again&&again->ino==original_ino,"failed atomic removal preserves node identity");
		if(again)file_unref(again);
	}
	if(path_a)file_unref(path_a);
	if(path_b)file_unref(path_b);
	items[1].rdev=makedev(244,203);
	CHECK(devfs_unregister_batch(items,2,&owner)==ENODEV,"reject a stale batch identity");
	items[1].rdev=makedev(244,202);
	CHECK(!devfs_unregister_batch(items,2,&owner),"remove a fully reserved batch");
	CHECK(devfs_bind(&node)==ENXIO,"both batch entries were unpublished");
	if(ramdisk_create("rescan-test",makedev(244,0),64U*512U,&disk))return ENOMEM;
	spinlock_lock(&disk->claim_lock);
	disk->rescan_active=true;
	spinlock_unlock(&disk->claim_lock);
	CHECK(blk_raw_write_begin(disk,&holder)==EBUSY,"a rescan excludes new raw writers");
	spinlock_lock(&disk->claim_lock);
	disk->rescan_active=false;
	spinlock_unlock(&disk->claim_lock);
	CHECK(!write_table(disk,0)&&!blk_parse_partitions(disk)&&disk->partitions[0],"create a GPT partition");
	first=disk->partitions[0];
	if(!first)goto out;
	first=blk_disk_get_by_id(first->registry_id);
	CHECK(first,"pin the first partition");
	if(!first)goto out;
	CHECK(first&&!write_table(disk,1)&&!blk_rescan_partitions(disk)&&
		disk->partitions[0]==first&&!strcmp(first->part_label,"n"),"rename retains an open partition");
	CHECK(first&&!write_table(disk,12)&&!blk_rescan_partitions(disk)&&disk->partitions[0]==first&&
		first->partition.type_guid[0]==3&&first->partition.gpt_attributes==0x40,
		"update type and attributes without replacing an open partition");
	CHECK(!write_table(disk,11)&&blk_rescan_partitions(disk)==EBUSY&&
		disk->partitions[0]==first&&first->partition.unique_guid[0]==1,
		"reject changing an open partition's unique GUID");
	CHECK(!write_table(disk,2)&&!blk_rescan_partitions(disk)&&disk->partitions[1],"add an unused partition");
	second=disk->partitions[1];
	CHECK(!write_table(disk,1)&&!blk_rescan_partitions(disk)&&!disk->partitions[1],"delete an unused partition");
	CHECK(!write_table(disk,2)&&!blk_rescan_partitions(disk)&&disk->partitions[1],"restore a second partition");
	second=disk->partitions[1];
	{
		gendisk*probed=second?blk_disk_probe_get_by_id(second->registry_id):NULL;
		worker=probed?task_create_kernel_ex("rescan-probe",hold_probe,probed,TASK_PRIORITY_DEFAULT,false):NULL;
		if(worker&&task_start(worker)){task_free(worker);worker=NULL;}
		if(probed&&!worker)blk_disk_probe_put(probed);
		CHECK(worker&&!write_table(disk,1)&&!blk_rescan_partitions(disk)&&!disk->partitions[1],
			"a rescan waits for the probe of a partition it deletes");
		if(worker)(void)task_join(worker,NULL);
		CHECK(!write_table(disk,2)&&!blk_rescan_partitions(disk)&&disk->partitions[1],
			"restore the probed partition");
		second=disk->partitions[1];
	}
	CHECK(!write_table(disk,4)&&blk_rescan_partitions(disk)==EBUSY&&
		disk->partitions[0]==first&&first->partition.size_lba==8&&disk->partitions[1]==second,
		"reject shrinking an open partition without deleting another partition");
	if(first){
		gendisk*probed=blk_disk_probe_get_by_id(first->registry_id);
		CHECK(probed==first,"a refused rescan lets the partition be probed again");
		if(probed)blk_disk_probe_put(probed);
		blk_disk_put(first);
		first=NULL;
	}
	if(second)second=blk_disk_get_by_id(second->registry_id);
	CHECK(second&&!write_table(disk,6)&&blk_rescan_partitions(disk)==EBUSY&&
		disk->partitions[0]&&disk->partitions[1]==second&&second->partition.size_lba==8,
		"check all busy partitions before deleting an earlier one");
	if(second){blk_disk_put(second);second=NULL;}
	CHECK(!write_table(disk,0)&&!blk_rescan_partitions(disk)&&!disk->partitions[1]&&
		!blk_claim_range(disk,&holder,8,8),"claim a mounted partition range");
	{
		file*editor=NULL;
		int opened=file_open(NULL,&editor,"/dev/rescan-test",FILE_RW);
		CHECK(!opened&&blk_partition_edit(editor,true)==EBUSY,
			"a partition range claim blocks the exclusive table edit");
		if(editor)file_unref(editor);
	}
	CHECK(!write_table(disk,4)&&blk_rescan_partitions(disk)==EBUSY&&
		disk->partitions[0]&&disk->partitions[0]->partition.size_lba==8,
		"reject shrinking a mounted partition atomically");
	blk_release_range(disk,&holder,8,8);
	{
		file*editor=NULL;
		int opened=file_open(NULL,&editor,"/dev/rescan-test",FILE_RW);
		CHECK(!opened&&!blk_partition_edit(editor,true)&&blk_claimed(disk),
			"the table editor holds a whole disk block claim");
		if(!opened){
			CHECK(blk_claim_range(disk->partitions[0],&holder,0,1)==EBUSY&&
				blk_raw_write_begin(disk,&holder)==EBUSY,
				"an exclusive table edit excludes partition claims and other raw writers");
			file_unref(editor);
			CHECK(!blk_claimed(disk),"closing the editor releases its block claim");
		}
	}
	CHECK(!write_table(disk,7)&&blk_rescan_partitions(disk)==EINVAL&&
		disk->partitions[0]&&disk->partitions[0]->partition.size_lba==8,
		"reject an invalid partition without deleting the existing one");
	CHECK(!write_table(disk,8)&&blk_rescan_partitions(disk)==EINVAL&&
		disk->partitions[0]&&!disk->partitions[1],"reject overlapping candidate partitions");
	CHECK(!write_table(disk,9)&&blk_rescan_partitions(disk)==EINVAL&&
		disk->partitions[0]&&!disk->partitions[1],"reject duplicate partition GUIDs");
	CHECK(!write_table(disk,10)&&blk_rescan_partitions(disk)==EINVAL&&disk->partitions[0],
		"reject a zero partition GUID");
	{
		gendisk*before=disk->partitions[0];
		file*directory=NULL,*collision=NULL,*again=NULL;
		int error=file_open(NULL,&directory,"/dev",FILE_READ|FILE_DIR);
		if(!error)error=file_mknod(directory,&collision,"rescan-test3",FILE_CHAR,0600,makedev(245,201));
		CHECK(!error&&!write_table(disk,13)&&blk_rescan_partitions(disk)==EEXIST&&
			disk->partitions[0]==before&&!disk->partitions[1]&&!disk->partitions[2]&&
			!file_open(NULL,&again,"/dev/rescan-test1",FILE_READ|FILE_PATH)&&again->rdev==before->dev,
			"a late tmpfs collision leaves the old node and all additions unpublished");
		if(again)file_unref(again);
		if(collision){(void)file_remove(collision);file_unref(collision);}
		if(directory)file_unref(directory);
		int added=devfs_register("rescan-test2",FILE_BLOCK,makedev(245,200),0600,&reservation_ops,&race);
		CHECK(!added&&!write_table(disk,6)&&blk_rescan_partitions(disk)==EEXIST&&
			disk->partitions[0]==before&&!disk->partitions[1],
			"an addition collision leaves all previous partitions registered");
		if(!added)(void)devfs_unregister("rescan-test2",FILE_BLOCK,makedev(245,200));
		CHECK(!write_table(disk,0)&&!blk_rescan_partitions(disk)&&disk->partitions[0],
			"restore the original table after an addition collision");
	}
	CHECK(!write_table(disk,5)&&!blk_rescan_partitions(disk)&&!disk->partitions[0],
		"remove the final partition when the GPT is empty");
	CHECK(mapped_partition_minors_test(),"adjacent mapped disks and their partitions bind to distinct block devices");
	CHECK(mounted_partition_test(),"mount during a rescan, then reject shrinking an actually mounted FAT partition without changing its node");
out:
	if(first)blk_disk_put(first);
	(void)del_disk(disk);
	log_info("block rescan self test: %u passed, %u failed",passed,failed);
	return failed?EINVAL:0;
#undef CHECK
}

REGISTER_DRIVER_SELFTEST(block_rescan,"block-rescan","block rescan self test",block_rescan_selftest,SELFTEST_DEFAULT);
