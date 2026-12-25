/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "fbe-ce-gate-test"
#include"../../fs/f2fs/f2fs.h"
#include"../../drivers/soc/firmware/qcom-qtee/fbe.h"
#include<aux/permissions.h>
#include<errno.h>
#include<stdbool.h>
#include<stdint.h>
#include<stdlib.h>
#include<string.h>
#include<sys/ipcbus.h>
#include<sys/stat.h>
#include<kernel/core/log.h>
#include<kernel/fs/filesystem.h>
#include<kernel/fs/f2fs.h>
#include<ipcbus-value.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/vma.h>
#include<kernel/storage/block.h>
#include<kernel/storage/ufs-key-handoff.h>
#include<kernel/task/fd.h>
#include<kernel/task/task-api.h>
#include<kernel/task/syscall.h>
#include<kernel/tests/selftest.h>

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
static int mock_unlock(const char*pin){
	if(!strcmp(pin,"1234"))return 0;
	if(!strcmp(pin,"9999"))return EBUSY;
	return EACCES;
}

static void c_le16(void*p,uint16_t v){uint8_t*b=p;b[0]=(uint8_t)v;b[1]=(uint8_t)(v>>8);}
static void c_le32(void*p,uint32_t v){
	uint8_t*b=p;
	for(unsigned i=0;i<4U;i++)b[i]=(uint8_t)(v>>(i*8U));
}
static void c_le64(void*p,uint64_t v){c_le32(p,(uint32_t)v);c_le32((uint8_t*)p+4,(uint32_t)(v>>32));}

static void set_bit_be(uint8_t*bmp,uint32_t off){
	bmp[off/8U]|=(uint8_t)(0x80U>>(off&7U));
}

static int fbe_ce_f2fs_write(gendisk*rd,uint64_t sector,const char*step,
	const void*data){
	int r=blk_write(rd,sector,data,4096);
	if(r)log_error("FBE CE ramdisk write step=%s sector=%llu bytes=4096 r=%d",
		step,(unsigned long long)sector,r);
	return r;
}

static void fbe_ce_log_stage_failure(gendisk*rd,int stage_r){
	file*probe_root=NULL;
	int mount_r=f2fs_mount_readonly(rd,&probe_root);
	if(!mount_r&&probe_root)file_close(probe_root);
	if(mount_r){
		log_error("FBE CE stage failed step=f2fs_mount_readonly stage_r=%d probe_r=%d",
			stage_r,mount_r);
		return;
	}
	int bus_r=qcom_fbe_test_bus(true);
	log_error("FBE CE stage failed step=userdata_register_bus stage_r=%d probe_r=%d",
		stage_r,bus_r);
	if(!bus_r)(void)qcom_fbe_test_bus(false);
}

