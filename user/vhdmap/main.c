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
#include<sys/stat.h>
#include<strings.h>
#include<time.h>
#include<linux/aux-dm.h>
#include<linux/aux-fbe.h>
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
	puts("       vhdmap --scan[=DIR] [--depth N] [OPTION]...");
	puts("Map FILE (a VHDX on the f2fs block device VOLUME) to a dm device scanned for partitions.");
	puts("With --scan, map every *.vhdx under DIR (default /) of every f2fs block device, each");
	puts("labelled after its file name: the boot menu then finds the loaders on their ESPs.");
	puts("\n  -s, --scan[=DIR]     find the VHDX files to map instead of naming one");
	puts("  -d, --depth N        with --scan, directory levels below DIR to look in (default 2)");
	puts("  -S, --source DEV     with --scan, look on this block device only");
	puts("  -W, --wait SEC       with --source, wait up to SEC seconds for it to appear (only when the");
	puts("                       kernel publishes the decrypted userdata view: qcom_qtee.query=keymint-ro-fbe)");
	puts("  -n, --dry-run        print the table, create nothing");
	puts("  -l, --label LABEL    dm partition label (default: vhdx)");
	puts("  -w, --writable       allow writes (default: read-only)");
	puts("  -v, --verify N       after creating, compare N spread reads with the reference reader");
	puts("  -h, --help           display this help and exit");
}

typedef struct map_options{bool dry,writable;unsigned samples;}map_options;

/* The boot menu names the volumes inside a mapped disk after the image they come from. */
#define SOURCE_DIR "/run/vhdmap"

static void record_source(const char*disk,const char*device,const char*file){
	char path[sizeof(SOURCE_DIR)+AUX_DM_NAME_MAX+1];
	(void)mkdir(SOURCE_DIR,0755);
	snprintf(path,sizeof(path),"%s/%s",SOURCE_DIR,disk);
	int fd=open(path,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0644);
	if(fd<0){perror(path);return;}
	char line[640];
	int n=snprintf(line,sizeof(line),"%s %s\n",device,file);
	if(n>0&&write(fd,line,(size_t)(n<(int)sizeof(line)?n:(int)sizeof(line)-1))<0)perror(path);
	close(fd);
}

/* The disk stays read-only here; the kernel checks that it maps the pinned file's own blocks and
 * lets the next OS write them (AUX_FBE_WRITABLE). A file that fails the check stays read-only. */
#define USERDATA_VIEW "userdata-view"
#define USERDATA_ROOT "/data"

