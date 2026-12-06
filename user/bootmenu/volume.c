/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"bootmenu-private.h"
#include<errno.h>
#include<fcntl.h>
#include<limits.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>
#include<sys/ioctl.h>
#include<sys/stat.h>

#define BOOTMENU_BLKSSZGET 0x1268U
#define BOOTMENU_GPT_ENTRIES_MAX 256U
#define BOOTMENU_SECTOR_MAX 4096U

typedef struct bootmenu_dirent64{
	uint64_t ino;
	int64_t off;
	uint16_t reclen;
	uint8_t type;
	char name[];
}bootmenu_dirent64;

typedef struct bootmenu_device_set{
	char(*names)[BOOTMENU_DEVICE_MAX];
	bool*covered;
	size_t count;
	size_t capacity;
}bootmenu_device_set;

typedef struct bootmenu_volume_set{
	bootmenu_volume*volumes;
	size_t count;
	size_t capacity;
}bootmenu_volume_set;

static const char bootmenu_esp_guid[]="C12A7328-F81F-11D2-BA4B-00A0C93EC93B";
static const char bootmenu_xbootldr_guid[]="BC13C2FF-59E6-4262-A352-B275FD6F7172";

static int bootmenu_hex(char value){
	if(value>='0'&&value<='9')return value-'0';
	if(value>='a'&&value<='f')return value-'a'+10;
	if(value>='A'&&value<='F')return value-'A'+10;
	return -1;
}

/* GUIDs are stored with their first three fields little-endian. */
int bootmenu_guid_parse(const char*text,uint8_t guid[16]){
	static const uint8_t order[16]={3,2,1,0,5,4,7,6,8,9,10,11,12,13,14,15};
	uint8_t bytes[16];
	size_t at=0;
	if(!text||!guid||strlen(text)!=36U){errno=EINVAL;return -1;}
	for(size_t index=0;index<36U;){
		int high,low;
		if(index==8U||index==13U||index==18U||index==23U){
			if(text[index]!='-'){errno=EINVAL;return -1;}
			index++;
			continue;
		}
		if((high=bootmenu_hex(text[index]))<0||(low=bootmenu_hex(text[index+1U]))<0){
			errno=EINVAL;
			return -1;
		}
		bytes[at++]=(uint8_t)(high<<4|low);
		index+=2U;
	}
	for(size_t index=0;index<16U;index++)guid[index]=bytes[order[index]];
	return 0;
}

static bool bootmenu_guid_equal(const uint8_t*guid,const char*text){
	uint8_t expected[16];
	return bootmenu_guid_parse(text,expected)==0&&!memcmp(guid,expected,sizeof(expected));
}

static uint32_t bootmenu_le32(const uint8_t*bytes){
	return (uint32_t)bytes[0]|(uint32_t)bytes[1]<<8|(uint32_t)bytes[2]<<16|(uint32_t)bytes[3]<<24;
}

static uint64_t bootmenu_le64(const uint8_t*bytes){
	return (uint64_t)bootmenu_le32(bytes)|(uint64_t)bootmenu_le32(bytes+4)<<32;
}

static int bootmenu_read_at(int fd,uint64_t offset,void*buffer,size_t size){
	size_t done=0;
	if(offset>(uint64_t)LLONG_MAX||lseek(fd,(off_t)offset,SEEK_SET)<0)return -1;
	while(done<size){
		ssize_t r=read(fd,(uint8_t*)buffer+done,size-done);
		if(r<0){
			if(errno==EINTR)continue;
			return -1;
		}
		if(!r){errno=EIO;return -1;}
		done+=(size_t)r;
	}
	return 0;
}

static unsigned bootmenu_sector_size(int fd){
	int size=0;
	if(ioctl(fd,BOOTMENU_BLKSSZGET,&size)<0||size<512||size>(int)BOOTMENU_SECTOR_MAX||
		(size&(size-1)))return 512U;
	return (unsigned)size;
}