static int build_ce_f2fs_ramdisk(gendisk**out){
	uint8_t*pg=zalloc(4096U);
	if(!pg)return ENOMEM;
	gendisk*rd=NULL;
	int r=ramdisk_create("fbe-ce-f2fs",makedev(243,238),4608ULL*4096ULL,&rd);
	if(r||!rd){
		r=r?:ENOMEM;
		log_error("FBE CE ramdisk create step=ramdisk_create bytes=%llu r=%d",
			(unsigned long long)(4608ULL*4096ULL),r);
		free(pg);return r;
	}
	uint8_t*s=pg+1024;
	c_le32(s,F2FS_MAGIC);c_le32(s+8,9);c_le32(s+12,3);c_le32(s+16,12);c_le32(s+20,9);
	c_le32(s+24,1);c_le32(s+28,1);c_le64(s+36,4608);c_le32(s+44,1);c_le32(s+48,8);
	c_le32(s+52,2);c_le32(s+56,2);c_le32(s+60,2);c_le32(s+64,1);c_le32(s+68,1);
	c_le32(s+72,512);c_le32(s+76,512);c_le32(s+80,1536);c_le32(s+84,2560);c_le32(s+88,3584);
	c_le32(s+92,4096);c_le32(s+96,3);c_le32(s+100,1);c_le32(s+104,2);
	c_le32(s+2180,0x801);
	c_le32(s+32,3068);c_le32(s+3068,f2fs_crc32(F2FS_MAGIC,s,3068));
	if((r=fbe_ce_f2fs_write(rd,0,"super-0",pg)))goto fail;
	if((r=fbe_ce_f2fs_write(rd,8,"super-1",pg)))goto fail;

	for(unsigned copy=0;copy<2U;copy++){
		memset(pg,0,4096);
		c_le64(pg,copy+1U);c_le64(pg+8,256);c_le64(pg+16,10);
		c_le32(pg+132,5);c_le32(pg+136,3);c_le32(pg+140,1);c_le32(pg+144,1);c_le32(pg+148,1);
		c_le32(pg+156,64);c_le32(pg+160,64);c_le32(pg+164,4092);
		if(copy==1)c_le32(pg+28,1);
		c_le32(pg+4092,f2fs_crc32(F2FS_MAGIC,pg,4092));
		uint32_t base=copy?1024U:512U;
		if((r=fbe_ce_f2fs_write(rd,(uint64_t)base*8U,
			copy?"checkpoint-1":"checkpoint-0",pg)))goto fail;
		if((r=fbe_ce_f2fs_write(rd,(uint64_t)(base+2U)*8U,
			copy?"checkpoint-1-copy":"checkpoint-0-copy",pg)))goto fail;
	}

	memset(pg,0,4096);
	c_le16(pg,2);
	uint8_t*e0=pg+2;c_le32(e0,3);e0[4]=0;c_le32(e0+5,3);c_le32(e0+9,4096);
	uint8_t*e1=pg+15;c_le32(e1,4);e1[4]=0;c_le32(e1+5,4);c_le32(e1+9,4097);
	uint8_t*sitj=pg+F2FS_SUM_JOURNAL_SIZE;
	c_le16(sitj,1);
	c_le32(sitj+2,0);
	c_le16(sitj+6,3);
	set_bit_be(sitj+8,0);set_bit_be(sitj+8,1);set_bit_be(sitj+8,10);
	if((r=fbe_ce_f2fs_write(rd,513ULL*8U,"sit-journal-0",pg)))goto fail;
	if((r=fbe_ce_f2fs_write(rd,1025ULL*8U,"sit-journal-1",pg)))goto fail;

	memset(pg,0,4096);
	c_le16(pg,S_IFDIR|0755);
	pg[3]=F2FS_INLINE_DENTRY;
	c_le64(pg+16,4096);c_le64(pg+24,1);
	c_le32(pg+F2FS_NODE_FOOTER_OFFSET,3);
	c_le32(pg+F2FS_NODE_FOOTER_OFFSET+4,3);
	unsigned region=(F2FS_DEF_ADDRS_PER_INODE-F2FS_DEFAULT_INLINE_XATTR_ADDRS-1U)*4U;
	unsigned count=region*8U/(F2FS_DENTRY_SIZE*8U+F2FS_SLOT_SIZE*8U+1U);
	unsigned bitmap=(count+7U)/8U,reserved=region-count*(F2FS_DENTRY_SIZE+F2FS_SLOT_SIZE)-bitmap;
	uint8_t*base=pg+F2FS_INODE_ADDR_OFFSET+4U;
	uint8_t*de=base+bitmap+reserved;
	base[0]|=1U;
	c_le32(de+4,4);c_le16(de+8,6);de[10]=1;
	memcpy(base+bitmap+reserved+count*F2FS_DENTRY_SIZE,"secret",6);
	if((r=fbe_ce_f2fs_write(rd,4096ULL*8U,"root-node",pg)))goto fail;

	memset(pg,0,4096);
	c_le16(pg,S_IFREG|0644);
	c_le64(pg+16,24);c_le64(pg+24,2);
	c_le32(pg+F2FS_INODE_ADDR_OFFSET,4106);
	c_le32(pg+F2FS_NODE_FOOTER_OFFSET,4);
	c_le32(pg+F2FS_NODE_FOOTER_OFFSET+4,4);
	if((r=fbe_ce_f2fs_write(rd,4097ULL*8U,"secret-node",pg)))goto fail;

	memset(pg,0,4096);
	memcpy(pg,"FBE-CE-UNLOCKED-PAYLOAD!",24);
	if((r=fbe_ce_f2fs_write(rd,4106ULL*8U,"secret-data",pg)))goto fail;

	free(pg);
	*out=rd;
	return 0;

fail:
	{
		int cleanup=del_disk(rd);
		if(cleanup)log_error("FBE CE ramdisk cleanup step=del_disk r=%d",cleanup);
	}
	free(pg);
	return r;
}

