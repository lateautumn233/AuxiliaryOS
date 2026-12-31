/* SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Map VHDX files on mounted filesystems as partition-scanned device-mapper
 * disks using in-tree VHDX parsing, Linux FS_IOC_FIEMAP, and Linux /dev/mapper/control.
 * One that differs from another disk has no fixed places, one that was not closed has changes in its
 * log, and one that grew bit by bit has too many pieces, so the kernel reads those as a vdisk.
 */

#include"follow.h"
#include"vhdx.h"
#include<ctype.h>
#include<errno.h>
#include<fcntl.h>
#include<getopt.h>
#include<ipcbus.h>
#include<signal.h>
#include<linux/dm-ioctl.h>
#include<linux/fiemap.h>
#include<stdbool.h>
#include<stdint.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<strings.h>
#include<sys/file.h>
#include<sys/ioctl.h>
#include<sys/stat.h>
#include<sys/wait.h>
#include<time.h>
#include<unistd.h>

#define SECTOR_SIZE 512ULL
#define DM_CTL_PATH "/dev/mapper/control"
#define VDISK_OBJECT "/kernel/storage/virtual-disk"
#define BOOTMGR_OBJECT "/system/bootmgr"
#define UNDO_TRIES 30U
#define SOURCE_DIR "/run/vhdmap"
#define SOURCE_NEW "/run/vhdmap.new." /* and six letters, others for each: a single file is mapped without SCAN_LOCK */
#define RECORD_MAX 768U
#define SCAN_LOCK "/run/vhdmap.lock"
#define ANDROID_DATA "/data"
#define USERDATA_VIEW "/dev/userdata-view"
#define BOOT_SWITCH "vhdmap.scan"
#define FBE_SWITCH "qcom_qtee.query=keymint-ro-fbe"
#define SCAN_DEFAULT_DEPTH 2U
#define MAX_DM_TARGETS 65536U
#ifndef BLKSSZGET
#define BLKSSZGET 0x1268U
#endif
#define FIEMAP_BATCH 64U
#define FIEMAP_REJECT_FLAGS ( \
	FIEMAP_EXTENT_UNKNOWN|FIEMAP_EXTENT_DELALLOC|FIEMAP_EXTENT_ENCODED| \
	FIEMAP_EXTENT_DATA_ENCRYPTED|FIEMAP_EXTENT_NOT_ALIGNED| \
	FIEMAP_EXTENT_DATA_INLINE|FIEMAP_EXTENT_UNWRITTEN|FIEMAP_EXTENT_SHARED)

typedef struct file_extents{
	struct fiemap_extent*items;
	size_t count;
	size_t cap;
}file_extents;

typedef struct dm_spec_entry{
	uint64_t start;
	uint64_t length;
	uint64_t file_sector;
	bool is_zero;
	const struct fiemap_extent*extent; /* it is in, NULL for zeros */
}dm_spec_entry;

typedef struct dm_builder{
	const file_extents*extents;
	dm_spec_entry*entries;
	size_t count;
	size_t cap;
}dm_builder;

typedef struct map_options{
	bool dry;
	unsigned*count;/* only count the files, for the selftest */
	const char*only;/* of what a scan finds, this file alone */
	/* For the selftest: what makes the disk of a file, and the boot menu's object, instead of the real ones. */
	int(*map)(const char*path);
	const char*menu;
}map_options;

typedef struct scan_dirent64{
	uint64_t ino;
	int64_t off;
	uint16_t reclen;
	uint8_t type;
	char name[];
}scan_dirent64;

static int load_fiemap(int fd,uint64_t file_size,file_extents*out){
	memset(out,0,sizeof(*out));
	size_t buf_sz=sizeof(struct fiemap)+FIEMAP_BATCH*sizeof(struct fiemap_extent);
	struct fiemap*fm=malloc(buf_sz);
	if(!fm)return ENOMEM;
	uint64_t pos=0;
	int r=0;
	while(pos<file_size){
		memset(fm,0,buf_sz);
		fm->fm_start=pos;
		fm->fm_length=file_size-pos;
		fm->fm_flags=FIEMAP_FLAG_SYNC;
		fm->fm_extent_count=FIEMAP_BATCH;
		if(ioctl(fd,FS_IOC_FIEMAP,fm)<0){r=errno;break;}
		if(!fm->fm_mapped_extents)break;
		bool saw_last=false;
		for(uint32_t i=0;i<fm->fm_mapped_extents;i++){
			const struct fiemap_extent*e=&fm->fm_extents[i];
			if(e->fe_flags&FIEMAP_REJECT_FLAGS){r=ENOTSUP;break;}
			if((e->fe_logical%SECTOR_SIZE)||(e->fe_physical%SECTOR_SIZE)||(e->fe_length%SECTOR_SIZE)){
				r=EINVAL;break;
			}
			if(out->count==out->cap){
				size_t ncap=out->cap?out->cap*2U:64U;
				struct fiemap_extent*n=realloc(out->items,ncap*sizeof(*n));
				if(!n){r=ENOMEM;break;}
				out->items=n;out->cap=ncap;
			}
			out->items[out->count++]=*e;
			pos=e->fe_logical+e->fe_length;
			if(e->fe_flags&FIEMAP_EXTENT_LAST)saw_last=true;
		}
		if(r||saw_last)break;
	}
	free(fm);
	if(r){free(out->items);memset(out,0,sizeof(*out));}
	return r;
}

/* The kernel takes a file target only if one extent holds all of it, so entries never span two. */
static int push_entry(dm_builder*b,uint64_t start,uint64_t length,uint64_t file_sector,
	const struct fiemap_extent*extent){
	bool is_zero=!extent;
	if(!length)return 0;
	if(b->count>0){
		dm_spec_entry*prev=&b->entries[b->count-1];
		if(prev->extent==extent&&prev->start+prev->length==start&&
		   (is_zero||prev->file_sector+prev->length==file_sector)){
			prev->length+=length;
			return 0;
		}
	}
	if(b->count>=MAX_DM_TARGETS)return E2BIG;
	if(b->count==b->cap){
		size_t ncap=b->cap?b->cap*2U:64U;
		dm_spec_entry*n=realloc(b->entries,ncap*sizeof(*n));
		if(!n)return ENOMEM;
		b->entries=n;b->cap=ncap;
	}
	b->entries[b->count++]=(dm_spec_entry){
		.start=start,.length=length,.file_sector=file_sector,.is_zero=is_zero,.extent=extent,
	};
	return 0;
}