static void publish_writable(const char*device,const char*disk,const char*file){
	aux_fbe_writable request={0};
	if(strcmp(device,USERDATA_VIEW))return;
	if(snprintf(request.disk,sizeof(request.disk),"%s",disk)>=(int)sizeof(request.disk)||
		snprintf(request.path,sizeof(request.path),"%s",file)>=(int)sizeof(request.path)){
		fprintf(stderr,"vhdmap: %s: name too long, read-only for the next OS\n",file);
		return;
	}
	int fd=open(USERDATA_ROOT,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
	if(fd<0){perror(USERDATA_ROOT);return;}
	if(ioctl(fd,AUX_FBE_WRITABLE,&request)<0)
		fprintf(stderr,"vhdmap: %s: read-only for the next OS: %s\n",file,strerror(errno));
	else printf("%s: writable for the next OS\n",file);
	close(fd);
}

static int map_file(const char*device,const char*file,const char*label,const map_options*options){
	const char*base=strrchr(device,'/');
	base=base?base+1:device;
	volume v={.fd=open(device,O_RDONLY)};
	if(v.fd<0){perror(device);return 1;}
	off_t end=lseek(v.fd,0,SEEK_END);
	if(end<=0){perror("lseek");close(v.fd);return 1;}
	v.bytes=(uint64_t)end;
	struct f2fs_ops ops={.ctx=&v,.read=volume_read,.alloc=volume_alloc,.free=volume_free};
	struct bootdisk bd;
	int err=bootdisk_open(&bd,&ops,v.bytes,file);
	if(err){
		fprintf(stderr,"vhdmap: %s: %s (%d)\n",file,bootdisk_strerror(err),err);
		close(v.fd);
		return 1;
	}
	printf("%s: virtual disk %llu MiB, block %u KiB, sector %u, %u file extents\n",file,
		(unsigned long long)(bd.disk_size>>20),bd.block_size/1024,bd.sector_size,bd.ext.count);
	table t={0};
	int rc=1;
	if(build(&bd,&t))goto done;
	size_t linear=0;
	for(size_t i=0;i<t.count;i++)if(t.entries[i].type==AUX_DM_TARGET_LINEAR)linear++;
	printf("table: %zu targets (%zu linear, %zu zero)\n",t.count,linear,t.count-linear);
	if(options->dry){
		for(size_t i=0;i<t.count;i++)printf("%llu %llu %s %s %llu\n",
			(unsigned long long)t.entries[i].start,(unsigned long long)t.entries[i].length,
			t.entries[i].type==AUX_DM_TARGET_LINEAR?"linear":"zero",base,
			(unsigned long long)t.entries[i].offset);
		rc=0;
		goto done;
	}
	if(t.count>AUX_DM_TARGETS_MAX){fprintf(stderr,"vhdmap: too many targets\n");goto done;}
	aux_dm_request request={
		.version=AUX_DM_CONTROL_VERSION,
		.flags=AUX_DM_PARTITIONS|(options->writable?0:AUX_DM_READ_ONLY),
		.targets=(uint64_t)(uintptr_t)t.entries,.count=(uint32_t)t.count,
	};
	snprintf(request.device,sizeof(request.device),"%s",base);
	snprintf(request.label,sizeof(request.label),"%s",label);
	int control=open("/dev/mapper-control",O_RDWR);
	if(control<0){perror("/dev/mapper-control");goto done;}
	if(ioctl(control,AUX_DM_CREATE,&request)<0){perror("AUX_DM_CREATE");close(control);goto done;}
	close(control);
	printf("created /dev/%s\n",request.name);
	record_source(request.name,base,file);
	publish_writable(base,request.name,file);
	rc=0;
	if(options->samples){
		char path[64];
		snprintf(path,sizeof(path),"/dev/%s",request.name);
		rc=verify(&bd,path,options->samples);
	}
done:
	bootdisk_close(&bd);
	free(t.entries);
	close(v.fd);
	return rc;
}

/* ---- --scan ---- */

#define SCAN_DEFAULT_DIR "/"
/* DIR itself and two levels below it (/vhd, /vhd/win11): enough for an image directory,
   while a data partition with a large tree is not walked whole at every boot */
#define SCAN_DEFAULT_DEPTH 2U
#define SCAN_PATH_MAX 512U

typedef struct name_list{char(*names)[SCAN_PATH_MAX];f2fs_u32*inos;size_t count,capacity;}name_list;

static int name_add(name_list*list,const char*prefix,const f2fs_u8*name,size_t length,f2fs_u32 ino){
	char path[SCAN_PATH_MAX];
	int n=snprintf(path,sizeof(path),"%s%s%.*s",prefix,prefix[0]&&prefix[strlen(prefix)-1]=='/'?"":"/",
		(int)length,(const char*)name);
	if(n<0||(size_t)n>=sizeof(path))return 0;          /* too deep to name: skipped */
	if(list->count==list->capacity){
		size_t capacity=list->capacity?list->capacity*2:16;
		char(*names)[SCAN_PATH_MAX]=realloc(list->names,capacity*sizeof(*names));
		if(!names)return ENOMEM;
		list->names=names;
		f2fs_u32*inos=realloc(list->inos,capacity*sizeof(*inos));
		if(!inos)return ENOMEM;
		list->inos=inos,list->capacity=capacity;
	}
	memcpy(list->names[list->count],path,(size_t)n+1);
	list->inos[list->count++]=ino;
	return 0;
}

static void name_free(name_list*list){free(list->names),free(list->inos);*list=(name_list){0};}

typedef struct walk_entry{const char*path;name_list*files,*dirs;}walk_entry;

static int walk_entry_cb(void*arg,const f2fs_u8*name,f2fs_u32 length,f2fs_u32 ino,f2fs_u8 type,f2fs_u64 next){
	walk_entry*walk=arg;
	(void)next;
	if(type==F2FS_FT_DIR)return name_add(walk->dirs,walk->path,name,length,ino);
	if(type==F2FS_FT_REG_FILE&&length>5&&!strncasecmp((const char*)name+length-5,".vhdx",5))
		return name_add(walk->files,walk->path,name,length,ino);
	return 0;
}

/* Add the *.vhdx files under directory ino (named path) to files, depth levels down. */
static int walk(struct f2fs_volume*vol,f2fs_u32 ino,const char*path,unsigned depth,name_list*files){
	struct f2fs_inode_info dir;
	name_list dirs={0};
	walk_entry state={.path=path,.files=files,.dirs=&dirs};
	f2fs_u64 pos=0;
	int err=f2fs_inode_get(vol,ino,&dir);
	if(err)return 0;                                    /* unreadable: skipped, not fatal */
	/* plain directories only: an encrypted one (FBE, no key here) is not walked */
	if(f2fs_is_dir(&dir)&&!f2fs_is_encrypted(&dir)&&!f2fs_inode_readable(&dir))
		err=f2fs_readdir(vol,&dir,&pos,walk_entry_cb,&state);
	f2fs_inode_put(vol,&dir);
	for(size_t i=0;!err&&depth&&i<dirs.count;i++)err=walk(vol,dirs.inos[i],dirs.names[i],depth-1,files);
	name_free(&dirs);
	return err==ENOMEM?ENOMEM:0;
}

/* The *.vhdx files under dir of the f2fs volume device, when it is one. */
static int list_vhdx(const char*device,const char*dir,unsigned depth,name_list*files){
	volume v={.fd=open(device,O_RDONLY)};
	if(v.fd<0)return errno;
	uint8_t*block=malloc(F2FS_BLKSIZE);
	off_t end=lseek(v.fd,0,SEEK_END);
	int err=0;
	if(!block||end<(off_t)F2FS_BLKSIZE||pread(v.fd,block,F2FS_BLKSIZE,0)!=F2FS_BLKSIZE||!f2fs_probe(block))goto out;
	v.bytes=(uint64_t)end;
	struct f2fs_ops ops={.ctx=&v,.read=volume_read,.alloc=volume_alloc,.free=volume_free};
	struct f2fs_volume vol;
	if(f2fs_mount(&vol,&ops,v.bytes))goto out;
	f2fs_u32 ino=vol.root_ino;
	for(const char*path=dir;;){
		struct f2fs_inode_info ii;
		while(*path=='/')path++;
		if(!*path)break;
		const char*stop=strchr(path,'/');
		size_t length=stop?(size_t)(stop-path):strlen(path);
		f2fs_u8 type;
		if(f2fs_inode_get(&vol,ino,&ii))goto unmount;
		int missing=!f2fs_is_dir(&ii)||f2fs_lookup(&vol,&ii,(const f2fs_u8*)path,(f2fs_u32)length,&ino,&type);
		f2fs_inode_put(&vol,&ii);
		if(missing)goto unmount;
		path+=length;
	}
	err=walk(&vol,ino,dir,depth,files);
unmount:
	f2fs_unmount(&vol);
out:
	free(block);
	close(v.fd);
	return err;
}

/* getdents64 record (the libc has no dirent.h) */
typedef struct scan_dirent64{uint64_t ino;int64_t off;uint16_t reclen;uint8_t type;char name[];}scan_dirent64;

static void scan_device(const char*device,const char*dir,unsigned depth,const map_options*options,
	unsigned*mapped,unsigned*failed){
	name_list files={0};
	if(list_vhdx(device,dir,depth,&files)==0)for(size_t i=0;i<files.count;i++){
		const char*file=files.names[i],*name=strrchr(file,'/');
		char label[AUX_DM_NAME_MAX];
		name=name?name+1:file;
		size_t stem=strlen(name)-5;
		snprintf(label,sizeof(label),"%.*s",(int)(stem<sizeof(label)-1?stem:sizeof(label)-1),name);
		printf("vhdmap: %s: %s\n",device,file);
		if(map_file(device,file,label,options))(*failed)++;
		else (*mapped)++;
	}
	name_free(&files);
}

/* The kernel publishes the decrypted userdata view only when its FBE probe runs. */
static bool view_expected(void){
	static char line[8192];
	int fd=open("/proc/cmdline",O_RDONLY|O_CLOEXEC);
	ssize_t n=fd<0?-1:read(fd,line,sizeof(line)-1);
	if(fd>=0)close(fd);
	if(n<=0)return false;
	line[n]=0;
	return strstr(line,"qcom_qtee.query=keymint-ro-fbe")!=NULL;
}

/* Wait up to seconds for the block device source: the FBE probe publishes it some seconds into boot. */
static bool wait_source(const char*source,unsigned seconds){
	struct stat st;
	for(unsigned tick=0;;tick++){
		if(!stat(source,&st)&&S_ISBLK(st.st_mode))return true;
		if(tick>=seconds*10U)return false;
		struct timespec t={0,100000000};
		nanosleep(&t,NULL);
	}
}

static int scan(const char*dir,unsigned depth,const char*source,const map_options*options){
	static union{uint64_t alignment;char bytes[2048];}buffer;
	unsigned mapped=0,failed=0;
	ssize_t length;
	if(source){
		scan_device(source,dir,depth,options,&mapped,&failed);
		printf("vhdmap: %u mapped, %u failed\n",mapped,failed);
		return failed?1:0;
	}
	int fd=open("/dev",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
	if(fd<0){perror("/dev");return 1;}
	while((length=getdents64(fd,buffer.bytes,sizeof(buffer.bytes)))>0)for(ssize_t offset=0;offset<length;){
		scan_dirent64*entry=(scan_dirent64*)(buffer.bytes+offset);
		char device[300];
		struct stat st;
		if(!entry->reclen)break;
		offset+=entry->reclen;
		/* a mapped disk holds NTFS and FAT, never the f2fs volume of another VHDX */
		if(entry->name[0]=='.'||!strncmp(entry->name,"dm-",3))continue;
		snprintf(device,sizeof(device),"/dev/%s",entry->name);
		if(lstat(device,&st)||!S_ISBLK(st.st_mode))continue;
		scan_device(device,dir,depth,options,&mapped,&failed);
	}
	close(fd);
	printf("vhdmap: %u mapped, %u failed\n",mapped,failed);
	return failed?1:0;
}

int main(int argc,char**argv){
	static const struct option options[]={
		{"scan",optional_argument,NULL,'s'},{"depth",required_argument,NULL,'d'},
		{"dry-run",no_argument,NULL,'n'},{"label",required_argument,NULL,'l'},
		{"writable",no_argument,NULL,'w'},{"verify",required_argument,NULL,'v'},
		{"source",required_argument,NULL,'S'},{"wait",required_argument,NULL,'W'},
		{"help",no_argument,NULL,'h'},{NULL,0,NULL,0},
	};
	map_options map={0};
	const char*label="vhdx",*scan_dir=NULL,*source=NULL;
	unsigned depth=SCAN_DEFAULT_DEPTH,wait=0;
	int c;
	while((c=getopt_long(argc,argv,"s::d:nl:wv:S:W:h",options,NULL))!=-1)switch(c){
		case 'S':source=optarg;break;
		case 'W':wait=(unsigned)strtoul(optarg,NULL,0);break;
		case 's':scan_dir=optarg?optarg:SCAN_DEFAULT_DIR;break;
		case 'd':depth=(unsigned)strtoul(optarg,NULL,0);break;
		case 'n':map.dry=true;break;
		case 'l':label=optarg;break;
		case 'w':map.writable=true;break;
		case 'v':map.samples=(unsigned)strtoul(optarg,NULL,0);break;
		case 'h':usage();return 0;
		default:usage();return 2;
	}
	if(scan_dir){
		if(argc!=optind){usage();return 2;}
		if(source&&wait){
			if(!view_expected()){printf("vhdmap: %s is not published on this boot\n",source);return 0;}
			if(!wait_source(source,wait)){printf("vhdmap: %s did not appear in %u s\n",source,wait);return 0;}
		}
		return scan(scan_dir,depth,source,&map);
	}
	if(argc-optind!=2){usage();return 2;}
	return map_file(argv[optind],argv[optind+1],label,&map);
}