static int bus_call_unlock(mm_struct*mm,uintn_t base,int bus,const char*pin){
	static const char path[]="/system/storage/AndroidData";
	static const char method[]="Unlock";
	ipcbus_writer w;
	ipcbus_writer_init(&w,NULL,0);
	ipcbus_write_map_begin(&w);
	ipcbus_write_key(&w,"pin");
	ipcbus_write_string(&w,pin);
	ipcbus_write_map_end(&w);
	if(w.error){ipcbus_writer_fini(&w);return -w.error;}
	const void*payload=NULL;
	size_t plen=0;
	ipcbus_writer_finish(&w,&payload,&plen);
	if(mm_copy_to_user(mm,base,path,sizeof(path))||
	   mm_copy_to_user(mm,base+128,method,sizeof(method))||
	   mm_copy_to_user(mm,base+512,payload,plen)){
		ipcbus_writer_fini(&w);
		return -EFAULT;
	}
	ipcbus_writer_fini(&w);
	struct ipcbus_call_args args={
		.path=base,.name=base+128,.data=base+512,.len=(uint32_t)plen,
		.reply=base+1024,.reply_cap=256,
	};
	if(mm_copy_to_user(mm,base+256,&args,sizeof(args)))return -EFAULT;
	intn_t rc=syscall_dispatch(SYS_ipcbus_call,(uintn_t)bus,base+256,0,0,0,0);
	if(rc<0)return (int)rc;
	if(mm_copy_from_user(mm,&args,base+256,sizeof(args)))return -EFAULT;
	return (int)args.status;
}

static int bus_read_state(mm_struct*mm,uintn_t base,int bus,char*out,size_t out_sz){
	static const char path[]="/system/storage/AndroidData";
	static const char name[]="State";
	if(mm_copy_to_user(mm,base,path,sizeof(path))||
	   mm_copy_to_user(mm,base+128,name,sizeof(name)))return -EFAULT;
	struct ipcbus_prop_args args={
		.path=base,.name=base+128,.data=base+1024,.len=256,
	};
	if(mm_copy_to_user(mm,base+256,&args,sizeof(args)))return -EFAULT;
	intn_t rc=syscall_dispatch(SYS_ipcbus_property_get,(uintn_t)bus,base+256,0,0,0,0);
	if(rc<0)return (int)rc;
	if(mm_copy_from_user(mm,&args,base+256,sizeof(args)))return -EFAULT;
	uint8_t raw[256];
	if(args.len>sizeof(raw)||mm_copy_from_user(mm,raw,base+1024,args.len))return -EFAULT;
	ipcbus_view v=ipcbus_view_root(raw,args.len,NULL);
	if(!v.at)return -EIO;
	size_t slen=0;
	const char*s=ipcbus_view_string(v,&slen);
	if(!s||slen>=out_sz)return -EIO;
	memcpy(out,s,slen);
	out[slen]=0;
	return 0;
}

static int bus_read_error(mm_struct*mm,uintn_t base,int bus,int64_t*err_out){
	static const char path[]="/system/storage/AndroidData";
	static const char name[]="LastError";
	if(mm_copy_to_user(mm,base,path,sizeof(path))||
	   mm_copy_to_user(mm,base+128,name,sizeof(name)))return -EFAULT;
	struct ipcbus_prop_args args={
		.path=base,.name=base+128,.data=base+1024,.len=256,
	};
	if(mm_copy_to_user(mm,base+256,&args,sizeof(args)))return -EFAULT;
	intn_t rc=syscall_dispatch(SYS_ipcbus_property_get,(uintn_t)bus,base+256,0,0,0,0);
	if(rc<0)return (int)rc;
	if(mm_copy_from_user(mm,&args,base+256,sizeof(args)))return -EFAULT;
	uint8_t raw[256];
	if(args.len>sizeof(raw)||mm_copy_from_user(mm,raw,base+1024,args.len))return -EFAULT;
	ipcbus_view v=ipcbus_view_root(raw,args.len,NULL);
	if(!v.at)return -EIO;
	return ipcbus_view_int(v,err_out)?0:-EIO;
}