static int map_block_cb(void*ctx,uint64_t virt_off,uint64_t file_off,uint64_t length,bool present){
	dm_builder*b=ctx;
	if((virt_off%SECTOR_SIZE)||(length%SECTOR_SIZE))return EINVAL;
	if(!present)return push_entry(b,virt_off/SECTOR_SIZE,length/SECTOR_SIZE,0,NULL);
	if(file_off%SECTOR_SIZE)return EINVAL;

	uint64_t cur_v=virt_off,cur_f=file_off,rem=length;
	for(size_t i=0;i<b->extents->count&&rem;i++){
		const struct fiemap_extent*e=&b->extents->items[i];
		uint64_t e_end=e->fe_logical+e->fe_length;
		if(e_end<=cur_f)continue;
		if(e->fe_logical>cur_f){
			uint64_t hole=e->fe_logical-cur_f;
			if(hole>rem)hole=rem;
			int r=push_entry(b,cur_v/SECTOR_SIZE,hole/SECTOR_SIZE,0,NULL);
			if(r)return r;
			cur_v+=hole;cur_f+=hole;rem-=hole;
			if(!rem)break;
		}
		uint64_t take=e_end-cur_f;
		if(take>rem)take=rem;
		int r=push_entry(b,cur_v/SECTOR_SIZE,take/SECTOR_SIZE,cur_f/SECTOR_SIZE,e);
		if(r)return r;
		cur_v+=take;cur_f+=take;rem-=take;
	}
	if(rem)return push_entry(b,cur_v/SECTOR_SIZE,rem/SECTOR_SIZE,0,NULL);
	return 0;
}

static void init_dm_header(struct dm_ioctl*io,size_t data_size,const char*name,uint32_t flags){
	memset(io,0,sizeof(*io));
	io->version[0]=DM_VERSION_MAJOR;
	io->version[1]=DM_VERSION_MINOR;
	io->version[2]=DM_VERSION_PATCHLEVEL;
	io->data_size=(uint32_t)data_size;
	io->data_start=sizeof(*io);
	io->flags=flags;
	if(name)snprintf(io->name,sizeof(io->name),"%s",name);
}

static size_t align8(size_t n){return (n+7U)&~7U;}

/* Always read-only: the blocks belong to the filesystem the file is on. */
static int dm_map_file(const char*label,int vhdx_fd,const dm_builder*b,
	char*dm_name_out,size_t dm_name_size){
	int ctl=open(DM_CTL_PATH,O_RDWR|O_CLOEXEC);
	if(ctl<0)return errno;

	struct dm_ioctl io;
	init_dm_header(&io,sizeof(io),label,DM_READONLY_FLAG);
	if(ioctl(ctl,DM_DEV_CREATE,&io)<0){
		int e=errno;close(ctl);return e;
	}

	char fd_path[64];
	snprintf(fd_path,sizeof(fd_path),"/proc/self/fd/%d",vhdx_fd);

	size_t payload_size=0;
	for(size_t i=0;i<b->count;i++){
		char params[128];
		int plen=b->entries[i].is_zero?0:
			snprintf(params,sizeof(params),"%s %llu",fd_path,(unsigned long long)b->entries[i].file_sector);
		payload_size+=align8(sizeof(struct dm_target_spec)+(size_t)plen+1U);
	}
	size_t total=sizeof(struct dm_ioctl)+payload_size;
	uint8_t*buf=calloc(1,total);
	if(!buf){
		init_dm_header(&io,sizeof(io),label,0);
		(void)ioctl(ctl,DM_DEV_REMOVE,&io);
		close(ctl);
		return ENOMEM;
	}
	struct dm_ioctl*load=(struct dm_ioctl*)buf;
	init_dm_header(load,total,label,DM_READONLY_FLAG);
	load->target_count=(uint32_t)b->count;
	size_t off=sizeof(*load);
	for(size_t i=0;i<b->count;i++){
		struct dm_target_spec*sp=(struct dm_target_spec*)(buf+off);
		sp->sector_start=b->entries[i].start;
		sp->length=b->entries[i].length;
		char*params=(char*)(sp+1);
		size_t plen=0;
		if(b->entries[i].is_zero){
			snprintf(sp->target_type,sizeof(sp->target_type),"zero");
			params[0]=0;plen=1;
		}else{
			snprintf(sp->target_type,sizeof(sp->target_type),"linear");
			plen=(size_t)snprintf(params,128,"%s %llu",fd_path,
				(unsigned long long)b->entries[i].file_sector)+1U;
		}
		size_t step=align8(sizeof(*sp)+plen);
		sp->next=(i+1U<b->count)?(uint32_t)step:0U;
		off+=step;
	}
	int r=0;
	if(ioctl(ctl,DM_TABLE_LOAD,load)<0)r=errno;
	free(buf);
	if(!r){
		init_dm_header(&io,sizeof(io),label,0);
		if(ioctl(ctl,DM_DEV_SUSPEND,&io)<0)r=errno;
		else if(dm_name_out)snprintf(dm_name_out,dm_name_size,"%s",io.name);
	}
	if(r){
		init_dm_header(&io,sizeof(io),label,0);
		(void)ioctl(ctl,DM_DEV_REMOVE,&io);
	}
	close(ctl);
	return r;
}

static bool resolve_mount_source(const char*path,char*dev_out,size_t dev_size){
	FILE*fp=fopen("/proc/mounts","r");
	if(!fp)return false;
	char line[512];
	size_t best=0;
	bool found=false;
	while(fgets(line,sizeof(line),fp)){
		char src[128],mnt[256],fstype[64],opts[128];
		if(sscanf(line,"%127s %255s %63s %127s",src,mnt,fstype,opts)!=4)continue;
		size_t mlen=strlen(mnt);
		if(mlen<best)continue;
		bool match=(mlen==1&&mnt[0]=='/')||
			(!strncmp(path,mnt,mlen)&&(path[mlen]=='/'||path[mlen]==0));
		if(match){
			const char*base=strrchr(src,'/');
			snprintf(dev_out,dev_size,"%s",base?base+1:src);
			best=mlen;
			found=true;
		}
	}
	fclose(fp);
	return found;
}