static int bootmenu_open_device(const char*name){
	char path[BOOTMENU_DEVICE_MAX+8U];
	if(snprintf(path,sizeof(path),"/dev/%s",name)>=(int)sizeof(path)){errno=ENAMETOOLONG;return -1;}
	return open(path,O_RDONLY|O_CLOEXEC);
}

static bool bootmenu_sector_is_fat(const uint8_t*sector){
	if(sector[510]!=0x55||sector[511]!=0xaa)return false;
	if(sector[0]!=0xeb&&sector[0]!=0xe9)return false;
	return !memcmp(sector+54,"FAT",3)||!memcmp(sector+82,"FAT32",5);
}

static bool bootmenu_device_is_fat(const char*name){
	uint8_t*sector;
	unsigned size;
	bool fat;
	int fd=bootmenu_open_device(name);
	if(fd<0)return false;
	if(!(sector=malloc(BOOTMENU_SECTOR_MAX))){
		close(fd);
		return false;
	}
	size=bootmenu_sector_size(fd);
	fat=bootmenu_read_at(fd,0,sector,size)==0&&bootmenu_sector_is_fat(sector);
	free(sector);
	close(fd);
	return fat;
}

static void bootmenu_utf16_label(const uint8_t*name,size_t units,char*out,size_t size){
	size_t used=0;
	for(size_t index=0;index<units;index++){
		uint32_t code=(uint32_t)name[index*2U]|(uint32_t)name[index*2U+1U]<<8;
		if(!code)break;
		if(code>=0xd800U&&code<=0xdfffU)code='?';
		if(code<0x80U){
			if(used+1U>=size)break;
			out[used++]=(char)code;
		}else if(code<0x800U){
			if(used+2U>=size)break;
			out[used++]=(char)(0xc0U|code>>6);
			out[used++]=(char)(0x80U|(code&0x3fU));
		}else{
			if(used+3U>=size)break;
			out[used++]=(char)(0xe0U|code>>12);
			out[used++]=(char)(0x80U|(code>>6&0x3fU));
			out[used++]=(char)(0x80U|(code&0x3fU));
		}
	}
	out[used]=0;
}

static ssize_t bootmenu_device_index(const bootmenu_device_set*devices,const char*name){
	for(size_t index=0;index<devices->count;index++)
		if(!strcmp(devices->names[index],name))return (ssize_t)index;
	return -1;
}

static int bootmenu_add_volume(
	bootmenu_volume_set*set,const char*device,const char*label,bootmenu_volume_role role
){
	bootmenu_volume*volume;
	if(set->count==set->capacity){
		size_t capacity=set->capacity?set->capacity*2U:8U;
		bootmenu_volume*next=realloc(set->volumes,capacity*sizeof(*next));
		if(!next)return -1;
		set->volumes=next,set->capacity=capacity;
	}
	volume=&set->volumes[set->count++];
	memset(volume,0,sizeof(*volume));
	strlcpy(volume->device,device,sizeof(volume->device));
	strlcpy(volume->label,label?label:"",sizeof(volume->label));
	snprintf(volume->root,sizeof(volume->root),"fat://[block:kernel:%s]",device);
	volume->role=role;
	return 0;
}

/* The image file a mapped disk (dm-N) was made from, as vhdmap recorded it. */
static void bootmenu_volume_source(bootmenu_volume*volume,const char*disk){
	char path[sizeof(BOOTMENU_VHDMAP_DIR)+BOOTMENU_DEVICE_MAX+1U],*data=NULL;
	size_t length=0;
	if(strncmp(disk,"dm-",3))return;
	snprintf(path,sizeof(path),"%s/%s",BOOTMENU_VHDMAP_DIR,disk);
	if(bootmenu_read_file(path,&data,&length)<0)return;
	size_t line=strcspn(data,"\n");
	if(line>=sizeof(volume->source))line=sizeof(volume->source)-1U;
	memcpy(volume->source,data,line);
	volume->source[line]=0;
	free(data);
}