static int fbe_ce_gate_selftest(void){
	unsigned passed=0,failed=0;
	#define check(c,w) do{if(c)passed++;else{failed++;log_error("FAIL fbe-ce-gate: %s",w);}}while(0)

	gendisk*rd=NULL;
	task*caller=task_current();
	mm_struct*orig_mm=caller?caller->mm:NULL,*mm=mm_new();
	fd_table*orig_files=caller?caller->files:NULL,*table=fdtable_new();
	const uintn_t base=0x54000000;
	bool borrowed=false;
	int bus=-1;
	char st[32]={0};
	int64_t lerr=-1;
	file*f=NULL;

	int r=build_ce_f2fs_ramdisk(&rd);
	check(!r&&rd,"create synthetic F2FS ramdisk for production CE gate test");
	if(r||!rd||!caller||!mm||!table)goto out;
	r=mm_map_area(mm,base,2*PAGE_SIZE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,NULL,0);
	check(!r,"map borrowed user mm for ipcbus syscalls");
	if(r)goto out;
	caller->mm=mm;
	caller->files=table;
	borrowed=true;
	bus=(int)syscall_dispatch(SYS_ipcbus_create,0,0,0,0,0,0);
	check(bus>=0,"open real ipcbus connection");
	if(bus<0)goto out;

	r=qcom_fbe_test_stage(rd,mock_unlock);
	if(r)fbe_ce_log_stage_failure(rd,r);
	check(!r,"stage production CE locked state and register /system/storage/AndroidData");
	if(r)goto out;

	check(file_open(filesystem_get_root(),&f,"data/secret",FILE_READ)==ENOENT,
		"before Unlock /data/secret is unmounted and unreadable (ENOENT)");
	if(f){file_close(f);f=NULL;}
	check(!bus_read_state(mm,base,bus,st,sizeof(st))&&!strcmp(st,"locked"),
		"ipcbus State property reports locked before Unlock");
	check(!bus_read_error(mm,base,bus,&lerr)&&lerr==0,
		"ipcbus LastError property reports 0 before Unlock");

	/* Non-root caller outside the mount group: denied with -EACCES, State stays locked. */
	{
		pid_t sp=caller->pid;
		uid_t su=caller->uid,seu=caller->euid;
		gid_t sg=caller->gid,seg=caller->egid,sg0=caller->groups[0];
		uint32_t sng=caller->ngroups;
		uint64_t sc=caller->cap_effective;
		caller->pid=sp?sp:42;
		caller->uid=989;caller->euid=989;
		caller->gid=989;caller->egid=989;
		caller->ngroups=0;caller->cap_effective=0;
		/* A connection is bound to who opened it, so the caller opens its own. */
		int own=(int)syscall_dispatch(SYS_ipcbus_create,0,0,0,0,0,0);
		int ur=bus_call_unlock(mm,base,own,"1234");
		if(own>=0)fd_close(own);
		caller->pid=sp;caller->uid=su;caller->euid=seu;
		caller->gid=sg;caller->egid=seg;caller->ngroups=sng;
		caller->groups[0]=sg0;caller->cap_effective=sc;
		check(ur==-EACCES,"non-root caller outside mount group rejected by Unlock (-EACCES)");
		check(!bus_read_state(mm,base,bus,st,sizeof(st))&&!strcmp(st,"locked"),
			"rejected non-mount caller leaves ipcbus State locked");
		check(file_open(filesystem_get_root(),&f,"data/secret",FILE_READ)==ENOENT,
			"/data remains unmounted after unauthorized non-mount Unlock attempt");
		if(f){file_close(f);f=NULL;}
	}

	/* Non-root caller in mount group without CAP_SYS_ADMIN: allowed to submit PIN. */
	{
		pid_t sp=caller->pid;
		uid_t su=caller->uid,seu=caller->euid;
		gid_t sg=caller->gid,seg=caller->egid,sg0=caller->groups[0];
		uint32_t sng=caller->ngroups;
		uint64_t sc=caller->cap_effective;
		caller->pid=sp?sp:42;
		caller->uid=989;caller->euid=989;
		caller->gid=989;caller->egid=989;
		caller->ngroups=1;caller->groups[0]=AUX_MOUNT_GID;
		caller->cap_effective=0;

		int own=(int)syscall_dispatch(SYS_ipcbus_create,0,0,0,0,0,0);
		int wr=bus_call_unlock(mm,base,own,"0000");
		check(wr==-EACCES,"mount-group caller wrong PIN returns -EACCES without CAP_SYS_ADMIN");
		check(!bus_read_state(mm,base,own,st,sizeof(st))&&!strcmp(st,"error"),
			"wrong PIN sets ipcbus State to error");
		check(!bus_read_error(mm,base,own,&lerr)&&lerr==EACCES,
			"wrong PIN sets ipcbus LastError to EACCES");
		check(file_open(filesystem_get_root(),&f,"data/secret",FILE_READ)==ENOENT,
			"after wrong PIN /data remains unmounted and unreadable (ENOENT)");
		if(f){file_close(f);f=NULL;}

		int vr=bus_call_unlock(mm,base,own,"1234");
		if(own>=0)fd_close(own);
		caller->pid=sp;caller->uid=su;caller->euid=seu;
		caller->gid=sg;caller->egid=seg;caller->ngroups=sng;
		caller->groups[0]=sg0;caller->cap_effective=sc;

		check(vr==0,"mount-group caller valid PIN unlocks and mounts /data without CAP_SYS_ADMIN");
		check(!bus_read_state(mm,base,bus,st,sizeof(st))&&!strcmp(st,"unlocked"),
			"valid PIN sets ipcbus State to unlocked");
		check(!bus_read_error(mm,base,bus,&lerr)&&lerr==0,
			"valid PIN resets ipcbus LastError to 0");
		r=file_open(filesystem_get_root(),&f,"data/secret",FILE_READ);
		check(!r&&f,"after valid PIN /data/secret opens read-only");
		if(!r&&f){
			char buf[32]={0};
			size_t got=0;
			check(!file_read(f,buf,24,&got)&&got==24&&!memcmp(buf,"FBE-CE-UNLOCKED-PAYLOAD!",24),
				"after valid PIN /data/secret reads exact F2FS payload");
			file_close(f);f=NULL;
		}
		check(file_open(filesystem_get_root(),&f,"data/secret",FILE_RW)==EROFS,
			"production userdata_permission refuses write-open on /data with EROFS");
		if(f){file_close(f);f=NULL;}
	}

#if defined(CONFIG_UFS)&&CONFIG_UFS
	/* The unmount itself wipes what a handoff put in the key page. */
	uint64_t physical=0;
	check(!qcom_ufs_key_handoff_select(true,false)&&!qcom_ufs_key_handoff_page(&physical)&&physical,"get the key page");
	uint8_t*keys=physical?(uint8_t*)mm_phys_to_virt(physical):NULL;
	if(keys)memset(keys,0x5a,UFS_KEY_HANDOFF_SIZE);
#endif
	qcom_fbe_test_reset();
	check(!strcmp(qcom_fbe_state(),"uninitialized"),
		"reset restores ipcbus State to uninitialized");
#if defined(CONFIG_UFS)&&CONFIG_UFS
	bool wiped=keys!=NULL;
	for(size_t i=0;keys&&i<UFS_KEY_HANDOFF_SIZE;i++)if(keys[i])wiped=false;
	check(wiped,"the unmount leaves the key page zero");
	(void)qcom_ufs_key_handoff_select(false,false);
#endif
	check(!qcom_fbe_test_stage(rd,mock_unlock),"re-stage CE locked fixture for throttle test");
	check(bus_call_unlock(mm,base,bus,"9999")==-EBUSY,"throttled PIN returns -EBUSY via ipcbus Unlock");
	check(!bus_read_state(mm,base,bus,st,sizeof(st))&&!strcmp(st,"stopped"),
		"throttled PIN enters terminal stopped State");
	check(bus_call_unlock(mm,base,bus,"1234")==-EIO,"terminal stopped state refuses valid PIN with -EIO");
	check(file_open(filesystem_get_root(),&f,"data/secret",FILE_READ)==ENOENT,
		"terminal stopped state keeps /data unmounted and unreadable");
	if(f){file_close(f);f=NULL;}

out:
	qcom_fbe_test_reset();
	if(borrowed){
		if(bus>=0)fd_close(bus);
		caller->mm=orig_mm;
		caller->files=orig_files;
	}
	if(table)fdtable_unref(table);
	if(mm)mm_unref(mm);
	if(rd)(void)del_disk(rd);
	#undef check
	log_info("FBE CE gate self test done: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(fbe_ce_gate,"fbe-ce-gate","Android FBE CE unlock mount gating",
	fbe_ce_gate_selftest,SELFTEST_DEFAULT);
#endif
