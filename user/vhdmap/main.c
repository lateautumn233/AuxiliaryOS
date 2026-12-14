/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * vhdmap: expose a VHDX that lives in a file on an f2fs volume as a block
 * device, without going through any file system driver.
 *
 * The file's extents and the VHDX BAT (read with ~/winf2fs bootdisk.c) give,
 * for every run of the virtual disk, either a contiguous range of the volume
 * or a hole. Those runs become a linear/zero table for /dev/mapper-control,
 * whose device is scanned for partitions, so the virtual disk's ESP and NTFS
 * volumes appear as ordinary block devices (and to the EFI block provider).
 */

#include<errno.h>
#include<fcntl.h>
#include<getopt.h>
#include<stdint.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>
#include<sys/ioctl.h>
#include<linux/aux-dm.h>
#include"bootdisk.h"

typedef struct volume{int fd;uint64_t bytes;}volume;

static int volume_read(void*ctx,f2fs_u64 offset,void*buf,f2fs_u32 len){
	volume*v=ctx;
	if(offset>v->bytes||len>v->bytes-offset)return F2FS_EIO;
	return pread(v->fd,buf,len,(off_t)offset)==(ssize_t)len?F2FS_OK:F2FS_EIO;
}

static void*volume_alloc(void*ctx,f2fs_u32 size){(void)ctx;return malloc(size);}
static void volume_free(void*ctx,void*ptr){(void)ctx;free(ptr);}

typedef struct table{aux_dm_target*entries;size_t count,capacity;}table;

static int table_add(table*t,uint32_t type,uint64_t start,uint64_t length,uint64_t offset){
	if(t->count){
		aux_dm_target*last=&t->entries[t->count-1];
		if(last->type==type&&last->start+last->length==start&&
		   (type==AUX_DM_TARGET_ZERO||last->offset+last->length==offset)){
			last->length+=length;
			return 0;
		}
	}
	if(t->count==t->capacity){
		size_t capacity=t->capacity?t->capacity*2:256;
		aux_dm_target*entries=realloc(t->entries,capacity*sizeof(*entries));
		if(!entries)return ENOMEM;
		t->entries=entries,t->capacity=capacity;
	}
	t->entries[t->count++]=(aux_dm_target){.start=start,.length=length,.offset=offset,.type=type};
	return 0;
}

static int build(struct bootdisk*bd,table*t){
	for(uint64_t at=0;at<bd->disk_size;){
		uint64_t dev,run;
		int err=bootdisk_map(bd,at,bd->disk_size-at,&dev,&run);
		if(err){
			fprintf(stderr,"vhdmap: map at %llu: %s\n",(unsigned long long)at,bootdisk_strerror(err));
			return EIO;
		}
		if(run%512||(dev!=BOOTDISK_HOLE&&dev%512)){
			fprintf(stderr,"vhdmap: run at %llu not sector aligned\n",(unsigned long long)at);
			return EINVAL;
		}
		int r=dev==BOOTDISK_HOLE?
			table_add(t,AUX_DM_TARGET_ZERO,at/512,run/512,0):
			table_add(t,AUX_DM_TARGET_LINEAR,at/512,run/512,dev/512);
		if(r)return r;
		at+=run;
	}
	return 0;
}

/* Compare the mapped device with bootdisk_read() (the reference reader) at spread offsets. */
static int verify(struct bootdisk*bd,const char*path,unsigned samples){
	int fd=open(path,O_RDONLY);
	if(fd<0){perror(path);return 1;}
	const uint32_t len=64*1024;
	uint8_t*a=malloc(len),*b=malloc(len);
	int bad=0;
	for(unsigned i=0;a&&b&&i<samples;i++){
		uint64_t at=(bd->disk_size/samples)*i;
		at-=at%len;
		if(at+len>bd->disk_size)break;
		int err=bootdisk_read(bd,at,a,len);
		ssize_t got=pread(fd,b,len,(off_t)at);
		if(err||got!=(ssize_t)len||memcmp(a,b,len)){
			printf("verify: mismatch at %llu (read %d, got %zd)\n",(unsigned long long)at,err,got);
			bad++;
		}
	}
	printf("verify: %u samples of %u KiB, %d mismatches\n",samples,len/1024,bad);
	free(a),free(b),close(fd);
	return bad?1:0;
}