/* Marks the partition node of entry index and adds it when it holds FAT. */
static int bootmenu_add_partition(
	bootmenu_device_set*devices,bootmenu_volume_set*set,const char*disk,
	unsigned index,const char*label,bootmenu_volume_role role
){
	char name[BOOTMENU_DEVICE_MAX];
	ssize_t found;
	if(snprintf(name,sizeof(name),"%s%u",disk,index+1U)>=(int)sizeof(name))return 0;
	if((found=bootmenu_device_index(devices,name))<0)return 0;
	devices->covered[found]=true;
	if(!bootmenu_device_is_fat(name))return 0;
	if(bootmenu_add_volume(set,name,label,role)<0)return -1;
	bootmenu_volume_source(&set->volumes[set->count-1],disk);
	return 0;
}

/* header is a scratch sector-sized buffer. */
static int bootmenu_gpt_entries(
	int fd,unsigned sector,uint8_t*header,uint8_t**entries,uint32_t*count,uint32_t*entry_size
){
	uint64_t entry_lba;
	size_t bytes;
	*entries=NULL;
	if(bootmenu_read_at(fd,sector,header,sector)<0||memcmp(header,"EFI PART",8))return 0;
	entry_lba=bootmenu_le64(header+72),*count=bootmenu_le32(header+80),*entry_size=bootmenu_le32(header+84);
	if(*entry_size<128U||*entry_size>1024U||(*entry_size&7U)||!*count)return 1;
	if(*count>BOOTMENU_GPT_ENTRIES_MAX)*count=BOOTMENU_GPT_ENTRIES_MAX;
	bytes=(size_t)*count * *entry_size;
	bytes=(bytes+sector-1U)/sector*sector;
	if(entry_lba>UINT64_MAX/sector||!(*entries=malloc(bytes)))return 1;
	if(bootmenu_read_at(fd,entry_lba*sector,*entries,bytes)<0){
		free(*entries);
		*entries=NULL;
	}
	return 1;
}

static int bootmenu_scan_gpt(
	int fd,unsigned sector,uint8_t*header,const char*disk,
	bootmenu_device_set*devices,bootmenu_volume_set*set
){
	uint8_t*entries;
	uint32_t count=0,entry_size=0;
	if(!bootmenu_gpt_entries(fd,sector,header,&entries,&count,&entry_size))return 0;
	if(!entries)return 1;
	for(uint32_t index=0;index<count;index++){
		const uint8_t*entry=entries+(size_t)index*entry_size;
		bootmenu_volume_role role=BOOTMENU_VOLUME_OTHER;
		char label[BOOTMENU_TEXT_MAX];
		static const uint8_t unused[16];
		if(!memcmp(entry,unused,sizeof(unused)))continue;
		if(bootmenu_guid_equal(entry,bootmenu_esp_guid))role=BOOTMENU_VOLUME_ESP;
		else if(bootmenu_guid_equal(entry,bootmenu_xbootldr_guid))role=BOOTMENU_VOLUME_XBOOTLDR;
		bootmenu_utf16_label(entry+56,36U,label,sizeof(label));
		if(bootmenu_add_partition(devices,set,disk,index,label,role)<0){
			free(entries);
			return -1;
		}
	}
	free(entries);
	return 1;
}

static bool bootmenu_mbr_fat_type(uint8_t type){
	return type==0x01||type==0x04||type==0x06||type==0x0b||type==0x0c||type==0x0e||type==0xef;
}