/* The logical sector size of the disk that the file system of path is on, 0 if it cannot be told. */
static uint32_t storage_sector(const char*path){
	char name[128],node[160];
	int size=0;
	if(!strncmp(path,ANDROID_DATA "/",sizeof(ANDROID_DATA)))snprintf(node,sizeof(node),"%s",USERDATA_VIEW);
	else if(resolve_mount_source(path,name,sizeof(name)))snprintf(node,sizeof(node),"/dev/%s",name);
	else return 0;
	int fd=open(node,O_RDONLY|O_CLOEXEC);
	if(fd<0)return 0;
	if(ioctl(fd,BLKSSZGET,&size)<0||size<0)size=0;
	close(fd);
	return (uint32_t)size;
}

/*
 * A vdisk has an instance as well, since its name is used again after it: the second line. Nobody starts from a disk
 * without its record, so it is there as a whole or the disk has to go: the caller sees to that.
 */
static int record_source(const char*disk,const char*path,int64_t instance){
	char dev[128]="vhdx",out_path[256],new_path[]=SOURCE_NEW "XXXXXX",line[RECORD_MAX];
	int n,r=0;
	(void)resolve_mount_source(path,dev,sizeof(dev));
	(void)mkdir(SOURCE_DIR,0755);
	n=snprintf(out_path,sizeof(out_path),"%s/%s",SOURCE_DIR,disk);
	if(n<0||(size_t)n>=sizeof(out_path))return ENAMETOOLONG;
	n=instance?snprintf(line,sizeof(line),"%s %s\ninstance %lld\n",dev,path,(long long)instance):
		snprintf(line,sizeof(line),"%s %s\n",dev,path);
	if(n<0||(size_t)n>=sizeof(line))return ENAMETOOLONG;
	int fd=mkostemp(new_path,O_CLOEXEC);
	if(fd<0)return errno;
	if(fchmod(fd,0644)<0)r=errno;
	for(size_t at=0;!r&&at<(size_t)n;){
		ssize_t wrote=write(fd,line+at,(size_t)n-at);
		if(wrote>0)at+=(size_t)wrote;
		else if(!wrote)r=EIO;
		else if(errno!=EINTR)r=errno;
	}
	if(close(fd)<0&&!r)r=errno;
	if(!r&&rename(new_path,out_path)<0)r=errno;
	if(r)(void)unlink(new_path);
	return r;
}

/* Whether the vdisk that has this name now is the one of the record. */
static bool same_vdisk(const char*disk,const char*record){
	ipcbus_result reply={.timeout_ms=10000};
	char path[sizeof(VDISK_OBJECT)+64U];
	int64_t instance=0;
	int bus=ipcbus_create();
	if(bus<0)return false;
	snprintf(path,sizeof(path),"%s/%.60s",VDISK_OBJECT,disk);
	if(ipcbus_read_property(bus,path,"Instance",&reply)>=0){
		if(!ipcbus_view_int(reply.value,&instance))instance=0;
		ipcbus_result_release(bus,&reply);
	}
	(void)ipcbus_destroy(bus);
	return instance>0&&!strncmp(record,"instance ",9)&&strtoll(record+9,NULL,10)==instance;
}

/* Whether the record of disk names path, and that disk is still there. */
static bool disk_maps(const char*disk,const char*path){
	char at[320],line[RECORD_MAX];
	struct stat st;
	snprintf(at,sizeof(at),"%s/%s",SOURCE_DIR,disk);
	int fd=open(at,O_RDONLY|O_CLOEXEC);
	if(fd<0)return false;
	ssize_t n=read(fd,line,sizeof(line)-1U);
	close(fd);
	if(n<=0)return false;
	line[n]=0;
	char*end=line+strcspn(line,"\n"),*rest=*end?end+1:end;
	*end=0;
	const char*source=strchr(line,' ');
	if(!source||strcmp(source+1,path))return false;
	if(!strncmp(disk,"vdisk",5)&&!same_vdisk(disk,rest))return false;
	snprintf(at,sizeof(at),"/dev/%s",disk);
	return !stat(at,&st)&&S_ISBLK(st.st_mode);
}