static void usage(void){
	puts("Usage: vhdmap [OPTION]... VOLUME FILE");
	puts("Map FILE (a VHDX on the f2fs block device VOLUME) to a dm device scanned for partitions.");
	puts("\n  -n, --dry-run        print the table, create nothing");
	puts("  -l, --label LABEL    dm partition label (default: vhdx)");
	puts("  -w, --writable       allow writes (default: read-only)");
	puts("  -v, --verify N       after creating, compare N spread reads with the reference reader");
	puts("  -h, --help           display this help and exit");
}

int main(int argc,char**argv){
	static const struct option options[]={
		{"dry-run",no_argument,NULL,'n'},{"label",required_argument,NULL,'l'},
		{"writable",no_argument,NULL,'w'},{"verify",required_argument,NULL,'v'},
		{"help",no_argument,NULL,'h'},{NULL,0,NULL,0},
	};
	bool dry=false,writable=false;
	const char*label="vhdx";
	unsigned samples=0;
	int c;
	while((c=getopt_long(argc,argv,"nl:wv:h",options,NULL))!=-1)switch(c){
		case 'n':dry=true;break;
		case 'l':label=optarg;break;
		case 'w':writable=true;break;
		case 'v':samples=(unsigned)strtoul(optarg,NULL,0);break;
		case 'h':usage();return 0;
		default:usage();return 2;
	}
	if(argc-optind!=2){usage();return 2;}
	const char*device=argv[optind],*file=argv[optind+1];
	const char*base=strrchr(device,'/');
	base=base?base+1:device;
	volume v={.fd=open(device,O_RDONLY)};
	if(v.fd<0){perror(device);return 1;}
	off_t end=lseek(v.fd,0,SEEK_END);
	if(end<=0){perror("lseek");return 1;}
	v.bytes=(uint64_t)end;
	struct f2fs_ops ops={.ctx=&v,.read=volume_read,.alloc=volume_alloc,.free=volume_free};
	struct bootdisk bd;
	int err=bootdisk_open(&bd,&ops,v.bytes,file);
	if(err){
		fprintf(stderr,"vhdmap: %s: %s (%d)\n",file,bootdisk_strerror(err),err);
		return 1;
	}
	printf("%s: virtual disk %llu MiB, block %u KiB, sector %u, %u file extents\n",file,
		(unsigned long long)(bd.disk_size>>20),bd.block_size/1024,bd.sector_size,bd.ext_count);
	table t={0};
	if((err=build(&bd,&t))){bootdisk_close(&bd);return 1;}
	size_t linear=0;
	for(size_t i=0;i<t.count;i++)if(t.entries[i].type==AUX_DM_TARGET_LINEAR)linear++;
	printf("table: %zu targets (%zu linear, %zu zero)\n",t.count,linear,t.count-linear);
	if(dry){
		for(size_t i=0;i<t.count;i++)printf("%llu %llu %s %s %llu\n",
			(unsigned long long)t.entries[i].start,(unsigned long long)t.entries[i].length,
			t.entries[i].type==AUX_DM_TARGET_LINEAR?"linear":"zero",base,
			(unsigned long long)t.entries[i].offset);
		bootdisk_close(&bd);
		return 0;
	}
	if(t.count>AUX_DM_TARGETS_MAX){fprintf(stderr,"vhdmap: too many targets\n");return 1;}
	aux_dm_request request={
		.version=AUX_DM_CONTROL_VERSION,
		.flags=AUX_DM_PARTITIONS|(writable?0:AUX_DM_READ_ONLY),
		.targets=(uint64_t)(uintptr_t)t.entries,.count=(uint32_t)t.count,
	};
	snprintf(request.device,sizeof(request.device),"%s",base);
	snprintf(request.label,sizeof(request.label),"%s",label);
	int control=open("/dev/mapper-control",O_RDWR);
	if(control<0){perror("/dev/mapper-control");return 1;}
	if(ioctl(control,AUX_DM_CREATE,&request)<0){perror("AUX_DM_CREATE");return 1;}
	close(control);
	printf("created /dev/%s\n",request.name);
	int rc=0;
	if(samples){
		char path[64];
		snprintf(path,sizeof(path),"/dev/%s",request.name);
		rc=verify(&bd,path,samples);
	}
	bootdisk_close(&bd);
	free(t.entries);
	return rc;
}