/* A sector holding an MBR rather than a FAT boot sector; only primary entries count. */
static int bootmenu_scan_mbr(
	const uint8_t*sector,const char*disk,bootmenu_device_set*devices,bootmenu_volume_set*set
){
	bool any=false;
	if(sector[510]!=0x55||sector[511]!=0xaa||bootmenu_sector_is_fat(sector))return 0;
	for(unsigned index=0;index<4U;index++){
		const uint8_t*entry=sector+446U+index*16U;
		if(entry[0]&0x7fU)return 0;
		if(entry[4]==0xee)return 0;
		if(entry[4])any=true;
	}
	if(!any)return 0;
	for(unsigned index=0;index<4U;index++){
		uint8_t type=sector[446U+index*16U+4U];
		if(!bootmenu_mbr_fat_type(type))continue;
		if(bootmenu_add_partition(
			devices,set,disk,index,NULL,type==0xef?BOOTMENU_VOLUME_ESP:BOOTMENU_VOLUME_OTHER
		)<0)return -1;
	}
	return 1;
}

static int bootmenu_scan_tables(bootmenu_device_set*devices,bootmenu_volume_set*set){
	uint8_t*sector=malloc(BOOTMENU_SECTOR_MAX);
	if(!sector)return -1;
	for(size_t index=0;index<devices->count;index++){
		unsigned size;
		int fd,r;
		if(devices->covered[index])continue;
		if((fd=bootmenu_open_device(devices->names[index]))<0)continue;
		size=bootmenu_sector_size(fd);
		r=bootmenu_scan_gpt(fd,size,sector,devices->names[index],devices,set);
		if(!r&&bootmenu_read_at(fd,0,sector,size)==0)
			r=bootmenu_scan_mbr(sector,devices->names[index],devices,set);
		close(fd);
		if(r<0){
			free(sector);
			return -1;
		}
		if(r)devices->covered[index]=true;
	}
	free(sector);
	return 0;
}

static int bootmenu_list_block_devices(bootmenu_device_set*devices){
	union{uint64_t alignment;char bytes[2048];}buffer;
	ssize_t length;
	int fd;
	memset(devices,0,sizeof(*devices));
	if((fd=open("/dev",O_RDONLY|O_DIRECTORY|O_CLOEXEC))<0)return -1;
	while((length=getdents64(fd,buffer.bytes,sizeof(buffer.bytes)))>0){
		for(ssize_t offset=0;offset<length;){
			bootmenu_dirent64*entry=(bootmenu_dirent64*)(buffer.bytes+offset);
			char path[BOOTMENU_DEVICE_MAX+8U];
			struct stat st;
			offset+=entry->reclen;
			if(!entry->reclen)break;
			if(strlen(entry->name)>=BOOTMENU_DEVICE_MAX)continue;
			snprintf(path,sizeof(path),"/dev/%s",entry->name);
			if(lstat(path,&st)<0||!S_ISBLK(st.st_mode))continue;
			if(devices->count==devices->capacity){
				size_t capacity=devices->capacity?devices->capacity*2U:64U;
				char(*names)[BOOTMENU_DEVICE_MAX]=realloc(devices->names,capacity*sizeof(*names));
				bool*covered;
				if(!names)goto fail;
				devices->names=names;
				if(!(covered=realloc(devices->covered,capacity*sizeof(*covered))))goto fail;
				devices->covered=covered,devices->capacity=capacity;
			}
			strlcpy(devices->names[devices->count],entry->name,BOOTMENU_DEVICE_MAX);
			devices->covered[devices->count++]=false;
		}
	}
	close(fd);
	return length<0?-1:0;
fail:
	close(fd);
	free(devices->names);
	free(devices->covered);
	memset(devices,0,sizeof(*devices));
	return -1;
}

static int bootmenu_volume_order(const void*first_volume,const void*second_volume){
	const bootmenu_volume*first=first_volume,*second=second_volume;
	static const int rank[]={
		[BOOTMENU_VOLUME_ESP]=0,
		[BOOTMENU_VOLUME_XBOOTLDR]=1,
		[BOOTMENU_VOLUME_OTHER]=2,
	};
	if(rank[first->role]!=rank[second->role])return rank[first->role]-rank[second->role];
	return strverscmp(first->device,second->device);
}

/*
 * Every FAT filesystem on a partitioned disk, or on a device without a
 * partition table such as an attached image, with ESPs and XBOOTLDR first.
 */