/* Whether an earlier scan already made a disk of path. */
static bool already_mapped(const char*path){
	int fd=open(SOURCE_DIR,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
	if(fd<0)return false;
	uint8_t*buf=malloc(4096U);
	bool found=false;
	ssize_t len;
	while(buf&&!found&&(len=getdents64(fd,buf,4096U))>0){
		for(ssize_t off=0;!found&&off<len;){
			const scan_dirent64*de=(const scan_dirent64*)(buf+off);
			if(!de->reclen)break;
			off+=de->reclen;
			if(de->name[0]!='.')found=disk_maps(de->name,path);
		}
	}
	free(buf);
	close(fd);
	return found;
}

static void derive_label(const char*path,char*out,size_t out_size){
	const char*base=strrchr(path,'/');
	base=base?base+1:path;
	size_t len=strlen(base);
	if(len>5&&!strcasecmp(base+len-5,".vhdx"))len-=5;
	if(len>=out_size)len=out_size-1;
	size_t j=0;
	for(size_t i=0;i<len;i++){
		unsigned char c=(unsigned char)base[i];
		out[j++]=(isalnum(c)||c=='-'||c=='_'||c=='.')?(char)c:'_';
	}
	out[j]=0;
	if(!out[0])snprintf(out,out_size,"vhdx");
}

static int detach_vdisk(int bus,int64_t instance,int64_t generation){
	ipcbus_result reply={.timeout_ms=10000};
	ipcbus_writer w;
	ipcbus_writer_init(&w,NULL,0);
	ipcbus_write_map_begin(&w);
	ipcbus_write_key(&w,"instance");ipcbus_write_int(&w,instance);
	ipcbus_write_key(&w,"generation");ipcbus_write_int(&w,generation);
	ipcbus_write_map_end(&w);
	int r=ipcbus_call_method_writer(bus,VDISK_OBJECT,"Detach",&w,&reply)<0?errno:-reply.status;
	ipcbus_result_release(bus,&reply);
	ipcbus_writer_fini(&w);
	return r;
}

static int remove_dm(const char*label){
	struct dm_ioctl io;
	int ctl=open(DM_CTL_PATH,O_RDWR|O_CLOEXEC);
	if(ctl<0)return errno;
	init_dm_header(&io,sizeof(io),label,0);
	int r=ioctl(ctl,DM_DEV_REMOVE,&io)<0?errno:0;
	close(ctl);
	return r;
}

/* Whoever looks for partitions or filesystems on a new disk has it open for a moment. instance 0: name is a dm label. */
static void undo_disk(int bus,const char*name,int64_t instance,int64_t generation){
	int r=EBUSY;
	for(unsigned i=0;i<UNDO_TRIES&&r==EBUSY;i++){
		if(i){
			struct timespec t={0,100000000};
			nanosleep(&t,NULL);
		}
		r=instance?detach_vdisk(bus,instance,generation):remove_dm(name);
	}
	if(r)fprintf(stderr,"vhdmap: ERROR: /dev/%s could not be removed again: %s; do not start from it\n",name,strerror(r));
}

/* Why no vdisk may be made now, NULL when it may. */
static const char*write_refusal(int bus){
	bool on=false;
	int r=follow_query(bus,FOLLOW_NEXT_OS_WRITE,&on);
	if(r){
		fprintf(stderr,"vhdmap: ask for next-os-write: %s\n",strerror(r));
		return "next-os-write has to be off, and whether it is is not known";
	}
	return on?"next-os-write has to be off to start from it":NULL;
}

/* Makes a read-only disk of the file and those it differs from, which the kernel looks for next to it. */
static int create_vdisk(int bus,int fd,char*name,size_t size,int64_t*instance,int64_t*generation){
	ipcbus_result reply={.timeout_ms=60000};
	ipcbus_writer w;
	const char*device;
	ipcbus_writer_init(&w,NULL,0);
	ipcbus_write_map_begin(&w);
	ipcbus_write_key(&w,"backing");ipcbus_write_fd(&w,fd);
	ipcbus_write_key(&w,"format");ipcbus_write_string(&w,"vhdx");
	ipcbus_write_key(&w,"read_only");ipcbus_write_bool(&w,true);
	ipcbus_write_key(&w,"partscan");ipcbus_write_bool(&w,true);
	ipcbus_write_map_end(&w);
	int r=ipcbus_call_method_writer(bus,VDISK_OBJECT,"Create",&w,&reply)<0?errno:-reply.status;
	if(!r){
		if(!(device=ipcbus_view_string(ipcbus_view_get(reply.value,"device"),NULL))||
			!ipcbus_view_int(ipcbus_view_get(reply.value,"instance"),instance)||
			!ipcbus_view_int(ipcbus_view_get(reply.value,"generation"),generation))r=EPROTO;
		else snprintf(name,size,"%s",device);
	}
	ipcbus_result_release(bus,&reply);
	ipcbus_writer_fini(&w);
	return r;
}

/*
 * bootmgrd looks when a disk comes, which is before its record is there, and passes over one that has none.
 * It may wait for a scan to end before it starts, so this neither has it started nor waits for it. Where nobody serves
 * the method the record is there before bootmgrd is: it makes the method first, and looks at the disks after that.
 */
static void menu_look_again(const char*object,const char*path){
	struct ipcbus_call_args call={.path=(uintptr_t)object,.name=(uintptr_t)"Rescan",
		.flags=IPCBUS_CALL_NOREPLY|IPCBUS_CALL_NO_ACTIVATE};
	int bus=ipcbus_create(),r=bus<0||ipcbus_sys_call(bus,&call)<0?errno:0;
	if(bus>=0)(void)ipcbus_destroy(bus);
	if(r&&r!=ENOENT)fprintf(stderr,"vhdmap: %s may be missing in the boot menu: %s\n",path,strerror(r));
}

/* reason: what it is about the file that only the kernel can read it */
static int map_vdisk(const char*path,int fd,const char*reason,const map_options*opt){
	char name[64];
	int64_t instance=0,generation=0;
	const char*why;
	int r,unrecorded=0;
	if(strchr(path,'\n')){
		fprintf(stderr,"vhdmap: a file with a line break in its name is not mapped\n");
		return 1;
	}
	if(opt&&opt->dry){
		printf("vhdmap: dry-run %s: it %s\n",path,reason);
		return 0;
	}
	int bus=ipcbus_create();
	if(bus<0){
		fprintf(stderr,"vhdmap: %s: ipcbus: %s\n",path,strerror(errno));
		return 1;
	}
	/* The next OS may then write to the blocks that mapped disks have now, but this one gets new ones. */
	why=write_refusal(bus);
	r=why?0:create_vdisk(bus,fd,name,sizeof(name),&instance,&generation);
	/* The option may have gone on meanwhile. One of both sees the other: with the disk there it is refused. */
	if(!why&&!r&&((why=write_refusal(bus))||(unrecorded=record_source(name,path,instance))))
		undo_disk(bus,name,instance,generation);
	(void)ipcbus_destroy(bus);
	if(why){
		fprintf(stderr,"vhdmap: %s: it %s, so %s\n",path,reason,why);
		return 1;
	}
	if(r){
		fprintf(stderr,"vhdmap: %s: vdisk create failed: %s\n",path,
			r==ESTALE?"the disk it differs from was changed since":r==ENOENT?"the disk it differs from is not next to it":strerror(r));
		return 1;
	}
	if(unrecorded){
		fprintf(stderr,"vhdmap: %s: its record could not be written: %s\n",path,strerror(unrecorded));
		return 1;
	}
	printf("created /dev/%s\n",name);
	return 0;
}

static int map_one_vhdx(const char*path,const char*label_arg,const map_options*opt){
	int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
	if(fd<0){perror(path);return 1;}
	struct stat st;
	if(fstat(fd,&st)<0||!S_ISREG(st.st_mode)||st.st_size<=0){
		fprintf(stderr,"vhdmap: %s: not a regular non-empty file\n",path);
		close(fd);return 1;
	}
	vhdx_info info;
	int r=vhdx_open(fd,(uint64_t)st.st_size,&info);
	if(r==ENOTSUP&&(info.has_log||info.has_parent)){
		r=map_vdisk(path,fd,info.has_log?"was not closed":"differs from another disk",opt);
		close(fd);return r;
	}
	if(r){
		fprintf(stderr,"vhdmap: %s: invalid VHDX: %s\n",path,strerror(r));
		close(fd);return 1;
	}
	/* The mapped disk has the sectors of the storage, and its partition table is found by counting them. */
	uint32_t sector=storage_sector(path);
	if(sector&&sector!=info.sector_size){
		fprintf(stderr,"vhdmap: %s: it has %u-byte sectors, but the storage has %u-byte ones; "
			"make the disk with %u-byte sectors\n",path,info.sector_size,sector,sector);
		close(fd);return 1;
	}
	file_extents ext;
	r=load_fiemap(fd,(uint64_t)st.st_size,&ext);
	if(r){
		fprintf(stderr,"vhdmap: %s: FIEMAP rejected: %s\n",path,strerror(r));
		close(fd);return 1;
	}
	dm_builder b={.extents=&ext};
	r=vhdx_for_each_block(fd,&info,map_block_cb,&b);
	free(ext.items); /* the entries only compared these pointers */
	if(r==E2BIG){
		free(b.entries);
		r=map_vdisk(path,fd,"is in too many pieces",opt);
		close(fd);return r;
	}
	if(r){
		fprintf(stderr,"vhdmap: %s: block map failed: %s\n",path,strerror(r));
		free(b.entries);close(fd);return 1;
	}
	char label[DM_NAME_LEN];
	if(label_arg&&label_arg[0])snprintf(label,sizeof(label),"%s",label_arg);
	else derive_label(path,label,sizeof(label));

	if(opt&&opt->dry){
		printf("vhdmap: dry-run %s -> %s (%zu targets, %llu MiB)\n",
			path,label,b.count,(unsigned long long)(info.disk_size>>20));
		free(b.entries);close(fd);return 0;
	}

	char dm_name[DM_NAME_LEN]={0};
	r=dm_map_file(label,fd,&b,dm_name,sizeof(dm_name));
	free(b.entries);
	close(fd);
	if(r){
		fprintf(stderr,"vhdmap: %s: dm create failed: %s\n",path,strerror(r));
		return 1;
	}
	if((r=record_source(dm_name,path,0))){
		undo_disk(-1,label,0,0);
		fprintf(stderr,"vhdmap: %s: its record could not be written: %s\n",path,strerror(r));
		return 1;
	}
	printf("created /dev/%s (%s)\n",dm_name,label);
	return 0;
}

/*
 * Two scans must not make a disk of the same file, so one file at a time. The lock is let go in between, as whoever
 * starts the boot menu waits for one certain file only, and before the menu is told.
 */
static void map_found(const char*path,const map_options*opt,unsigned*mapped,unsigned*failed){
	int lock=-1,r=1;
	if(!opt->dry){
		if(already_mapped(path))return;
		lock=open(SCAN_LOCK,O_RDWR|O_CREAT|O_CLOEXEC,0600);
		if(lock<0||flock(lock,LOCK_EX)<0){
			perror(SCAN_LOCK);
			goto out;
		}
		if(already_mapped(path)){
			close(lock);
			return;
		}
	}
	printf("vhdmap: %s\n",path);
	r=opt->map?opt->map(path):map_one_vhdx(path,NULL,opt);
	out:
	if(lock>=0)close(lock);
	if(r)(*failed)++;
	else{
		(*mapped)++;
		if(!opt->dry)menu_look_again(opt->menu?opt->menu:BOOTMGR_OBJECT,path);
	}
}

static void scan_dir_tree(const char*dir,unsigned depth,const map_options*opt,
	unsigned*mapped,unsigned*failed){
	int fd=open(dir,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
	if(fd<0)return;
	uint8_t*buf=malloc(4096U);
	if(!buf){close(fd);return;}
	ssize_t len;
	while((len=getdents64(fd,buf,4096U))>0){
		for(ssize_t off=0;off<len;){
			scan_dirent64*de=(scan_dirent64*)(buf+off);
			if(!de->reclen)break;
			off+=de->reclen;
			if(!strcmp(de->name,".")||!strcmp(de->name,".."))continue;
			char child[512];
			int n=snprintf(child,sizeof(child),"%s%s%s",dir,
				dir[0]&&dir[strlen(dir)-1]=='/'?"":"/",de->name);
			if(n<0||(size_t)n>=sizeof(child))continue;
			struct stat st;
			if(lstat(child,&st)<0)continue;
			if(S_ISDIR(st.st_mode)){
				if(depth)scan_dir_tree(child,depth-1,opt,mapped,failed);
			}else if(S_ISREG(st.st_mode)){
				size_t nlen=strlen(de->name);
				if(nlen<=5||strncasecmp(de->name+nlen-5,".vhdx",5))continue;
				if(opt->only&&strcmp(child,opt->only))continue;
				if(opt->count)(*opt->count)++;
				else map_found(child,opt,mapped,failed);
			}
		}
	}
	free(buf);
	close(fd);
}

/* A volume: depth levels of it, and the folder that the AuxOS app keeps disks in. */
static void scan_volume(const char*dir,unsigned depth,const map_options*opt,
	unsigned*mapped,unsigned*failed){
	char path[512];
	struct stat st;
	const char*slash=dir[0]&&dir[strlen(dir)-1]=='/'?"":"/";
	scan_dir_tree(dir,depth,opt,mapped,failed);
	if(depth>=2)return;/* that was among them */
	/* Like in the tree, no symlink is followed on the way. */
	static const char*const way[]={"auxos","auxos/disks"};
	for(size_t i=0;i<sizeof(way)/sizeof(*way);i++){
		int n=snprintf(path,sizeof(path),"%s%s%s",dir,slash,way[i]);
		if(n<0||(size_t)n>=sizeof(path)||lstat(path,&st)<0||!S_ISDIR(st.st_mode))return;
	}
	scan_dir_tree(path,0,opt,mapped,failed);
}

static bool mount_has_ro(const char*opts){
	const char*p=opts;
	while(p&&*p){
		const char*c=strchr(p,',');
		size_t l=c?(size_t)(c-p):strlen(p);
		if(l==2&&!memcmp(p,"ro",2))return true;
		p=c?c+1:NULL;
	}
	return false;
}

static bool wait_mount_ready(const char*dir,unsigned seconds){
	for(unsigned tick=0;;tick++){
		char dev[128];
		bool mnt_ok=!dir||!strcmp(dir,"/")||resolve_mount_source(dir,dev,sizeof(dev));
		if(mnt_ok){
			if(!dir||strcmp(dir,ANDROID_DATA))return true;
			struct stat st;
			if(!stat(USERDATA_VIEW,&st)&&S_ISBLK(st.st_mode))return true;
		}
		if(tick>=seconds*10U)return false;
		struct timespec t={0,100000000};
		nanosleep(&t,NULL);
	}
}

static int scan_mounts(const char*dir,unsigned depth,const map_options*opt){
	unsigned mapped=0,failed=0;
	if(dir&&dir[0]&&strcmp(dir,"/")){
		scan_volume(dir,depth,opt,&mapped,&failed);
		printf("vhdmap: %u mapped, %u failed\n",mapped,failed);
		return failed?1:0;
	}
	FILE*fp=fopen("/proc/mounts","r");
	if(!fp){perror("/proc/mounts");return 1;}
	char line[512];
	while(fgets(line,sizeof(line),fp)){
		char src[128],mnt[256],fstype[64],opts[128];
		if(sscanf(line,"%127s %255s %63s %127s",src,mnt,fstype,opts)!=4)continue;
		if(strcmp(fstype,"f2fs")&&strcmp(fstype,"android_data"))continue;
		if(!mount_has_ro(opts))continue;
		scan_volume(mnt,depth,opt,&mapped,&failed);
	}
	fclose(fp);
	printf("vhdmap: %u mapped, %u failed\n",mapped,failed);
	return failed?1:0;
}

/* The kernel command line, or NULL; to be freed. */
static char*read_cmdline(void){
	char*line=malloc(8192U);
	if(!line)return NULL;
	int fd=open("/proc/cmdline",O_RDONLY|O_CLOEXEC);
	ssize_t n=fd<0?-1:read(fd,line,8191U);
	if(fd>=0)close(fd);
	if(n<=0){free(line);return NULL;}
	line[n]=0;
	return line;
}

static int hex_digit(char c){
	return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:c>='A'&&c<='F'?c-'A'+10:-1;
}

/*
 * The image that the boot menu starts by default, below dir: the menu's bootmenu.default=file:PATH, with %XX for what is
 * not plain. It only says which of the files found comes first, so any other PATH is just none of them.
 */
static bool default_image(const char*line,const char*dir,char*out,size_t size){
	static const char key[]="bootmenu.default=",file[]="file:/";
	size_t used=strlen(dir);
	const char*at=line;
	while(strncmp(at,key,sizeof(key)-1U)){
		at+=strcspn(at," \t\n");
		at+=strspn(at," \t\n");
		if(!*at)return false;
	}
	at+=sizeof(key)-1U;
	if(strncmp(at,file,sizeof(file)-1U)||used>=size)return false;
	memcpy(out,dir,used);
	for(at+=sizeof(file)-2U;*at&&!strchr(" \t\n",*at);at++){
		int value=(unsigned char)*at;
		if(value=='%'){
			int high=hex_digit(at[1]),low=high<0?-1:hex_digit(at[2]);
			if(low<0)return false;
			value=high<<4|low;
			at+=2;
		}
		if(!value||used+1U>=size)return false;
		out[used++]=(char)value;
	}
	out[used]=0;
	return true;
}

/* Whether the boot menu starts a disk image by default, and it is there: what a scan of dir finds as image. */
static bool default_there(const char*dir,char*image,size_t size){
	struct stat st;
	char*line=read_cmdline();
	bool there=line&&default_image(line,dir,image,size)&&!lstat(image,&st)&&S_ISREG(st.st_mode);
	free(line);
	return there;
}

/*
 * For the service: whatever VHDX files the userdata mounted now has. The one that the menu starts by default comes first
 * here, too: vhdmap --first, which bootmgrd waits for, may be waiting for the file that this has begun with.
 */
static void scan_android_data(void){
	char image[512];
	map_options opt={0};
	if(wait_mount_ready(ANDROID_DATA,0)){
		if(default_there(ANDROID_DATA,image,sizeof(image))){
			opt.only=image;
			(void)scan_mounts(ANDROID_DATA,1,&opt);
			opt.only=NULL;
		}
		(void)scan_mounts(ANDROID_DATA,1,&opt);
	}
	(void)fflush(stdout);
}

/* Whether word is one of the kernel command line's words. */
static bool cmdline_has(const char*word){
	char*line=read_cmdline();
	bool found=false;
	if(!line)return false;
	char*save=NULL;
	for(char*at=strtok_r(line," \t\n",&save);at&&!found;at=strtok_r(NULL," \t\n",&save))
		found=!strcmp(at,word);
	free(line);
	return found;
}

#ifdef VHDMAP_SELFTEST
/* What a scan like the one at boot finds below dir, of only alone unless NULL; -1 if it fails. */
static int scan_count_only(const char*dir,unsigned depth,const char*only){
	unsigned count=0,mapped=0,failed=0;
	const map_options opt={.dry=true,.count=&count,.only=only};
	scan_volume(dir,depth,&opt,&mapped,&failed);
	return mapped||failed?-1:(int)count;
}

static int scan_count(const char*dir,unsigned depth){
	return scan_count_only(dir,depth,NULL);
}

/* The image that line names below /d is path, or none for NULL. */
static bool image_is(const char*line,const char*path){
	char image[32];
	bool found=default_image(line,"/d",image,sizeof(image));
	return path?found&&!strcmp(image,path):!found;
}

static bool touch(const char*path){
	int fd=open(path,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
	return fd>=0&&!close(fd);
}

/* Whether a record that did not get to its place is left. */
static bool record_left(void){
	static const char start[]="vhdmap.new.";
	uint8_t*buf=malloc(4096U);
	int fd=open("/run",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
	bool left=!buf||fd<0;
	ssize_t len;
	while(!left&&(len=getdents64(fd,buf,4096U))>0)for(ssize_t off=0;off<len;){
		const scan_dirent64*de=(const scan_dirent64*)(buf+off);
		if(!de->reclen)break;
		off+=de->reclen;
		if(!strncmp(de->name,start,sizeof(start)-1U))left=true;
	}
	if(fd>=0)close(fd);
	free(buf);
	return left;
}

/* A record is whole or not there. */
static int record_selftest(void){
	static const char disk[]="vhdmap-selftest",at[]=SOURCE_DIR "/vhdmap-selftest";
	char longer[1024],line[256]={0};
	memset(longer,'x',sizeof(longer)-1U);
	longer[0]='/';longer[sizeof(longer)-1U]=0;
	bool good=record_source(disk,longer,7)==ENAMETOOLONG&&access(at,F_OK)<0&&!record_left();
	good=good&&!record_source(disk,"/a disk.vhdx",7)&&!record_left();
	int fd=open(at,O_RDONLY|O_CLOEXEC);
	good=good&&fd>=0&&read(fd,line,sizeof(line)-1U)>0&&strstr(line," /a disk.vhdx\ninstance 7\n");
	if(fd>=0)close(fd);
	(void)unlink(at);
	/* Where a folder is in its place, it cannot be put there. */
	good=good&&!mkdir(at,0700)&&record_source(disk,"/a disk.vhdx",7)&&!record_left();
	(void)rmdir(at);
	printf("%s: the record of a disk is whole or not there\n",good?"ok":"FAIL");
	return good?0:1;
}

/* Every other block of a disk is there, each behind the one before: as many pieces as blocks. */
static int pieces_selftest(void){
	struct fiemap_extent all={.fe_physical=1ULL<<30,.fe_length=(MAX_DM_TARGETS+8ULL)<<20};
	const file_extents extents={.items=&all,.count=1,.cap=1};
	dm_builder b={.extents=&extents};
	uint64_t block=0,whole;
	int r=0;
	while(!r&&block<MAX_DM_TARGETS+8U){
		r=map_block_cb(&b,block<<20,(block/2U)<<20,1ULL<<20,!(block&1U));
		if(!r)block++;
	}
	bool full=r==E2BIG&&block==MAX_DM_TARGETS&&b.count==MAX_DM_TARGETS;
	free(b.entries);
	b=(dm_builder){.extents=&extents};
	for(r=0,block=0;!r&&block<MAX_DM_TARGETS+8U;block++)r=map_block_cb(&b,block<<20,block<<20,1ULL<<20,true);
	whole=b.count?b.entries[0].length:0;
	bool one=!r&&b.count==1&&whole==(MAX_DM_TARGETS+8ULL)<<11;
	free(b.entries);
	printf("%s: a disk in too many pieces is for the kernel, one in a single piece is not\n",full&&one?"ok":"FAIL");
	return full&&one?0:1;
}

#define MENU_TEST "/ktest/vhdmap/bootmgr"
static unsigned menu_told;

static int32_t on_menu_told(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	(void)bus,(void)call,(void)message,(void)userdata;
	menu_told++;
	return 0;
}

/* Like bootmgrd, which is started after vhdmap --first and so after a scan that this one waits for. */
static void on_menu_wanted(int bus,int sub,const ipcbus_message*message,void*userdata){
	(void)sub,(void)userdata;
	if(message->type!=IPCBUS_MSG_ACTIVATE)return;
	int lock=open(SCAN_LOCK,O_RDWR|O_CREAT|O_CLOEXEC,0600);
	if(lock>=0&&!flock(lock,LOCK_EX)&&!ipcbus_set_mode(bus,0700))
		(void)ipcbus_create_method(bus,MENU_TEST,"Rescan",on_menu_told,NULL);
	if(lock>=0)close(lock);
}

static int menu_wanted_child(int ready){
	int bus=ipcbus_create();
	if(bus<0||ipcbus_activator(bus,"/ktest/vhdmap",on_menu_wanted,NULL)<0||write(ready,"",1)!=1)return 1;
	while(ipcbus_poll(bus,-1)>=0||errno==EINTR);
	return 1;
}

static int map_nothing(const char*path){
	(void)path;
	return 0;
}

static int menu_selftest(void){
	static const map_options opt={.map=map_nothing,.menu=MENU_TEST};
	char root[]="/tmp/vhdmap-menu-XXXXXX",path[64],byte;
	struct timespec from,to;
	int ready[2]={-1,-1},bus=-1;
	bool good=mkdtemp(root)&&!pipe(ready);
	for(unsigned i=0;good&&i<2;i++){
		snprintf(path,sizeof(path),"%s/%u.vhdx",root,i);
		good=touch(path);
	}
	pid_t child=good?fork():-1;
	if(!child)_exit(menu_wanted_child(ready[1]));
	if(ready[1]>=0)close(ready[1]);
	good=good&&child>0&&read(ready[0],&byte,1)==1;
	if(ready[0]>=0)close(ready[0]);
	(void)clock_gettime(CLOCK_MONOTONIC,&from);
	good=good&&!scan_mounts(root,0,&opt);
	(void)clock_gettime(CLOCK_MONOTONIC,&to);
	good=good&&to.tv_sec-from.tv_sec<5;
	printf("%s: a scan does not wait for a boot menu that waits for a scan (%lld s)\n",good?"ok":"FAIL",
		(long long)(to.tv_sec-from.tv_sec));
	if(child>0){
		(void)kill(child,SIGKILL);
		(void)waitpid(child,NULL,0);
	}
	menu_told=0;
	bool told=(bus=ipcbus_create())>=0&&!ipcbus_set_mode(bus,0700)&&
		ipcbus_create_method(bus,MENU_TEST,"Rescan",on_menu_told,NULL)>=0&&!scan_mounts(root,0,&opt);
	for(unsigned i=0;told&&menu_told<2&&i<50;i++)(void)ipcbus_poll(bus,100);
	told=told&&menu_told==2;
	printf("%s: a boot menu that is there is told of each disk\n",told?"ok":"FAIL");
	if(bus>=0)(void)ipcbus_destroy(bus);
	for(unsigned i=0;i<2;i++){
		snprintf(path,sizeof(path),"%s/%u.vhdx",root,i);
		(void)unlink(path);
	}
	(void)rmdir(root);
	return good&&told?0:1;
}

static int scan_selftest(void){
	char root[]="/tmp/vhdmap-scan-XXXXXX";
	unsigned passed=0,failed=0;
	#define check(cond,what)do{if(cond)passed++;else{failed++;printf("FAIL: %s\n",what);}}while(0)
	if(!mkdtemp(root)||chdir(root)){perror(root);return 1;}
	check(scan_count(root,1)==0,"no auxos folder is no failure");
	check(touch("auxos")&&scan_count(root,1)==0,"a file named auxos is no failure");
	check(!unlink("auxos")&&!mkdir("auxos",0700)&&scan_count(root,1)==0,"no disks folder is no failure");
	check(touch("auxos/disks")&&scan_count(root,1)==0,"a file named disks is no failure");
	check(!unlink("auxos/disks")&&!mkdir("auxos/disks",0700)&&touch("auxos/disks/a.vhdx")&&touch("auxos/disks/a.txt"),"make a disk");
	check(scan_count(root,1)==1,"the scan at boot finds it once");
	check(scan_count(root,2)==1&&scan_count(root,3)==1,"a deeper scan finds it once");
	check(!mkdir("auxos/disks/old",0700)&&touch("auxos/disks/old/b.vhdx")&&scan_count(root,1)==1,"nothing below the folder");
	check(!mkdir("other",0700)&&touch("other/c.vhdx")&&touch("d.vhdx")&&scan_count(root,1)==3,"the old places as before");
	char only[64];
	snprintf(only,sizeof(only),"%s/auxos/disks/a.vhdx",root);
	check(scan_count_only(root,1,only)==1,"one file alone");
	snprintf(only,sizeof(only),"%s/auxos/disks/old/b.vhdx",root);
	check(scan_count_only(root,1,only)==0,"but none that the scan does not find");
	check(image_is("quiet bootmenu.default=file:/auxos/a%20b.vhdx x=1","/d/auxos/a b.vhdx")&&
		image_is("bootmenu.default=file:/a.vhdx\n","/d/a.vhdx"),"the default image of the boot menu");
	check(image_is("",NULL)&&image_is("quiet",NULL)&&image_is("bootmenu.default=partuuid:1 bootmenu.default=file:/a",NULL)&&
		image_is("bootmenu.default=file:a",NULL)&&image_is("bootmenu.default=file:/a%2",NULL)&&
		image_is("bootmenu.default=file:/a%00",NULL)&&image_is("xbootmenu.default=file:/a",NULL)&&
		image_is("bootmenu.default=file:/a-name-longer-than-the-room-there-is",NULL),"no default image");
	check(!rename("auxos/disks","away")&&!symlink("../away","auxos/disks")&&scan_count(root,1)==3,
		"disks as a symlink is not followed");/* away/a.vhdx, other/c.vhdx, d.vhdx */
	check(!unlink("auxos/disks")&&!rename("away","auxos/disks")&&!mkdir("deep",0700)&&!rename("auxos","deep/auxos")&&
		!symlink("deep/auxos","auxos")&&scan_count(root,1)==2,"auxos as a symlink is not followed");
	#undef check
	static const char*const files[]={"deep/auxos/disks/old/b.vhdx","deep/auxos/disks/a.vhdx","deep/auxos/disks/a.txt",
		"other/c.vhdx","d.vhdx","auxos"};
	static const char*const dirs[]={"deep/auxos/disks/old","deep/auxos/disks","deep/auxos","deep","other"};
	for(size_t i=0;i<sizeof(files)/sizeof(*files);i++)(void)unlink(files[i]);
	for(size_t i=0;i<sizeof(dirs)/sizeof(*dirs);i++)(void)rmdir(dirs[i]);
	(void)chdir("/");
	(void)rmdir(root);
	printf("scan selftest done: %u passed, %u failed\n",passed,failed);
	return failed?1:0;
}
#endif

static void usage(void){
	puts("Usage: vhdmap [OPTION]... FILE");
	puts("       vhdmap --scan[=DIR] [--depth N] [OPTION]...");
	puts("  -s, --scan[=DIR]  scan read-only f2fs mounts or DIR for *.vhdx, and auxos/disks there");
	puts("  -d, --depth N     directory levels below DIR to scan (default 2)");
	puts("  -W, --wait N      wait up to N seconds for DIR mount on FBE boots");
	puts("  -n, --dry-run     parse VHDX and FIEMAP without creating dm device");
	puts("  -l, --label NAME  dm device name (default: file basename)");
	puts("  -b, --boot        do nothing if " BOOT_SWITCH "=0 or the vhdx-scan setting is off");
	puts("  -F, --first       of a scan, only what the boot menu starts by default, if that is a file there");
	puts("  -f, --follow      stay, apply the /storage/android-data settings and map as they say");
#ifdef VHDMAP_SELFTEST
	puts("  --selftest        run the built-in selftests of the VHDX parser and the scan");
#endif
	puts("  -h, --help        show this help");
}

int main(int argc,char**argv){
	static const struct option options[]={
		{"scan",optional_argument,NULL,'s'},
		{"depth",required_argument,NULL,'d'},
		{"wait",required_argument,NULL,'W'},
		{"dry-run",no_argument,NULL,'n'},
		{"label",required_argument,NULL,'l'},
		{"boot",no_argument,NULL,'b'},
		{"first",no_argument,NULL,'F'},
		{"follow",no_argument,NULL,'f'},
#ifdef VHDMAP_SELFTEST
		{"selftest",no_argument,NULL,'T'},
#endif
		{"help",no_argument,NULL,'h'},
		{NULL,0,NULL,0},
	};
	map_options opt={0};
	const char*label=NULL,*scan_dir=NULL;
	unsigned depth=SCAN_DEFAULT_DEPTH,wait_sec=0;
	bool boot=false,first=false;
	int c;
	while((c=getopt_long(argc,argv,"s::d:W:nl:bFfh",options,NULL))!=-1)switch(c){
		case 's':scan_dir=optarg?optarg:"/";break;
		case 'd':depth=(unsigned)strtoul(optarg,NULL,0);break;
		case 'W':wait_sec=(unsigned)strtoul(optarg,NULL,0);break;
		case 'n':opt.dry=true;break;
		case 'l':label=optarg;break;
		case 'b':boot=true;break;
		case 'F':first=true;break;
		/* Without the FBE view there is no userdata object to follow. */
		case 'f':return cmdline_has(FBE_SWITCH)?follow_run(scan_android_data):0;
#ifdef VHDMAP_SELFTEST
		case 'T':{int parser=vhdx_selftest(),pieces=pieces_selftest()|record_selftest()|menu_selftest();return scan_selftest()||parser||pieces;}
#endif
		case 'h':usage();return 0;
		default:usage();return 2;
	}
	if(scan_dir){
		if(argc!=optind){usage();return 2;}
		if(boot&&(cmdline_has(BOOT_SWITCH "=0")||
			(!cmdline_has(BOOT_SWITCH "=1")&&!follow_scan_setting())))return 0;
		if(wait_sec){
			if(!cmdline_has(FBE_SWITCH)){printf("vhdmap: FBE view not expected on this boot\n");return 0;}
			if(!wait_mount_ready(scan_dir,wait_sec)){printf("vhdmap: %s not mounted after %u s\n",scan_dir,wait_sec);return 0;}
		}
		char image[512];
		if(first&&default_there(scan_dir,image,sizeof(image)))opt.only=image;
		return scan_mounts(scan_dir,depth,&opt);
	}
	if(argc-optind!=1){usage();return 2;}
	int r=map_one_vhdx(argv[optind],label,&opt);
	if(!r&&!opt.dry)menu_look_again(BOOTMGR_OBJECT,argv[optind]);
	return r;
}