int bootmenu_scan_volumes(bootmenu_volume**volumes,size_t*count){
	bootmenu_device_set devices;
	bootmenu_volume_set set={0};
	if(!volumes||!count){errno=EINVAL;return -1;}
	*volumes=NULL,*count=0;
	if(bootmenu_list_block_devices(&devices)<0)return -1;
	if(bootmenu_scan_tables(&devices,&set)<0)goto fail;
	for(size_t index=0;index<devices.count;index++){
		if(devices.covered[index]||!bootmenu_device_is_fat(devices.names[index]))continue;
		if(bootmenu_add_volume(&set,devices.names[index],NULL,BOOTMENU_VOLUME_OTHER)<0)goto fail;
	}
	free(devices.names);
	free(devices.covered);
	if(set.count>1U)qsort(set.volumes,set.count,sizeof(*set.volumes),bootmenu_volume_order);
	*volumes=set.volumes,*count=set.count;
	return 0;
fail:
	free(devices.names);
	free(devices.covered);
	free(set.volumes);
	return -1;
}

int bootmenu_scan_partitions(const char*type_guid,char(**names)[BOOTMENU_DEVICE_MAX],size_t*count){
	bootmenu_device_set devices;
	char(*found)[BOOTMENU_DEVICE_MAX]=NULL;
	size_t used=0,capacity=0;
	uint8_t*sector,guid[16];
	if(!type_guid||!names||!count){errno=EINVAL;return -1;}
	*names=NULL,*count=0;
	if(bootmenu_guid_parse(type_guid,guid)<0)return -1;
	if(bootmenu_list_block_devices(&devices)<0)return -1;
	if(!(sector=malloc(BOOTMENU_SECTOR_MAX)))goto fail;
	for(size_t disk=0;disk<devices.count;disk++){
		uint8_t*entries;
		uint32_t entry_count=0,entry_size=0;
		unsigned size;
		int fd;
		if((fd=bootmenu_open_device(devices.names[disk]))<0)continue;
		size=bootmenu_sector_size(fd);
		(void)bootmenu_gpt_entries(fd,size,sector,&entries,&entry_count,&entry_size);
		close(fd);
		if(!entries)continue;
		for(uint32_t index=0;index<entry_count;index++){
			char name[BOOTMENU_DEVICE_MAX];
			if(memcmp(entries+(size_t)index*entry_size,guid,sizeof(guid)))continue;
			if(snprintf(name,sizeof(name),"%s%u",devices.names[disk],index+1U)>=(int)sizeof(name))continue;
			if(bootmenu_device_index(&devices,name)<0)continue;
			if(used==capacity){
				size_t next_capacity=capacity?capacity*2U:4U;
				char(*next)[BOOTMENU_DEVICE_MAX]=realloc(found,next_capacity*sizeof(*next));
				if(!next){
					free(entries);
					goto fail;
				}
				found=next,capacity=next_capacity;
			}
			strlcpy(found[used++],name,BOOTMENU_DEVICE_MAX);
		}
		free(entries);
	}
	free(sector);
	free(devices.names);
	free(devices.covered);
	*names=found,*count=used;
	return 0;
fail:
	free(sector);
	free(found);
	free(devices.names);
	free(devices.covered);
	return -1;
}

int bootmenu_volume_path(const bootmenu_volume*volume,const char*path,char*out,size_t size){
	int used;
	if(!volume||!path||!out){errno=EINVAL;return -1;}
	while(*path=='/')path++;
	used=snprintf(out,size,"%s/%s",volume->root,path);
	if(used<0||(size_t)used>=size){errno=ENAMETOOLONG;return -1;}
	return 0;
}

bool bootmenu_volume_has_file(const bootmenu_volume*volume,const char*path){
	char url[AUX_EFI_PATH_MAX];
	struct stat st;
	return bootmenu_volume_path(volume,path,url,sizeof(url))==0&&
		stat(url,&st)==0&&S_ISREG(st.st_mode);
}

static ssize_t bootmenu_read_full(int fd,char*buffer,size_t size){
	size_t used=0;
	while(used<size){
		ssize_t r=read(fd,buffer+used,size-used);
		if(r<0&&errno==EINTR)continue;
		if(r<0)return -1;
		if(!r)break;
		used+=(size_t)r;
	}
	return (ssize_t)used;
}

bool bootmenu_volume_same_file(const bootmenu_volume*volume,const char*first,const char*second){
	char path[2][AUX_EFI_PATH_MAX];
	struct stat st[2];
	int fd[2]={-1,-1};
	char*buffer=NULL;
	bool same=false;
	if(bootmenu_volume_path(volume,first,path[0],sizeof(path[0]))<0||
		bootmenu_volume_path(volume,second,path[1],sizeof(path[1]))<0)return false;
	if(stat(path[0],&st[0])<0||stat(path[1],&st[1])<0||st[0].st_size!=st[1].st_size)return false;
	if((fd[0]=open(path[0],O_RDONLY|O_CLOEXEC))<0||(fd[1]=open(path[1],O_RDONLY|O_CLOEXEC))<0)goto out;
	if(!(buffer=malloc(2U*BOOTMENU_FILE_LIMIT)))goto out;
	for(;;){
		ssize_t a=bootmenu_read_full(fd[0],buffer,BOOTMENU_FILE_LIMIT);
		ssize_t b=bootmenu_read_full(fd[1],buffer+BOOTMENU_FILE_LIMIT,BOOTMENU_FILE_LIMIT);
		if(a<0||a!=b||memcmp(buffer,buffer+BOOTMENU_FILE_LIMIT,(size_t)a))break;
		if(!a){
			same=true;
			break;
		}
	}
out:
	free(buffer);
	for(unsigned i=0;i<2U;i++)if(fd[i]>=0)close(fd[i]);
	return same;
}

int bootmenu_read_file(const char*path,char**data,size_t*length){
	char*buffer;
	size_t used=0;
	int fd;
	if(!path||!data||!length){errno=EINVAL;return -1;}
	*data=NULL,*length=0;
	if((fd=open(path,O_RDONLY|O_CLOEXEC))<0)return -1;
	if(!(buffer=malloc(BOOTMENU_FILE_LIMIT+1U))){
		close(fd);
		return -1;
	}
	for(;;){
		ssize_t r=read(fd,buffer+used,BOOTMENU_FILE_LIMIT+1U-used);
		if(r<0){
			if(errno==EINTR)continue;
			goto fail;
		}
		if(!r)break;
		used+=(size_t)r;
		if(used>BOOTMENU_FILE_LIMIT){
			errno=EFBIG;
			goto fail;
		}
	}
	close(fd);
	buffer[used]=0;
	*data=buffer,*length=used;
	return 0;
fail:
	{
		int saved=errno;
		close(fd);
		free(buffer);
		errno=saved;
	}
	return -1;
}

int bootmenu_list_directory(
	const char*path,int(*visit)(const char*name,void*opaque),void*opaque
){
	union{uint64_t alignment;char bytes[2048];}buffer;
	ssize_t length;
	int fd;
	if(!path||!visit){errno=EINVAL;return -1;}
	if((fd=open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC))<0)return -1;
	while((length=getdents64(fd,buffer.bytes,sizeof(buffer.bytes)))>0){
		for(ssize_t offset=0;offset<length;){
			bootmenu_dirent64*entry=(bootmenu_dirent64*)(buffer.bytes+offset);
			if(!entry->reclen)break;
			offset+=entry->reclen;
			if(!strcmp(entry->name,".")||!strcmp(entry->name,".."))continue;
			if(visit(entry->name,opaque)<0){
				int saved=errno;
				close(fd);
				errno=saved;
				return -1;
			}
		}
	}
	close(fd);
	return length<0?-1:0;
}
