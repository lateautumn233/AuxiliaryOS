/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include<tests/wait.h>
#include"../bootmgrd.h"
#include<bcdedit.h>
#include<efi/efi_types.h>
#include<efi/boot-variable.h>
#include<efi/protocols/device_path.h>
#include"../../../libs/hivex/include/hivex.h"
#include<conf.h>
#include<errno.h>
#include<fcntl.h>
#include<limits.h>
#include<poll.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<sys/mman.h>
#include<sys/stat.h>
#include<sys/wait.h>
#include<unistd.h>

#define TEST_PATH "/test/bootmgr"
#define TEST_DEVICES "/test/bootmgr-devices"
#define TEST_EFI "/test/bootmgr-efi"
#define TEST_BLOCK "/test/bootmgr-block"
#define TEST_CONF_CHANGED_PATH CONF_NAMESPACE_PATH_PREFIX "73797374656d"

static const uint8_t global_guid[16]={0x61,0xdf,0xe4,0x8b,0xca,0x93,0xd2,0x11,
	0xaa,0x0d,0x00,0xe0,0x98,0x03,0x2b,0x8c};
static const uint8_t reset_guid[16]={0x21,0x94,0x69,0xb3,0x19,0x45,0x67,0x45,
	0xa8,0x3e,0x75,0x73,0xcb,0xcb,0xe5,0x5d};
static const uint8_t load_option[]={1,0,0,0,4,0,0,0,0x7f,0xff,4,0};

static unsigned failures;
/* Disks the fake scan finds, one entry each. */
static unsigned disks;
/* The backend runs in the daemon's child, so its calls are counted across the fork. */
static unsigned*boot_calls;
static char set_variable[32];
static int64_t set_attributes;
static char set_data[268];
static size_t set_data_len;
static unsigned set_calls;
static unsigned variable_calls;
/* Reads up to the last write: a finished write also rescans, which reads again. */
static unsigned write_reads;
static unsigned item_calls;
static unsigned item_reads;
static unsigned set_failure;
static int64_t fake_order_attributes=7;
static bool fake_bad_option;
static bool fake_many_options;
static bool fake_same_loader;
static bool fake_wrong_partition;
static int fake_mbr_disk=-1;
static int fake_unpartitioned_disk=-1;
static int fake_option0_disk;
static bool fake_variable_read_failure;
static bool fake_rollback_failure;
static char set_names[32][16];
static unsigned set_names_count;
static unsigned scan_calls;
static pid_t fake_conf_pid;
static int fake_conf_commands=-1;
static int fake_conf_answers=-1;
/* Shared with the fake confd process. */
static struct{
	char order[BOOTMENU_TEXT_MAX*4U];
	char hidden[BOOTMENU_TEXT_MAX*4U];
}*fake_conf;
static bootmgrd server;
static int client=-1;
static int devices=-1;
static int runtimes=-1;
static int efi_changed=-1;

static void check(bool condition,const char*message){
	if(condition){printf("PASS: %s\n",message);return;}
	failures++;
	printf("FAIL: %s\n",message);
}

typedef struct cdecl_attr(packed) fake_disk_path{
	efi_device_path_protocol header;
	efi_guid guid;
	uint64_t id;
	uint64_t dev;
}fake_disk_path;

static size_t fake_load_option(uint8_t*buffer,const char*path,unsigned disk){
	static const efi_guid disk_guid={0x8aa3cf85,0x81b8,0x4c8f,
		{0xa4,0x56,0x5a,0x1d,0xc8,0x59,0x47,0xa8}};
	size_t chars=strlen(path),node_length=4U+(chars+1U)*2U;
	bool mbr=(int)disk==fake_mbr_disk;
	bool has_partition=(int)disk!=fake_unpartitioned_disk;
	size_t path_length=sizeof(fake_disk_path)+(has_partition?sizeof(harddrive_device_path):0U)+
		node_length+4U;
	size_t offset=10U;
	fake_disk_path vendor={
		.header={HARDWARE_DEVICE_PATH,HW_VENDOR_DP,sizeof(vendor)},.guid=disk_guid,
		.id=100U+disk,.dev=(uint64_t)makedev(250U,disk),
	};
	harddrive_device_path partition={
		.header={MEDIA_DEVICE_PATH,MEDIA_HARDDRIVE_DP,sizeof(partition)},
		.part_number=disk+1U,.part_start=2048U+disk,.part_size=4096U+disk,
		.mbr_type=mbr?1:2,.signature_type=mbr?1:2,
	};
	if(mbr){
		uint32_t signature=0x12345678U+disk;
		for(size_t index=0;index<sizeof(signature);index++)
			partition.signature[index]=(uint8_t)(signature>>(index*8U));
	}else partition.signature[0]=(uint8_t)(disk+1U);
	memset(buffer,0,10U+path_length);
	buffer[0]=1,buffer[4]=(uint8_t)path_length,buffer[5]=(uint8_t)(path_length>>8);
	buffer[6]='X';
	memcpy(buffer+offset,&vendor,sizeof(vendor));offset+=sizeof(vendor);
	if(has_partition)memcpy(buffer+offset,&partition,sizeof(partition)),offset+=sizeof(partition);
	buffer[offset]=4,buffer[offset+1U]=4;
	buffer[offset+2U]=(uint8_t)node_length,buffer[offset+3U]=(uint8_t)(node_length>>8);
	for(size_t index=0;index<=chars;index++){
		buffer[offset+4U+index*2U]=(uint8_t)path[index];
		buffer[offset+5U+index*2U]=(uint8_t)(path[index]>>8);
	}
	offset+=node_length;
	buffer[offset]=0x7f,buffer[offset+1U]=0xff,buffer[offset+2U]=4;
	return 10U+path_length;
}

static int fake_block(unsigned disk,bool parent){
	char path[64];
	ipcbus_writer writer;
	int result;
	snprintf(path,sizeof(path),TEST_BLOCK "/vd%c%s",'a'+(char)disk,parent?"":"1");
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"parent");
	if(parent)ipcbus_write_null(&writer);
	else{
		char parent_path[64];
		snprintf(parent_path,sizeof(parent_path),TEST_BLOCK "/vd%c",'a'+(char)disk);
		ipcbus_write_string(&writer,parent_path);
	}
	ipcbus_write_key(&writer,"instance");ipcbus_write_int(&writer,parent?100LL+disk:200LL+disk);
	ipcbus_write_key(&writer,"major");ipcbus_write_int(&writer,250);
	ipcbus_write_key(&writer,"minor");ipcbus_write_int(&writer,(int64_t)disk+!parent);
	ipcbus_write_map_end(&writer);
	result=ipcbus_create_property_writer(client,path,"Info",IPCBUS_PROP_READONLY,&writer,NULL,NULL);
	ipcbus_writer_fini(&writer);
	if(result<0)return result;
	if(parent&&(int)disk!=fake_unpartitioned_disk)return 0;
	if(!parent&&(int)disk==fake_unpartitioned_disk)return 0;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"partition_number");ipcbus_write_int(&writer,parent?0:(int64_t)disk+1);
	ipcbus_write_key(&writer,"start_lba");ipcbus_write_int(&writer,parent?0:2048LL+disk);
	ipcbus_write_key(&writer,"size_lba");ipcbus_write_int(&writer,parent?0:4096LL+disk);
	ipcbus_write_key(&writer,"gpt");ipcbus_write_bool(&writer,(int)disk!=fake_mbr_disk);
	ipcbus_write_key(&writer,"mbr_disk_signature");
	ipcbus_write_int(&writer,(int64_t)(0x12345678U+disk));
	ipcbus_write_key(&writer,"partition_guid");
	{
		uint8_t guid[16]={0};
		guid[0]=(uint8_t)(disk+1U);
		ipcbus_write_blob(&writer,guid,sizeof(guid));
	}
	ipcbus_write_map_end(&writer);
	result=ipcbus_create_property_writer(client,path,"Identity",IPCBUS_PROP_READONLY,&writer,NULL,NULL);
	ipcbus_writer_fini(&writer);
	return result;
}

static int fake_scan(bootmenu_list*list){
	scan_calls++;
	for(unsigned index=0;index<disks;index++){
		bootmenu_entry*entry=bootmenu_list_add(list);
		char device[16];
		char suffix[4];
		if(!entry)return -1;
		snprintf(device,sizeof(device),"vd%c",'a'+(char)index);
		strlcpy(suffix,(int)index==fake_unpartitioned_disk?"":"1",sizeof(suffix));
		snprintf(entry->id,sizeof(entry->id),"disk%u",index);
		snprintf(entry->title,sizeof(entry->title),"Disk %u",index);
		snprintf(entry->detail,sizeof(entry->detail),"vd%c1 /EFI/BOOT/BOOTAA64.EFI",'a'+(char)index);
		strlcpy(entry->backend,"uefi",sizeof(entry->backend));
		strlcpy(entry->icon,"distributor-logo-debian",sizeof(entry->icon));
		if((int)index==fake_option0_disk)
			snprintf(entry->path,sizeof(entry->path),
				"fat://[block:kernel:%s%s]/EFI/BOOT/loader.efi",device,suffix);
		else if(index==1)snprintf(entry->path,sizeof(entry->path),
			"fat://[block:kernel:vdb1]/EFI/%s/loader.efi",fake_same_loader?"BOOT":"TOOLS");
		else snprintf(entry->path,sizeof(entry->path),
			"fat://[block:kernel:%s%s]/EFI/BOOT/unmatched.efi",device,suffix);
		entry->action=BOOTMENU_ACTION_EFI;
	}
	return 0;
}

/* With this one there, an image runs until something can be read from it. */
static int fake_boot_gate=-1;

/* Runs in the child: disk1 cannot be started, the others return a status. */
static int fake_boot(const bootmenu_entry*entry,int32_t*exit_code,uint64_t*status){
	char byte;
	(*boot_calls)++;
	if(fake_boot_gate>=0)
		while(read(fake_boot_gate,&byte,1)<0&&errno==EINTR);
	if(!strcmp(entry->id,"disk1")){
		errno=EIO;
		return -1;
	}
	*exit_code=7;
	*status=UINT64_C(0x800000000000000e);
	return 0;
}

static int fake_variables(int bus,ipcbus_writer*writer){
	static const uint8_t guid[16]={0};
	uint8_t valid_option[64],boot_option0[256],boot_option1[256],boot_option2[256];
	size_t boot_option0_len,boot_option1_len,boot_option2_len;
	static const uint8_t boot_name[]={
		'B',0,'o',0,'o',0,'t',0,'0',0,'0',0,'0',0,'0',0,0,0,
	};
	static const uint8_t order_name[]={
		'B',0,'o',0,'o',0,'t',0,'O',0,'r',0,'d',0,'e',0,'r',0,0,0,
	};
	static const uint8_t odd_name[]={
		'B',0,'o',0,'o',0,'t',0,'0',0,'0',0,'0',0,'2',0,0,
	};
	static const uint8_t unterminated_name[]={
		'B',0,'o',0,'o',0,'t',0,'0',0,'0',0,'0',0,'3',0,
	};
	static const uint8_t boot_order[]={1,0,0,0};
	static const uint8_t driver_order[]={1,0};
	(void)bus;
	boot_option0_len=fake_load_option(boot_option0,"\\EFI\\BOOT\\loader.efi",
		fake_wrong_partition?1U:(unsigned)fake_option0_disk);
	boot_option1_len=fake_load_option(boot_option1,
		fake_same_loader?"\\EFI\\BOOT\\loader.efi":"\\EFI\\TOOLS\\loader.efi",1);
	boot_option2_len=fake_load_option(boot_option2,"\\EFI\\BOOT\\unmatched.efi",2);
	/* Load-option attributes are separate from EFI variable attributes. */
	boot_option0[0]=boot_option1[0]=EFI_LOAD_OPTION_ACTIVE;
	memset(valid_option,0,sizeof(valid_option));
	valid_option[0]=1;valid_option[4]=4;valid_option[6]='X';
	valid_option[10]=0x7f;valid_option[11]=0xff;valid_option[12]=4;
	variable_calls++;
	if(fake_variable_read_failure)return -EIO;
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Variables");
	ipcbus_write_array_begin(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_string(writer,"BootNext");
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,7);
	ipcbus_write_key(writer,"Data");
	{
		static const uint8_t next[]={0,0};
		ipcbus_write_blob(writer,next,sizeof(next));
	}
	ipcbus_write_map_end(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_blob(writer,boot_name,sizeof(boot_name));
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,7);
	ipcbus_write_key(writer,"Data");
	ipcbus_write_blob(writer,boot_option0,boot_option0_len);
	ipcbus_write_map_end(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_string(writer,"Boot0001");
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,7);
	ipcbus_write_key(writer,"Data");
	ipcbus_write_blob(writer,boot_option1,boot_option1_len);
	ipcbus_write_map_end(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_string(writer,"Boot000a");
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,7);
	ipcbus_write_key(writer,"Data");
	ipcbus_write_blob(writer,boot_option2,boot_option2_len);
	ipcbus_write_map_end(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_blob(writer,order_name,sizeof(order_name));
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,fake_order_attributes);
	ipcbus_write_key(writer,"Data");
	ipcbus_write_blob(writer,boot_order,sizeof(boot_order));
	ipcbus_write_map_end(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_string(writer,"DriverOrder");
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,7);
	ipcbus_write_key(writer,"Data");
	ipcbus_write_blob(writer,driver_order,sizeof(driver_order));
	ipcbus_write_map_end(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_string(writer,"Driver0001");
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,7);
	ipcbus_write_key(writer,"Data");
	ipcbus_write_blob(writer,valid_option,sizeof(valid_option));
	ipcbus_write_map_end(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_string(writer,"VendorVar");
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,7);
	ipcbus_write_key(writer,"Data");
	ipcbus_write_blob(writer,"vendorsecret",12);
	ipcbus_write_map_end(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_string(writer,"Boot0001");
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,guid,sizeof(guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,7);
	ipcbus_write_key(writer,"Data");
	ipcbus_write_blob(writer,"othersecret",11);
	ipcbus_write_map_end(writer);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"Name");
	ipcbus_write_string(writer,"TestVar");
	ipcbus_write_key(writer,"Guid");
	ipcbus_write_blob(writer,guid,sizeof(guid));
	ipcbus_write_key(writer,"Attributes");
	ipcbus_write_int(writer,7);
	ipcbus_write_key(writer,"Data");
	ipcbus_write_blob(writer,"vendorsecret",12);
	ipcbus_write_map_end(writer);
	if(fake_bad_option){
		ipcbus_write_map_begin(writer);
		ipcbus_write_key(writer,"Name");
		ipcbus_write_string(writer,"Boot0002");
		ipcbus_write_key(writer,"Guid");
		ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
		ipcbus_write_key(writer,"Attributes");
		ipcbus_write_int(writer,7);
		ipcbus_write_key(writer,"Data");
		ipcbus_write_blob(writer,"bad",3);
		ipcbus_write_map_end(writer);
	}
	if(fake_many_options){
		for(unsigned index=1;index<=32;index++){
			char name[16];
			snprintf(name,sizeof(name),"Boot%04X",index);
			ipcbus_write_map_begin(writer);
			ipcbus_write_key(writer,"Name");
			ipcbus_write_string(writer,name);
			ipcbus_write_key(writer,"Guid");
			ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
			ipcbus_write_key(writer,"Attributes");
			ipcbus_write_int(writer,7);
			ipcbus_write_key(writer,"Data");
			ipcbus_write_blob(writer,valid_option,sizeof(valid_option));
			ipcbus_write_map_end(writer);
		}
	}
	{
		const void*names[]={odd_name,unterminated_name};
		const size_t sizes[]={sizeof(odd_name),sizeof(unterminated_name)};
		for(size_t index=0;index<2;index++){
			ipcbus_write_map_begin(writer);
			ipcbus_write_key(writer,"Name");
			ipcbus_write_blob(writer,names[index],sizes[index]);
			ipcbus_write_key(writer,"Guid");
			ipcbus_write_blob(writer,global_guid,sizeof(global_guid));
			ipcbus_write_key(writer,"Attributes");
			ipcbus_write_int(writer,7);
			ipcbus_write_map_end(writer);
		}
	}
	ipcbus_write_array_end(writer);
	ipcbus_write_key(writer,"StorageUsed");
	ipcbus_write_int(writer,4);
	ipcbus_write_map_end(writer);
	return writer->error?-1:0;
}

static int fake_set_variable(int bus,ipcbus_writer*writer){
	const void*data;
	ipcbus_view value=ipcbus_view_root(writer->buf,writer->len,NULL);
	const char*name=ipcbus_view_string(ipcbus_view_get(value,"Name"),NULL);
	(void)bus;(void)writer;
	set_calls++;
	write_reads=variable_calls;
	if(set_calls==set_failure)return -EIO;
	if(fake_rollback_failure&&set_calls==set_failure+1U)return -EINVAL;
	if(!name)return -EINVAL;
	if(set_names_count<32U)
		snprintf(set_names[set_names_count++],sizeof(set_names[0]),"%s",name);
	snprintf(set_variable,sizeof(set_variable),"%s",name);
	(void)ipcbus_view_int(ipcbus_view_get(value,"Attributes"),&set_attributes);
	set_data_len=0;
	data=ipcbus_view_blob(ipcbus_view_get(value,"Data"),&set_data_len);
	if(data)memcpy(set_data,data,MIN(set_data_len,sizeof(set_data)));
	return 0;
}

static int fake_update_items(int bus,ipcbus_view request){
	(void)bus;(void)request;
	item_calls++;
	return 0;
}

static int fake_read_items(int bus,ipcbus_writer*writer){
	(void)bus;
	item_reads++;
	ipcbus_write_map_begin(writer);ipcbus_write_map_end(writer);
	return writer->error?-writer->error:0;
}

static int32_t fake_conf_get(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	ipcbus_value*value=ipcbus_value_map();
	int result;
	(void)bus,(void)message,(void)userdata;
	if(!value)return -ENOMEM;
	if(ipcbus_value_set(value,"order",ipcbus_value_string(fake_conf->order))||
	   ipcbus_value_set(value,"hidden",ipcbus_value_string(fake_conf->hidden))||
	   ipcbus_value_set(value,"next_id",ipcbus_value_string(""))){
		ipcbus_value_free(value);
		return -ENOMEM;
	}
	result=ipcbus_reply(call,0,value);
	ipcbus_value_free(value);
	return result<0?-errno:0;
}

static int32_t fake_conf_watch(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	(void)bus,(void)call,(void)message,(void)userdata;
	return ipcbus_reply(call,0,NULL)<0?-errno:0;
}

static int fake_conf_emit(int channel,const char*path){
	ipcbus_value*event=ipcbus_value_map();
	int result;
	if(!event)return -1;
	if(ipcbus_value_set(event,"path",ipcbus_value_string(path))){
		ipcbus_value_free(event);
		return -1;
	}
	result=ipcbus_send_channel(channel,event);
	ipcbus_value_free(event);
	return result;
}

/* Answers calls and publishes the changes asked for until the test closes its end. */
static void fake_conf_serve(int commands,int answers){
	int bus=ipcbus_create(),channel=-1;
	char answer=bus<0||
		ipcbus_create_method(bus,CONF_BUS_PATH,"Get",fake_conf_get,NULL)<0||
		ipcbus_create_method(bus,CONF_BUS_PATH,"WatchNamespace",fake_conf_watch,NULL)<0||
		(channel=ipcbus_create_channel(bus,TEST_CONF_CHANGED_PATH,"Changed"))<0;
	struct pollfd ready[2]={{.fd=commands,.events=POLLIN},{.fd=bus,.events=POLLIN}};
	if(write(answers,&answer,1)!=1||answer)return;
	for(;;){
		if(poll(ready,2,-1)<0&&errno!=EINTR)return;
		if(ipcbus_poll(bus,0)<0&&errno!=EINTR)return;
		if(!ready[0].revents)continue;
		char command;
		if(read(commands,&command,1)!=1)return;
		answer=fake_conf_emit(channel,command=='o'?"/boot/menu/order":"/boot/menu/hidden")!=0;
		if(write(answers,&answer,1)!=1)return;
	}
}

/*
 * confd is another process and stays root. A thread would share the callers'
 * credential changes, and a bus made by root cannot receive after one.
 */
static int fake_conf_start(void){
	int commands[2],answers[2];
	char answer=1;
	if(fake_conf_pid>0)return 0;
	fake_conf=mmap(NULL,sizeof(*fake_conf),PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
	if(fake_conf==MAP_FAILED||pipe2(commands,O_CLOEXEC)<0||pipe2(answers,O_CLOEXEC)<0)return -1;
	if(!(fake_conf_pid=fork())){
		close(commands[1]),close(answers[0]);
		fake_conf_serve(commands[0],answers[1]);
		_exit(0);
	}
	close(commands[0]),close(answers[1]);
	fake_conf_commands=commands[1];
	fake_conf_answers=answers[0];
	return fake_conf_pid>0&&read(fake_conf_answers,&answer,1)==1&&!answer?0:-1;
}

static void fake_conf_end(void){
	if(fake_conf_pid<=0)return;
	close(fake_conf_commands),close(fake_conf_answers);
	while(waitpid(fake_conf_pid,NULL,0)<0&&errno==EINTR){}
}

static int fake_conf_publish(const char*path){
	char command=strcmp(path,"/boot/menu/order")?'h':'o',answer=1;
	if(write(fake_conf_commands,&command,1)!=1||read(fake_conf_answers,&answer,1)!=1)return -1;
	return answer?-1:0;
}

static const bootmgrd_ops fake_ops={
	.scan=fake_scan,
	.boot=fake_boot,
	.efi_variables=fake_variables,
	.efi_set_variable=fake_set_variable,
	.update_items=fake_update_items,
	.read_items=fake_read_items,
	.efi=TEST_EFI,
	.devices=TEST_DEVICES,
	.block=TEST_BLOCK,
};

static int set_devices(int64_t generation){
	ipcbus_writer writer;
	int result;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_int(&writer,generation);
	if(devices<0)result=devices=ipcbus_create_property_writer(
		client,TEST_DEVICES,BOOTMGRD_DEVICES_NAME,IPCBUS_PROP_READONLY,&writer,NULL,NULL
	);
	else result=ipcbus_property_set_writer(devices,&writer);
	ipcbus_writer_fini(&writer);
	return result<0?-1:0;
}

static int set_runtimes(int64_t state){
	ipcbus_writer writer;
	int result;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_array_begin(&writer);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"id");
	ipcbus_write_int(&writer,1);
	ipcbus_write_key(&writer,"generation");
	ipcbus_write_int(&writer,2);
	ipcbus_write_key(&writer,"physical_start");
	ipcbus_write_int(&writer,0x100000);
	ipcbus_write_key(&writer,"pages");
	ipcbus_write_int(&writer,8);
	ipcbus_write_key(&writer,"free_pages");
	ipcbus_write_int(&writer,4);
	ipcbus_write_key(&writer,"memory_generation");
	ipcbus_write_int(&writer,3);
	ipcbus_write_key(&writer,"state");
	ipcbus_write_int(&writer,state);
	ipcbus_write_key(&writer,"execution");
	ipcbus_write_int(&writer,1);
	ipcbus_write_map_end(&writer);
	ipcbus_write_array_end(&writer);
	if(runtimes<0)result=runtimes=ipcbus_create_property_writer(
		client,TEST_EFI,"Runtimes",IPCBUS_PROP_READONLY,&writer,NULL,NULL);
	else result=ipcbus_property_set_writer(runtimes,&writer);
	ipcbus_writer_fini(&writer);
	return result<0?-1:0;
}

/* The runtime list bootmgrd shares with the menu, without the kernel's private fields. */
static bool runtime_summary(int64_t *state,ipcbus_result *result){
	ipcbus_view item;
	int64_t id,generation,execution;
	if(ipcbus_read_property(client,TEST_PATH,"Runtimes",result)<0)return false;
	if(ipcbus_view_type(result->value)!=IPCBUS_TYPE_ARRAY||ipcbus_view_count(result->value)!=1)return false;
	item=ipcbus_view_at(result->value,0);
	if(!ipcbus_view_int(ipcbus_view_get(item,"id"),&id)||
	   !ipcbus_view_int(ipcbus_view_get(item,"generation"),&generation)||
	   !ipcbus_view_int(ipcbus_view_get(item,"execution"),&execution)||
	   !ipcbus_view_int(ipcbus_view_get(item,"state"),state))return false;
	return !ipcbus_view_get(item,"physical_start").at&&!ipcbus_view_get(item,"pages").at&&
		!ipcbus_view_get(item,"free_pages").at&&!ipcbus_view_get(item,"memory_generation").at;
}

/* What the daemon publishes now, read as the Boot Menu reads it. */
static int read_entries(bootmenu_list*list,uint64_t*generation){
	ipcbus_result result={0};
	int r;
	bootmenu_list_clear(list);
	if(ipcbus_read_property(client,TEST_PATH,BOOTMGR_ENTRIES,&result)<0)return -1;
	r=bootmenu_wire_read(result.value,generation,list);
	ipcbus_result_release(client,&result);
	return r;
}

static bool default_is(const char*wanted){
	ipcbus_result result={0};
	if(ipcbus_read_property(client,TEST_PATH,BOOTMGR_DEFAULT_ENTRY,&result)<0)return false;
	const char*id=ipcbus_view_string(result.value,NULL);
	bool same=id&&!strcmp(id,wanted);
	ipcbus_result_release(client,&result);
	return same;
}

static bool cancelled_is(bool wanted){
	ipcbus_result result={0};
	bool value=!wanted;
	if(ipcbus_read_property(client,TEST_PATH,BOOTMGR_AUTOBOOT_CANCELLED,&result)<0)return false;
	bool same=ipcbus_view_bool(result.value,&value)&&value==wanted;
	ipcbus_result_release(client,&result);
	return same;
}

/* Steps the daemon until its entries reach generation. */
static uint64_t wait_generation(uint64_t wanted){
	test_wait_while(server.generation<wanted)if(bootmgrd_step(&server,-1)<0)break;
	return server.generation;
}

static void test_config_watch(void){
	bootmenu_list list={0};
	uint64_t generation=0;
	unsigned scans=scan_calls;
	strlcpy(fake_conf->order,"disk2,disk0",sizeof(fake_conf->order));
	strlcpy(fake_conf->hidden,"disk1",sizeof(fake_conf->hidden));
	check(server.config_watch>=0&&fake_conf_publish("/boot/menu/hidden")==0,
		"bootmgrd subscribes to system configuration changes");
	check(bootmgrd_step(&server,100)==0&&scan_calls>scans,
		"a /boot/menu event wakes bootmgrd and rescans entries");
	check(read_entries(&list,&generation)==0&&
		!strcmp(list.order,"disk2,disk0")&&!strcmp(list.hidden,"disk1"),
		"runtime order and hidden policy reach published Entries");
	bootmenu_list_clear(&list);
	fake_conf->order[0]=fake_conf->hidden[0]=0;
	scans=scan_calls;
	(void)fake_conf_publish("/boot/menu/order");
	(void)bootmgrd_step(&server,100);
	check(scan_calls>scans,"clearing menu policy also wakes bootmgrd");
}

typedef struct call_reply{
	bool done;
	int32_t status;
	int64_t exit_code;
	int64_t efi_status;
	char variable[32];
	size_t variable_count;
	bool variable_data;
	bool vendor_variable;
	bool order_variable;
	bool partial_write;
}call_reply;

static void debug_efi_failure(const char*what,const call_reply*reply){
	fprintf(stderr,"bootmgrd EFI %s: done=%d status=%d calls=%u forwarded=%u last=%s first=%s second=%s\n",
		what,reply->done,reply->status,set_calls,set_names_count,
		set_variable[0]?set_variable:"(none)",
		set_names_count?set_names[0]:"(none)",
		set_names_count>1?set_names[1]:"(none)");
}

static void on_reply(int bus,int async,const ipcbus_message*message,void*userdata){
	call_reply*reply=userdata;
	(void)bus,(void)async;
	reply->done=true;
	reply->status=message->error?-message->error:message->status;
	const char*error_name=ipcbus_error_name(message->value,message->flags,NULL);
	reply->partial_write=error_name&&
		!strcmp(error_name,"org.auxiliaryos.bootmgr.Error.PartialWrite");
	(void)ipcbus_view_int(ipcbus_view_get(message->value,"exit_code"),&reply->exit_code);
	(void)ipcbus_view_int(ipcbus_view_get(message->value,"status"),&reply->efi_status);
	ipcbus_view variables=ipcbus_view_get(message->value,"Variables");
	const char*name=ipcbus_view_string(ipcbus_view_get(ipcbus_view_at(variables,0),"Name"),NULL);
	if(name)snprintf(reply->variable,sizeof(reply->variable),"%s",name);
	reply->variable_count=ipcbus_view_count(variables);
	for(size_t i=0;i<ipcbus_view_count(variables);i++){
		ipcbus_view item=ipcbus_view_at(variables,i);
		const char*item_name=ipcbus_view_string(ipcbus_view_get(item,"Name"),NULL);
		if(ipcbus_view_get(item,"Data").at)reply->variable_data=true;
		if(item_name&&(!strcmp(item_name,"TestVar")||!strcmp(item_name,"VendorVar")))
			reply->vendor_variable=true;
		if(item_name&&!strcmp(item_name,"BootOrder"))reply->order_variable=true;
	}
}

/*
 * A bus pool maps only for the identity that made the bus, so another identity
 * calls through a bus of its own and the daemon only runs as root.
 */
static int root_client=-1;

static bool use_own_client(void){
	int bus=ipcbus_create();
	if(bus<0)return false;
	root_client=client;
	client=bus;
	return true;
}

static bool become_root(void){
	return !seteuid(0)&&!setgid(0)&&!setgroups(0,NULL);
}

static bool drop_to(gid_t gid,bool group_member){
	gid_t groups[1]={gid};
	return !setgroups(group_member?1U:0U,groups)&&
		!setgid(group_member?gid:(gid_t)65534)&&!seteuid(65534)&&use_own_client();
}

static bool restore_root(void){
	if(!become_root())return false;
	if(root_client<0)return true;
	(void)ipcbus_destroy(client);
	client=root_client;
	root_client=-1;
	return true;
}

static void serve(int timeout_ms){
	uid_t uid=geteuid();
	gid_t gid=getegid(),groups[1];
	int count=getgroups(1,groups);
	if(!uid){
		(void)bootmgrd_step(&server,timeout_ms);
		return;
	}
	check(count>=0&&become_root(),"the daemon runs as root");
	(void)bootmgrd_step(&server,timeout_ms);
	check(!setgroups((size_t)count,groups)&&!setgid(gid)&&!seteuid(uid),"the caller gets its identity back");
}

static bool read_dma_handoff(const char*path,char mode[9]){
	ipcbus_result result={0};
	const char*text;
	size_t length;
	if(ipcbus_read_property(client,path,"DmaHandoff",&result)<0)return false;
	text=ipcbus_view_string(result.value,&length);
	bool valid=text&&length<9;
	if(valid){
		memcpy(mode,text,length);
		mode[length]=0;
	}
	ipcbus_result_release(client,&result);
	return valid;
}

static int write_dma_handoff(const char*path,const char*mode){
	ipcbus_value*value=mode?ipcbus_value_string(mode):ipcbus_value_int(1);
	if(!value)return -1;
	int r=ipcbus_write_property(client,path,"DmaHandoff",value);
	int saved=errno;
	ipcbus_value_free(value);
	errno=saved;
	return r;
}

static void test_kernel_dma_handoff(void){
	const char*path="/kernel/efi";
	char initial[9],mode[9];
	if(!read_dma_handoff(path,initial)){
		check(false,"read the kernel DMA handoff mode");
		return;
	}
	check(!strcmp(initial,"unmap")||!strcmp(initial,"identity"),"read a valid initial DMA handoff mode");
	printf("bootmgrd selftest: initial DMA handoff %s\n",initial);
	static aux_efi_run_request request;
	memset(&request,0,sizeof(request));
	request.id=1;
	strcpy(request.path,"/no-such-dma-handoff-test.efi");
	request.dma_handoff=!strcmp(initial,"identity")?
		AUX_EFI_DMA_HANDOFF_UNMAP:AUX_EFI_DMA_HANDOFF_IDENTITY;
	check(aux_efi_run(client,&request)<0&&errno==ENOENT,"an EFI run accepts the scoped DMA mode");
	check(read_dma_handoff(path,mode)&&!strcmp(mode,initial),"a failed EFI run keeps the global DMA mode");
	check(write_dma_handoff(path,"identity")==0&&read_dma_handoff(path,mode)&&!strcmp(mode,"identity"),
		"root can select identity DMA handoff");
	check(write_dma_handoff(path,"unmapped")<0&&errno==EINVAL,"reject an unknown DMA handoff mode");
	check(write_dma_handoff(path,NULL)<0&&errno==EINVAL,"reject a nonstring DMA handoff mode");
	check(read_dma_handoff(path,mode)&&!strcmp(mode,"identity"),"rejected writes leave the mode intact");
	bool dropped=drop_to(BOOTMGRD_BOOT_GID,true);
	check(dropped,"drop to the boot group for the DMA handoff permission test");
	if(dropped){
		check(read_dma_handoff(path,mode)&&!strcmp(mode,"identity"),"unprivileged callers can read the DMA mode");
		check(write_dma_handoff(path,"unmap")<0&&errno==EACCES,"only root can change the DMA mode");
	}
	check(restore_root(),"restore root after testing DMA handoff permissions");
	check(write_dma_handoff(path,"unmap")==0&&read_dma_handoff(path,mode)&&!strcmp(mode,"unmap"),
		"root can select unmapped DMA handoff");
}

static void test_kernel_map_limit(void){
	aux_efi_run_request request={.id=1,.path="/no-such-map-limit-test.efi",.memory_map_limit=1};
	check(aux_efi_run(client,&request)<0&&errno==E2BIG,"an EFI run past the memory map limit is refused");
	request.memory_map_limit=UINT32_MAX;
	check(aux_efi_run(client,&request)<0&&errno==ENOENT,"an EFI run within the memory map limit goes on");
}

static bool group_identity(bool primary,bool supplementary){
	gid_t group=BOOTMGRD_BOOT_GID;
	return !setgroups(supplementary?1U:0U,&group)&&
		!setgid(primary?group:(gid_t)65534)&&!seteuid(65534)&&use_own_client();
}

/*
 * Receiving checks the caller's identity again, so another identity calls from a
 * process that keeps it while this one serves as root.
 */
static noreturn void call_from_child(const char*method,ipcbus_writer*writer,int answer){
	call_reply reply={0};
	int bus=ipcbus_create();
	if(bus<0||ipcbus_call_method_async_writer(bus,TEST_PATH,method,writer,0,on_reply,&reply)<0)
		reply.done=true,reply.status=-errno;
	test_wait_while(!reply.done)(void)ipcbus_poll(bus,20);
	_exit(write(answer,&reply,sizeof(reply))!=(ssize_t)sizeof(reply));
}

static call_reply transact_child(const char*method,ipcbus_writer*writer){
	call_reply reply={0};
	struct pollfd answer={.events=POLLIN};
	int answers[2],status;
	pid_t child;
	if(pipe2(answers,O_CLOEXEC)<0)return (call_reply){.done=true,.status=-errno};
	if((child=fork())<0){
		reply.done=true,reply.status=-errno;
		close(answers[0]),close(answers[1]);
		return reply;
	}
	if(!child)call_from_child(method,writer,answers[1]);
	close(answers[1]);
	answer.fd=answers[0];
	test_wait_while(poll(&answer,1,0)<=0)serve(20);
	/* An end without an answer means that the caller died. */
	if(read(answers[0],&reply,sizeof(reply))!=(ssize_t)sizeof(reply))
		reply=(call_reply){.status=-EPIPE};
	close(answers[0]);
	while(waitpid(child,&status,0)<0&&errno==EINTR);
	return reply;
}

/* Sends one call to the daemon and runs both ends until it answers. */
static call_reply transact(const char*method,ipcbus_writer*writer){
	call_reply reply={0};
	if(geteuid())reply=transact_child(method,writer);
	else if(ipcbus_call_method_async_writer(client,TEST_PATH,method,writer,0,on_reply,&reply)<0)
		reply.done=true,reply.status=-errno;
	else test_wait_while(!reply.done){
		serve(20);
		(void)ipcbus_poll(client,0);
	}
	ipcbus_writer_fini(writer);
	return reply;
}

static call_reply call(const char*method,const char*id){
	ipcbus_writer writer;
	ipcbus_writer_init(&writer,NULL,0);
	if(id){
		ipcbus_write_map_begin(&writer);
		ipcbus_write_key(&writer,"id");
		ipcbus_write_string(&writer,id);
		ipcbus_write_map_end(&writer);
	}
	return transact(method,&writer);
}

typedef struct efi_write{
	const char*name;
	const void*guid;
	size_t guid_len;
	const void*data;
	size_t data_len;
	int64_t attributes;
	bool has_attributes,data_null,data_string,no_data,extra,duplicate;
}efi_write;

static call_reply set_efi(const efi_write*write){
	ipcbus_writer writer;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	if(write->name){
		ipcbus_write_key(&writer,"Name");
		ipcbus_write_string(&writer,write->name);
	}
	if(write->guid){
		ipcbus_write_key(&writer,"Guid");
		ipcbus_write_blob(&writer,write->guid,write->guid_len);
	}
	if(write->has_attributes){
		ipcbus_write_key(&writer,"Attributes");
		ipcbus_write_int(&writer,write->attributes);
	}
	if(write->data_string){
		ipcbus_write_key(&writer,"Data");
		ipcbus_write_string(&writer,"value");
	}else if(write->data_null){
		ipcbus_write_key(&writer,"Data");
		ipcbus_write_null(&writer);
	}else if(!write->no_data){
		ipcbus_write_key(&writer,"Data");
		ipcbus_write_blob(&writer,write->data,write->data_len);
	}
	if(write->duplicate){
		ipcbus_write_key(&writer,"Name");
		ipcbus_write_string(&writer,write->name);
	}
	if(write->extra){
		ipcbus_write_key(&writer,"Extra");
		ipcbus_write_int(&writer,1);
	}
	ipcbus_write_map_end(&writer);
	return transact("EfiSetVariable",&writer);
}

static call_reply set_efi_batch(const efi_write*first,const efi_write*second){
	const efi_write*writes[]={first,second};
	ipcbus_writer writer;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"Variables");
	ipcbus_write_array_begin(&writer);
	for(size_t index=0;index<2;index++){
		const efi_write*write=writes[index];
		if(!write)continue;
		ipcbus_write_map_begin(&writer);
		ipcbus_write_key(&writer,"Name");
		ipcbus_write_string(&writer,write->name);
		ipcbus_write_key(&writer,"Guid");
		ipcbus_write_blob(&writer,write->guid,write->guid_len);
		ipcbus_write_key(&writer,"Attributes");
		ipcbus_write_int(&writer,write->attributes);
		ipcbus_write_key(&writer,"Data");
		if(write->data_null)ipcbus_write_null(&writer);
		else ipcbus_write_blob(&writer,write->data,write->data_len);
		ipcbus_write_map_end(&writer);
	}
	ipcbus_write_array_end(&writer);
	ipcbus_write_map_end(&writer);
	return transact("EfiSetVariables",&writer);
}

static call_reply set_efi_batch_invalid(bool missing,size_t count){
	ipcbus_writer writer;
	const uint8_t next[]={0,0};
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	if(!missing){
		ipcbus_write_key(&writer,"Variables");
		ipcbus_write_array_begin(&writer);
		for(size_t index=0;index<count;index++){
			ipcbus_write_map_begin(&writer);
			ipcbus_write_key(&writer,"Name");
			ipcbus_write_string(&writer,"BootNext");
			ipcbus_write_key(&writer,"Guid");
			ipcbus_write_blob(&writer,global_guid,sizeof(global_guid));
			ipcbus_write_key(&writer,"Attributes");
			ipcbus_write_int(&writer,7);
			ipcbus_write_key(&writer,"Data");
			ipcbus_write_blob(&writer,next,sizeof(next));
			ipcbus_write_map_end(&writer);
		}
		ipcbus_write_array_end(&writer);
	}
	ipcbus_write_map_end(&writer);
	return transact("EfiSetVariables",&writer);
}

static void rejected(const efi_write*write,int status,const char*what){
	call_reply reply;
	set_variable[0]=0;
	reply=set_efi(write);
	if(!reply.done||reply.status!=status||set_variable[0])
		printf("  %s: done %d, status %d, forwarded %s\n",what,reply.done,
			reply.status,set_variable[0]?set_variable:"nothing");
	check(reply.done&&reply.status==status&&!set_variable[0],what);
}

static void test_entries(void){
	bootmenu_list list={0};
	uint64_t generation=0;
	call_reply next_reply;
	disks=1;
	for(unsigned disk=0;disk<3;disk++){
		check(fake_block(disk,true)>=0&&fake_block(disk,false)>=0,
			"the test publishes a disk and partition identity");
	}
	check(set_devices(1)==0,"the test counts its own devices");
	check(fake_conf_start()==0,"the test provides confd's Get and WatchNamespace methods");
	check(bootmgrd_open(&server,TEST_PATH,&fake_ops)==0,"the daemon serves once its first scan is done");
	{
		ipcbus_result result={0};
		check(drop_to(BOOTMGRD_BOOT_GID,false),"an unprivileged process at startup");
		check(ipcbus_read_property(client,TEST_PATH,"Runtimes",&result)<0&&errno==EACCES,
			"the initial runtime summary already has the boot group permission");
		ipcbus_result_release(client,&result);
		check(restore_root(),"restore root after checking the initial permission");
	}
	check(read_entries(&list,&generation)==0&&generation==1&&list.count==1,"the first scan is published");
	if(list.count==1)check(
		!strcmp(list.entries[0].id,"disk0")&&!strcmp(list.entries[0].title,"Disk 0")&&
		!strcmp(list.entries[0].icon,"distributor-logo-debian")&&!strcmp(list.entries[0].backend,"uefi")&&
		list.entries[0].action==BOOTMENU_ACTION_EFI&&!list.entries[0].path[0],
		"an entry carries what a menu shows of it, and not its image's path"
	);
	check(list.count==1&&list.entries[0].boot_number_valid&&list.entries[0].boot_number==0,
		"the daemon maps the firmware boot number");
	check(default_is(""),"without a wish there is no default entry");
	if(server.list.count==1){
		bootmenu_entry*entry=&server.list.entries[0];
		/* All of it is compared, also what is behind the end of a string. */
		static bootmenu_entry found;
		found=*entry;
		strlcpy(entry->id,"windows:dm-1p3",sizeof(entry->id));
		check(!bootmgrd_set_wish(&server,&(bootmenu_wish){.kind=BOOTMENU_WISH_FILE,.text="/auxos/disks/a.vhdx"})&&default_is(""),
			"nor while the disk that is wished for is not there");
		strlcpy(entry->image,"/auxos/disks/a.vhdx",sizeof(entry->image));
		check(!bootmgrd_set_policy(&server,&(bootmenu_view_policy){0})&&default_is("windows:dm-1p3"),
			"the default entry is told once it is there");
		int handle=server.default_entry;
		server.default_entry=INT_MAX;
		check(bootmgrd_set_wish(&server,&(bootmenu_wish){0})<0&&default_is("windows:dm-1p3"),
			"a default entry that cannot be told is reported");
		server.default_entry=handle;
		*entry=found;
		uint64_t before=server.generation;
		check(!bootmgrd_scan(&server)&&server.generation==before&&default_is(""),
			"and told by the next scan, though it finds the same entries");
	}
	check(bootmgrd_set_policy(&server,&(bootmenu_view_policy){
		.order="disk1,disk0",.hidden="disk2",.next_id="disk1"
	})==0&&read_entries(&list,&generation)==0&&
		!strcmp(list.order,"disk1,disk0")&&!strcmp(list.hidden,"disk2")&&
		!strcmp(list.next_id,"disk1"),
		"bootmgrd publishes one source policy with its entries");
	check(list.count==1&&list.entries[0].boot_number_valid&&
		list.entries[0].boot_number==0,
		"policy refresh preserves the firmware boot number");
	disks=3;
	check(set_devices(2)==0&&wait_generation(2)==2,"a device coming makes it scan again");
	check(read_entries(&list,&generation)==0&&generation==2&&list.count==3,
		"what the new scan found is published");
	check(list.count==3&&list.entries[0].boot_number_valid&&list.entries[0].boot_number==0&&
		list.entries[1].boot_number_valid&&list.entries[1].boot_number==1&&
		!list.entries[2].boot_number_valid,
		"complete paths map their firmware number and leave unmatched entries unnumbered");
	fake_wrong_partition=true;
	set_calls=0,set_variable[0]=0;
	next_reply=call("SetNextBoot","disk0");
	check(next_reply.done&&next_reply.status==-ENOENT&&!set_calls&&!set_variable[0],
		"SetNextBoot rejects a stale mapping after Boot0000 changes partition");
	fake_wrong_partition=false;
	(void)call("Rescan",NULL);
	check(!list.entries[2].boot_number_valid,
		"lowercase Boot hex does not alias an uppercase firmware variable");
	check(!list.entries[2].boot_number_valid&&!list.entries[2].boot_number,
		"an unmatched backend entry does not invent a firmware number");
	disks=2;
	fake_same_loader=true;
	(void)call("Rescan",NULL);
	check(read_entries(&list,&generation)==0&&list.count==2&&
		list.entries[0].boot_number_valid&&list.entries[0].boot_number==0&&
		list.entries[1].boot_number_valid&&list.entries[1].boot_number==1,
		"same loader paths on two partitions retain distinct firmware numbers");
	fake_same_loader=false;
	disks=1;
	fake_wrong_partition=true;
	(void)call("Rescan",NULL);
	check(read_entries(&list,&generation)==0&&list.count==1&&!list.entries[0].boot_number_valid,
		"the same loader path on another partition is not mapped");
	fake_wrong_partition=false;
	(void)call("Rescan",NULL);
	disks=3;
	(void)call("Rescan",NULL);
	generation=server.generation;
	check(set_devices(3)==0&&!bootmgrd_step(&server,20)&&!bootmgrd_step(&server,20)&&server.generation==generation&&
		!server.rescan,"a scan that finds the same entries publishes nothing new");
	disks=0;
	check(call("Rescan",NULL).status==0&&server.generation==generation+1&&read_entries(&list,&generation)==0&&!list.count,
		"Rescan scans when asked");
	disks=3;
	(void)call("Rescan",NULL);
	check(bootmgrd_set_policy(&server,&(bootmenu_view_policy){.next_id="disk0"})==0&&
		call("SetNextBoot","disk0").status==0&&!strcmp(set_variable,"BootNext")&&
		set_data_len==2&&!set_data[0]&&!set_data[1]&&!server.list.next_id[0],
		"SetNextBoot writes the mapped number through bootmgrd and consumes its matching next ID");
	fake_mbr_disk=3,fake_option0_disk=3,disks=4;
	check(fake_block(3,true)>=0&&fake_block(3,false)>=0,
		"the test publishes MBR partition identity");
	(void)call("Rescan",NULL);
	check(read_entries(&list,&generation)==0&&list.count==4&&
		list.entries[3].boot_number_valid&&list.entries[3].boot_number==0,
		"a complete MBR device path maps to its firmware number");
	fake_mbr_disk=-1,fake_unpartitioned_disk=4,fake_option0_disk=4,disks=5;
	check(fake_block(4,true)>=0&&fake_block(4,false)>=0,
		"the test publishes an unpartitioned FAT disk identity");
	(void)call("Rescan",NULL);
	check(read_entries(&list,&generation)==0&&list.count==5&&
		list.entries[4].boot_number_valid&&list.entries[4].boot_number==0,
		"an unpartitioned FAT device path maps without an HD node");
	fake_unpartitioned_disk=-1,fake_option0_disk=0,disks=3;
	(void)call("Rescan",NULL);
	test_config_watch();
	bootmenu_list_clear(&list);
}

/* A disk may come, be passed over by a scan, and get its record later: then nothing but Rescan tells of it. */
static void test_late_record(void){
	bootmenu_list list={0};
	uint64_t generation=0;
	int gate[2]={-1,-1};
	bool started;
	call_reply reply;
	disks=3;
	(void)call("Rescan",NULL);
	disks=4;
	check(!bootmgrd_step(&server,20)&&read_entries(&list,&generation)==0&&list.count==3,
		"without an event nothing is scanned again");
	check(call("Rescan",NULL).status==0&&read_entries(&list,&generation)==0&&list.count==4,
		"Rescan finds what got its record after the scan");
	disks=3;
	(void)call("Rescan",NULL);
	check(!pipe(gate),"a pipe for the image to wait on");
	fake_boot_gate=gate[0];
	started=server.list.count&&!bootmgrd_start(&server,&server.list.entries[0]);
	fake_boot_gate=-1;
	disks=4;
	reply=call("Rescan",NULL);
	check(started&&reply.done&&reply.status==-EBUSY&&server.child>0&&server.list.count==3,
		"Rescan is refused while an image is started");
	check(write(gate[1],"",1)==1,"let the image return");
	test_wait_while(server.child||server.rescan)if(bootmgrd_step(&server,20)<0)break;
	check(!server.child&&read_entries(&list,&generation)==0&&list.count==4,
		"and is done once the image has returned");
	if(gate[0]>=0)close(gate[0]);
	if(gate[1]>=0)close(gate[1]);
	disks=3;
	(void)call("Rescan",NULL);
	bootmenu_list_clear(&list);
}

static void test_autoboot(void){
	char entry[BOOTMENU_ID_MAX];
	unsigned delay=0;
	uint64_t deadline;
	bool dropped;
	call_reply reply;
	check(bootmgrd_autoboot_parse(
		"console=ttyS0 bootmgr.autoboot=windows:sda17 bootmgr.autoboot_delay=3",
		entry,sizeof(entry),&delay)==0&&!strcmp(entry,"windows:sda17")&&delay==3,
		"parse the unattended boot target and delay");
	check(bootmgrd_autoboot_parse(
		"bootmgr.autoboot=windows:sda17 bootmgr.autoboot_delay=bad",
		entry,sizeof(entry),&delay)==EINVAL,
		"reject an invalid unattended boot delay");
	strlcpy(server.autoboot_id,"disk0",sizeof(server.autoboot_id));
	server.autoboot_deadline_ms=0;
	server.autoboot_wait_deadline_ms=0;
	server.autoboot_pending=true;
	server.autoboot_started=false;
	server.autoboot_failed=false;
	server.autoboot_waiting=false;
	{
		check(cancelled_is(false),"nobody has cancelled the automatic start yet");
		reply=call("CancelAutoboot",NULL);
		check(reply.done&&!reply.status&&!server.autoboot_pending,
			"the boot menu cancels the daemon's pending autoboot");
		check(cancelled_is(true),"and a menu that counts down itself is told");
	}
	(void)bootmgrd_step(&server,0);
	check(!server.child&&!server.autoboot_failed,
		"a cancelled autoboot does not start or reboot at its deadline");
	{
		ipcbus_writer writer;
		ipcbus_writer_init(&writer,NULL,0);
		ipcbus_write_map_begin(&writer);
		ipcbus_write_key(&writer,"id");ipcbus_write_string(&writer,"disk0");
		ipcbus_write_key(&writer,"automatic");ipcbus_write_bool(&writer,true);
		ipcbus_write_map_end(&writer);
		reply=transact("Boot",&writer);
		check(reply.done&&reply.status==-ECANCELED&&!server.child,
			"nor does the menu's own countdown start one that it asks for too late");
	}
	strlcpy(server.autoboot_id,"disk0",sizeof(server.autoboot_id));
	/* Later than any wait of this test, however long the system has been up. */
	deadline=test_wait_now()+2*TEST_WAIT_MS;
	server.autoboot_deadline_ms=deadline;
	server.autoboot_pending=true;
	server.autoboot_cancelled=false;
	dropped=drop_to(BOOTMGRD_BOOT_GID,true);
	check(dropped,"drop to the boot group for the CancelAutoboot ACL test");
	if(dropped){
		reply=call("CancelAutoboot",NULL);
		check(reply.done&&!reply.status&&!server.autoboot_pending&&
			server.autoboot_cancelled,"the boot group may cancel autoboot");
	}
	check(restore_root(),"restore root after the allowed cancellation");
	server.autoboot_deadline_ms=deadline;
	server.autoboot_pending=true;
	server.autoboot_cancelled=false;
	dropped=drop_to(BOOTMGRD_BOOT_GID,false);
	check(dropped,"drop outside the boot group for the CancelAutoboot ACL test");
	if(dropped){
		reply=call("CancelAutoboot",NULL);
		check(reply.done&&reply.status==-EACCES&&server.autoboot_pending&&
			server.autoboot_deadline_ms==deadline&&!server.autoboot_cancelled,
			"an unprivileged caller is rejected and the timer remains armed");
	}
	check(restore_root(),"restore root after the denied cancellation");
	strlcpy(server.autoboot_id,"disk0",sizeof(server.autoboot_id));
	server.autoboot_deadline_ms=0;
	server.autoboot_wait_deadline_ms=0;
	server.autoboot_pending=true;
	server.autoboot_started=false;
	server.autoboot_failed=false;
	server.autoboot_waiting=false;
	check(!bootmgrd_step(&server,0)&&server.autoboot_started&&server.child>0,
		"start unattended boot from bootmgrd without a GUI");
	reply=call("CancelAutoboot",NULL);
	/* The image may have returned by the time the refusal arrives. */
	check(reply.done&&reply.status==-EBUSY&&!server.autoboot_cancelled,
		"CancelAutoboot rejects a request after unattended boot has started");
	test_wait_while(server.child)if(bootmgrd_step(&server,20)<0)break;
	check(!server.child&&server.autoboot_failed,
		"a returned unattended image logs failure and stays at the boot menu");
	strlcpy(server.autoboot_id,"missing",sizeof(server.autoboot_id));
	server.autoboot_deadline_ms=0;
	server.autoboot_wait_deadline_ms=0;
	server.autoboot_pending=true;
	server.autoboot_started=false;
	server.autoboot_failed=false;
	server.autoboot_waiting=true;
	check(!bootmgrd_step(&server,0)&&!server.autoboot_pending&&server.autoboot_failed,
		"an exhausted autoboot enumeration window stops without rebooting");
	strlcpy(server.autoboot_id,"disk0",sizeof(server.autoboot_id));
	server.autoboot_deadline_ms=0;
	server.autoboot_wait_deadline_ms=0;
	server.autoboot_pending=true;
	server.autoboot_started=false;
	server.autoboot_failed=false;
	server.autoboot_waiting=false;
	server.rescan=true;
	disks=0;
	check(!bootmgrd_step(&server,0)&&server.autoboot_waiting&&server.autoboot_pending,
		"a missing autoboot entry enters an event-driven enumeration wait");
	disks=1;
	check(set_devices(4)==0&&!bootmgrd_step(&server,100)&&server.autoboot_started&&
		!server.autoboot_pending&&server.child>0,
		"an entry found by an event rescan starts without waiting for the deadline");
	test_wait_while(server.child)if(bootmgrd_step(&server,20)<0)break;
	disks=3;
	(void)call("Rescan",NULL);
}

static void test_boot(void){
	ipcbus_result result={0};
	int64_t state=0;
	uid_t saved;
	unsigned calls;
	call_reply reply=call("Boot","disk0");
	check(reply.done&&reply.status==0&&reply.exit_code==7&&(uint64_t)reply.efi_status==UINT64_C(0x800000000000000e),
		"Boot answers with what the image returned");
	check(!server.child&&server.child_pipe<0,"the child that started it is gone");
	reply=call("Boot","disk1");
	check(reply.done&&reply.status==-EIO,"an image that cannot start answers with why");
	reply=call("Boot","missing");
	check(reply.done&&reply.status==-ENOENT,"an id nobody found is not found");
	reply=call("Boot",NULL);
	check(reply.done&&reply.status==-EINVAL,"Boot needs an id");
	check(runtime_summary(&state,&result)&&state==1,
		"bootmgrd publishes only the EFI runtime fields the menu may use");
	ipcbus_result_release(client,&result);
	check(set_runtimes(2)==0,"a runtime changes in the kernel");
	ipcbus_value*event=ipcbus_value_int(1);
	check(event&&ipcbus_send_channel(efi_changed,event)==0,"the kernel announces it");
	ipcbus_value_free(event);
	test_wait_while(state==1){
		if(bootmgrd_step(&server,0)<0)break;
		if(!runtime_summary(&state,&result))break;
		ipcbus_result_release(client,&result);
	}
	state=0;
	check(runtime_summary(&state,&result)&&state==2,"and bootmgrd refreshes what it publishes");
	ipcbus_result_release(client,&result);
	saved=geteuid();
	check(drop_to(BOOTMGRD_BOOT_GID,false),"a process outside the boot group");
	calls=*boot_calls;
	item_calls=0;item_reads=0;
	reply=call("ReadItems",NULL);
	check(reply.done&&reply.status==-EACCES&&!item_reads,
		"a process outside the boot group cannot read boot items");
	reply=call("UpdateItems","ignored");
	check(reply.done&&reply.status==-EACCES&&!item_calls,
		"a process outside the boot group cannot change boot items");
	reply=call("Boot","disk0");
	check(reply.done&&reply.status==-EACCES,"cannot hand the machine to another OS");
	check(*boot_calls==calls,"and never starts an image for it");
	check(ipcbus_read_property(client,TEST_PATH,"Runtimes",&result)<0&&errno==EACCES,
		"nor read where the EFI runtime is in memory");
	check(restore_root(),"the test restores its own user");
	check(drop_to(BOOTMGRD_BOOT_GID,true),"a member of the boot group");
	reply=call("ReadItems",NULL);
	check(reply.done&&reply.status==0&&item_reads==1,
		"the boot group reads boot items through the daemon backend");
	reply=call("UpdateItems","ignored");
	check(reply.done&&reply.status==0&&item_calls==1,
		"the boot group changes boot items through the daemon backend");
	reply=call("Boot","disk0");
	check(reply.done&&reply.status==0&&reply.exit_code==7,
		"starts an entry through bootmgrd without /kernel/efi");
	check(*boot_calls==calls+1,"and starts it exactly once");
	check(runtime_summary(&state,&result)&&state==2,"and sees the runtimes it may use");
	ipcbus_result_release(client,&result);
	check(restore_root(),"the test returns to its own user");
	(void)saved;
}

static void test_reset(void){
	static bootmenu_entry entry={.action=BOOTMENU_ACTION_EFI};
	int output[2]={-1,-1},saved=-1;
	char log[2048]={0};
	ssize_t length=0;
	int result=-1,error=0;
	strlcpy(entry.path,"/efi/reset.efi",sizeof(entry.path));
	for(unsigned again=0;again<2;again++){
		output[0]=output[1]=-1;saved=-1;
		memset(log,0,sizeof(log));length=0;result=-1;error=0;
		if(pipe(output)<0||(saved=dup(STDERR_FILENO))<0)goto done;
		if(dup2(output[1],STDERR_FILENO)<0)goto done;
		close(output[1]);output[1]=-1;
		errno=0;
		result=bootmgrd_boot_efi_test(&entry,NULL,NULL);
		error=errno;
		fflush(stderr);
		if(dup2(saved,STDERR_FILENO)<0)goto done;
		close(saved);saved=-1;
		length=read(output[0],log,sizeof(log)-1);
done:
		if(saved>=0){(void)dup2(saved,STDERR_FILENO);close(saved);}
		if(output[1]>=0)close(output[1]);
		if(output[0]>=0)close(output[0]);
		if(length>0)log[length]=0;
		errno=error;
		unsigned created=0,restarted=0;
		for(char*at=log;(at=strstr(at,"bootmgrd: created "));at+=8)created++;
		for(char*at=log;(at=strstr(at,"restarting domain"));at+=8)restarted++;
		check(result<0&&error==ELOOP&&created==(again?0U:8U)&&restarted==(again?0U:7U),
			again?"a persisted reset limit stops a later boot before creating a domain":
			"ResetSystem creates eight domains and restarts seven times before its bound");
	}
}

static void test_shutdown(void){
	static bootmenu_entry entry={.action=BOOTMENU_ACTION_EFI};
	int output[2]={-1,-1},saved=-1;
	char log[512]={0};
	ssize_t length=0;
	int result=-1,error=0;
	strlcpy(entry.path,"/efi/shutdown.efi",sizeof(entry.path));
	if(pipe(output)<0||(saved=dup(STDERR_FILENO))<0)goto done;
	if(dup2(output[1],STDERR_FILENO)<0)goto done;
	close(output[1]);output[1]=-1;
	errno=0;
	result=bootmgrd_boot_efi_test(&entry,NULL,NULL);
	error=errno;
	fflush(stderr);
	if(dup2(saved,STDERR_FILENO)<0)goto done;
	close(saved);saved=-1;
	length=read(output[0],log,sizeof(log)-1);
done:
	if(saved>=0){(void)dup2(saved,STDERR_FILENO);close(saved);}
	if(output[1]>=0)close(output[1]);
	if(output[0]>=0)close(output[0]);
	if(length>0)log[length]=0;
	errno=error;
	check(result==0&&strstr(log,"shutting down domain")&&!strstr(log,"restarting domain"),
		"ResetSystem shutdown stops the EFI domain without restarting it");
}

static void test_handoff(void){
	static bootmenu_entry entry={.action=BOOTMENU_ACTION_EFI};
	bool passed=true;
	strlcpy(entry.path,"/efi/globals.efi",sizeof(entry.path));
	for(unsigned attempt=0;attempt<9;attempt++)
		if(bootmgrd_boot_efi_test(&entry,NULL,NULL)<0)passed=false;
	check(passed,"nine normal EFI handoffs do not exhaust the reset budget");
}

/* What the next OS is told about the disk image that it starts from. */
static void test_boot_image(void){
	static const uint8_t partition[16]={0x33,0x22,0x11,0x00,0x55,0x44,0x77,0x66,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
	static const char path[]="/auxos/disks/win 11.vhdx",uuid[]="00112233-4455-6677-8899-AABBccddeeff";
	static const char*const bad[]={"","auxos/a.vhdx","/","//a.vhdx","/auxos//a.vhdx","/auxos/./a.vhdx","/auxos/../a.vhdx","/auxos/"};
	static const struct{
		const char*name;
		const char*label;
		const char*partuuid;
	}disks[]={
		{"sda",NULL,NULL},{"sda9","super","ffffffff-4455-6677-8899-aabbccddeeff"},{"sda10","userdata",uuid},
		{"dm-3p1","userdata",uuid},{"vdisk0p1","userdata",uuid},{"loop0p1","userdata",uuid},{"sdb1","userdata",NULL},
		{"sdc1","userdata",uuid},
	};
	uint8_t data[64],guid[16];
	bool refused=true;
	size_t size=bootmgrd_image_encode(partition,path,data,sizeof(data)),length=sizeof(path)-1U;
	check(size==36U+length&&!memcmp(data,"ABIM\1\0\44\0",8)&&data[8]==size&&!data[9]&&!data[10]&&!data[11]&&
		!memcmp(data+12,"\0\0\0\0",4)&&!memcmp(data+16,partition,16)&&data[32]==length&&!data[33]&&!data[34]&&!data[35]&&
		!memcmp(data+36,path,length),"the image a loader starts from is described as winvdisks reads it");
	static const uint8_t zero_guid[16]={0};
	check(!bootmgrd_image_encode(zero_guid,path,data,sizeof(data)),"an all-zero partition GUID is refused");
	check(!bootmgrd_image_encode(partition,path,data,size-1U),"a path that does not fit is not cut");
	for(size_t i=0;i<sizeof(bad)/sizeof(*bad);i++)if(bootmgrd_image_encode(partition,bad[i],data,sizeof(data)))refused=false;
	check(refused,"a path that is not absolute and plain is refused");
	ipcbus_writer writer;
	const void*bytes=NULL;
	size_t used=0;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_array_begin(&writer);
	for(size_t i=0;i<sizeof(disks)/sizeof(*disks);i++){
		ipcbus_write_map_begin(&writer);
		ipcbus_write_key(&writer,"name");ipcbus_write_string(&writer,disks[i].name);
		ipcbus_write_key(&writer,"label");
		if(disks[i].label)ipcbus_write_string(&writer,disks[i].label);
		else ipcbus_write_null(&writer);
		ipcbus_write_key(&writer,"partuuid");
		if(disks[i].partuuid)ipcbus_write_string(&writer,disks[i].partuuid);
		else ipcbus_write_null(&writer);
		ipcbus_write_map_end(&writer);
	}
	ipcbus_write_array_end(&writer);
	bool ready=!ipcbus_writer_finish(&writer,&bytes,&used);
	check(ready,"make a list of disks");
	if(ready){
		ipcbus_view entries=ipcbus_view_root(bytes,used,NULL);
		memset(guid,0,sizeof(guid));
		check(bootmgrd_image_partition(entries,"sda10",true,guid)==1&&!memcmp(guid,partition,16),
			"a mounted partition is found by its name, with its GUID as the GPT has it");
		check(!bootmgrd_image_partition(entries,"sda",true,guid)&&!bootmgrd_image_partition(entries,"dm-3p1",true,guid),
			"not one without a GUID or in a disk made from a file");
		check(bootmgrd_image_partition(entries,"userdata",false,guid)==2,
			"two physical partitions of one name are both counted");
	}
	ipcbus_writer_fini(&writer);
	aux_efi_domain_request domain={.execution=AUX_EFI_EXECUTION_AUTO};
	int bus=ipcbus_create();
	ipcbus_result result={0};
	static const uint8_t vendor[16]={0x26,0x55,0xad,0x09,0xf4,0xf0,0x99,0x4d,0xb2,0x3d,0x9e,0xcc,0xcd,0xbb,0x23,0x03};
	ready=bus>=0&&!aux_efi_create(bus,&domain);
	check(ready,"create a runtime for a loader");
	if(ready){
		size=bootmgrd_image_encode(partition,path,data,sizeof(data));
		check(!bootmgrd_image_set(bus,domain.info.id,domain.info.generation,data,size),"leave the image in the runtime of the loader");
		check(bootmgrd_image_set(bus,domain.info.id,domain.info.generation+1U,data,size)<0,"not in another one of the same number");
		for(unsigned i=0;i<2U;i++){
			int64_t attributes=0;
			size_t got=0;
			ipcbus_writer_init(&writer,NULL,0);
			ipcbus_write_map_begin(&writer);
			ipcbus_write_key(&writer,"Id");ipcbus_write_int(&writer,i?1:(int64_t)domain.info.id);
			ipcbus_write_key(&writer,"Name");ipcbus_write_string(&writer,"AuxBootImage");
			ipcbus_write_key(&writer,"Guid");ipcbus_write_blob(&writer,vendor,sizeof(vendor));
			ipcbus_write_map_end(&writer);
			int r=ipcbus_call_method_writer(bus,"/kernel/efi/variables","Get",&writer,&result);
			const void*value=r<0||result.status<0?NULL:ipcbus_view_blob(ipcbus_view_get(result.value,"Data"),&got);
			if(i)check(!value,"the default runtime does not have it");
			else check(value&&got==size&&!memcmp(value,data,size)&&
				ipcbus_view_int(ipcbus_view_get(result.value,"Attributes"),&attributes)&&attributes==6,
				"the next OS can read it, and it is not kept in flash");
			ipcbus_result_release(bus,&result);
			ipcbus_writer_fini(&writer);
		}
		(void)aux_efi_destroy(bus,&(aux_efi_domain_request){.id=domain.info.id,.generation=domain.info.generation});
	}
	if(bus>=0)(void)ipcbus_destroy(bus);
	check(bootmgrd_tell_image(-1,"",1,1)==0,"an empty image path does not require a variable");
	check(bootmgrd_tell_image(-1,"auxos/a.vhdx",1,1)==-EINVAL,"telling an invalid image path fails with EINVAL");
	{
		static bootmenu_entry image_entry={.action=BOOTMENU_ACTION_EFI};
		static const char*const fail_images[]={"relative.vhdx","/auxos/disks/copy.vhdx"};
		strlcpy(image_entry.path,"/efi/shutdown.efi",sizeof(image_entry.path));
		for(size_t i=0;i<sizeof(fail_images)/sizeof(*fail_images);i++){
			int output[2]={-1,-1},saved=-1;
			char log[512]={0};
			ssize_t length=0;
			int result=0,error=0;
			strlcpy(image_entry.image,fail_images[i],sizeof(image_entry.image));
			if(pipe(output)==0&&(saved=dup(STDERR_FILENO))>=0){
				if(dup2(output[1],STDERR_FILENO)>=0){
					close(output[1]);output[1]=-1;
					errno=0;
					result=bootmgrd_boot_efi_test(&image_entry,NULL,NULL);
					error=errno;
					fflush(stderr);
					(void)dup2(saved,STDERR_FILENO);
				}
				close(saved);saved=-1;
				length=read(output[0],log,sizeof(log)-1);
			}
			if(output[1]>=0)close(output[1]);
			if(output[0]>=0)close(output[0]);
			if(length>0)log[length]=0;
			check(result<0&&(i?error!=0:error==EINVAL)&&
				strstr(log,"the next OS is not told")&&!strstr(log,"shutting down domain"),
				i?"a disk-image EFI boot aborts before running when AuxBootImage cannot be set":
				"a disk-image EFI boot aborts before running when its image path is invalid");
		}
	}
	{
		char dir[]="/run/bootmgrd-vhdmap-XXXXXX";
		bool made=mkdtemp(dir)!=NULL;
		check(made,"create a temporary vhdmap folder for saved boot-item resolution");
		if(made){
			static boot_item item;
			static bootmenu_entry efi;
			char file[128],oversize[BOOTMENU_IMAGE_MAX+64U];
			FILE*fp;
			snprintf(file,sizeof(file),"%s/dm-1",dir);
			if((fp=fopen(file,"w"))){fputs("sda10 /data/auxos/disks/copy.vhdx\n",fp);fclose(fp);}
			snprintf(file,sizeof(file),"%s/vdisk00",dir);
			if((fp=fopen(file,"w"))){fputs("sda10 /data/auxos/disks/vcopy.vhdx\n",fp);fclose(fp);}
			snprintf(file,sizeof(file),"%s/dm-2",dir);
			memset(oversize,'a',BOOTMENU_IMAGE_MAX);
			oversize[BOOTMENU_IMAGE_MAX]=0;
			if((fp=fopen(file,"w"))){fprintf(fp,"sda10 /data/%s\n",oversize);fclose(fp);}
			memset(&item,0,sizeof(item));
			item.mode=BOOT_ITEM_EFI;
			strlcpy(item.extra.efi.path,"fat://[block:kernel:dm-1p1]/EFI/Microsoft/Boot/bootmgfw.efi",
				sizeof(item.extra.efi.path));
			check(bootmgrd_item_efi_entry_at(dir,&item,&efi)==0&&
				!strcmp(efi.image,"/auxos/disks/copy.vhdx"),
				"a saved EFI boot-item on dm-N resolves its backing disk image");
			strlcpy(item.extra.efi.path,"fat://[block:kernel:vdisk00p1]/EFI/Microsoft/Boot/bootmgfw.efi",
				sizeof(item.extra.efi.path));
			check(bootmgrd_item_efi_entry_at(dir,&item,&efi)==0&&
				!strcmp(efi.image,"/auxos/disks/vcopy.vhdx"),
				"a saved EFI boot-item on vdisk resolves its backing disk image");
			strlcpy(item.extra.efi.path,"fat://[block:kernel:dm-2p1]/EFI/Microsoft/Boot/bootmgfw.efi",
				sizeof(item.extra.efi.path));
			errno=0;
			check(bootmgrd_item_efi_entry_at(dir,&item,&efi)<0&&errno==ENAMETOOLONG,
				"a saved EFI boot-item rejects an oversize backing image path");
			strlcpy(item.extra.efi.path,"fat://[block:kernel:dm-9p1]/EFI/Microsoft/Boot/bootmgfw.efi",
				sizeof(item.extra.efi.path));
			check(bootmgrd_item_efi_entry_at(dir,&item,&efi)==0&&!efi.image[0],
				"a saved EFI boot-item on an unrecorded dm-N is treated as non-image");
			strlcpy(item.extra.efi.path,"fat://[block:kernel:sda1]/EFI/Microsoft/Boot/bootmgfw.efi",
				sizeof(item.extra.efi.path));
			check(bootmgrd_item_efi_entry_at(dir,&item,&efi)==0&&!efi.image[0],
				"a saved EFI boot-item on a physical partition keeps an empty image");
			snprintf(file,sizeof(file),"%s/dm-1",dir);unlink(file);
			snprintf(file,sizeof(file),"%s/vdisk00",dir);unlink(file);
			snprintf(file,sizeof(file),"%s/dm-2",dir);unlink(file);
			rmdir(dir);
		}
	}
}

static void test_malformed_runtime(void){
	ipcbus_writer raw,filtered;
	ipcbus_writer_init(&raw,NULL,0);
	ipcbus_write_array_begin(&raw);
	for(unsigned i=0;i<2;i++){
		ipcbus_write_map_begin(&raw);
		ipcbus_write_key(&raw,"id");ipcbus_write_int(&raw,i);
		if(!i){
			ipcbus_write_key(&raw,"generation");ipcbus_write_int(&raw,1);
			ipcbus_write_key(&raw,"state");ipcbus_write_int(&raw,1);
			ipcbus_write_key(&raw,"execution");ipcbus_write_int(&raw,1);
		}
		ipcbus_write_map_end(&raw);
	}
	ipcbus_write_array_end(&raw);
	check(!ipcbus_property_set_writer(runtimes,&raw),
		"publish a malformed runtime after a valid entry");
	ipcbus_writer_fini(&raw);
	ipcbus_writer_init(&filtered,NULL,0);
	check(bootmgrd_efi_runtimes_at(client,TEST_EFI,&filtered)==-EPROTO,
		"a malformed runtime fails the entire list instead of returning a prefix");
	ipcbus_writer_fini(&filtered);
	check(!set_runtimes(1),"restore the runtime fixture");
}

static void test_efi_api(void){
	test_malformed_runtime();
	static const uint8_t load_option[]={
		0x01,0x00,0x00,0x00,0x04,0x00,
		'X',0,0,0,
		0x7f,0xff,0x04,0x00,
	};
	static const uint8_t invalid_load_option[]={
		0x01,0x00,0x00,0x00,0x04,0x00,
		'X',0,0,0,
	};
	static const uint8_t invalid_end_node[]={
		0x01,0x00,0x00,0x00,0x04,0x00,
		'X',0,0,0,0x04,0x00,0x04,0x00,
	};
	static const uint8_t invalid_option_attributes[]={
		0x01,0x00,0x01,0x00,0x04,0x00,
		'X',0,0,0,0x7f,0xff,0x04,0x00,
	};
	static const uint8_t missing_description_end[]={
		0x01,0x00,0x00,0x00,0x04,0x00,'X',0,
	};
	static const uint8_t invalid_description_high[]={
		0x01,0x00,0x00,0x00,0x04,0x00,
		0x00,0xd8,0,0,0x7f,0xff,0x04,0x00,
	};
	static const uint8_t invalid_description_low[]={
		0x01,0x00,0x00,0x00,0x04,0x00,
		0x00,0xdc,0,0,0x7f,0xff,0x04,0x00,
	};
	static const uint8_t valid_description_pair[]={
		0x01,0x00,0x00,0x00,0x04,0x00,
		0x3d,0xd8,0x00,0xde,0,0,0x7f,0xff,0x04,0x00,
	};
	static const uint8_t invalid_node_length[]={
		0x01,0x00,0x00,0x00,0x04,0x00,
		'X',0,0,0,0x7f,0xff,0xff,0xff,
	};
	static const uint8_t invalid_path_length[]={
		0x01,0x00,0x00,0x00,0xff,0xff,
		'X',0,0,0,0x7f,0xff,0x04,0x00,
	};
	static const uint8_t empty_instance[]={
		1,0,0,0,8,0,0,0,0x7f,1,4,0,0x7f,0xff,4,0,
	};
	static const uint8_t truncated_pci[]={
		1,0,0,0,8,0,0,0,1,1,4,0,0x7f,0xff,4,0,
	};
	static const uint8_t truncated_bbs[]={
		1,0,0,0,8,0,0,0,5,1,4,0,0x7f,0xff,4,0,
	};
	static const uint8_t unterminated_file_path[]={
		1,0,0,0,10,0,0,0,4,4,6,0,'X',0,0x7f,0xff,4,0,
	};
	static const uint8_t valid_uri[]={
		1,0,0,0,16,0,'U',0,0,0,3,0x18,12,0,
		'h','t','t','p',':','/','/','x',0x7f,0xff,4,0,
	};
	static const uint8_t multi_instance[]={
		1,0,0,0,20,0,'X',0,0,0,
		1,1,6,0,0,0,0x7f,1,4,0,
		1,1,6,0,1,0,0x7f,0xff,4,0,
	};
	static const uint8_t multi_instance_no_end[]={
		1,0,0,0,20,0,'X',0,0,0,
		1,1,6,0,0,0,0x7f,1,4,0,
		1,1,6,0,1,0,0x7f,1,4,0,
	};
	static const uint8_t unterminated_bbs[]={
		1,0,0,0,13,0,0,0,5,1,9,0,2,0,0,0,'X',0x7f,0xff,4,0,
	};
	static const uint8_t empty_bbs[]={
		1,0,0,0,12,0,0,0,5,1,8,0,2,0,0,0,0x7f,0xff,4,0,
	};
	static const uint8_t truncated_firmware_guid[]={
		1,0,0,0,8,0,0,0,4,6,4,0,0x7f,0xff,4,0,
	};
	static const uint8_t option_with_data[]={
		0x01,0x00,0x00,0x00,0x04,0x00,
		'X',0,0,0,0x7f,0xff,0x04,0x00,0xaa,0xbb,
	};
	static const uint8_t other_guid[16]={1};
	static uint8_t large[64U*1024U+1U];
	static uint8_t long_device_path[268];
	static char long_name[257]={"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
		"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
		"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
		"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"};
	static const uint8_t short_next[1]={1};
	efi_write write={
		.name="Boot0000",.guid=global_guid,.guid_len=sizeof(global_guid),
		.data=load_option,.data_len=sizeof(load_option),.attributes=7,.has_attributes=true,
	};
	call_reply reply=call("EfiVariables",NULL);
	uid_t saved;
	check(reply.done&&reply.status==0&&reply.variable_count==4&&reply.order_variable&&
		!strcmp(reply.variable,"BootNext")&&
		!reply.variable_data&&!reply.vendor_variable,
		"the menu sees boot variables, without vendor data or payloads");
	set_variable[0]=0;
	reply=set_efi(&write);
	if(!reply.done||reply.status||strcmp(set_variable,"Boot0000")||
	   set_attributes!=7||set_data_len!=sizeof(load_option)||
	   memcmp(set_data,load_option,sizeof(load_option)))
		printf("EFI write: done %d status %d name %s attributes %lld length %zu\n",
			reply.done,reply.status,set_variable,(long long)set_attributes,set_data_len);
	check(reply.done&&reply.status==0&&!strcmp(set_variable,"Boot0000")&&
		set_attributes==7&&set_data_len==sizeof(load_option)&&
		!memcmp(set_data,load_option,sizeof(load_option)),
		"bootmgrd forwards the validated EFI boot variable write");
	write.name="Boot0001";
	write.data=invalid_load_option;
	write.data_len=sizeof(invalid_load_option);
	rejected(&write,-EINVAL,"truncated load options are refused");
	write.data=invalid_end_node;
	write.data_len=sizeof(invalid_end_node);
	rejected(&write,-EINVAL,"a device path without an End Entire node is refused");
	write.data=invalid_option_attributes;
	write.data_len=sizeof(invalid_option_attributes);
	rejected(&write,-EINVAL,"reserved load-option attribute bits are refused");
	write.data=load_option;
	write.data_len=5;
	rejected(&write,-EINVAL,"a truncated load-option header is refused");
	write.data=missing_description_end;
	write.data_len=sizeof(missing_description_end);
	rejected(&write,-EINVAL,"an unterminated load-option description is refused");
	write.data=invalid_description_high;
	write.data_len=sizeof(invalid_description_high);
	rejected(&write,-EINVAL,"a high surrogate without its pair is refused");
	write.data=invalid_description_low;
	write.data_len=sizeof(invalid_description_low);
	rejected(&write,-EINVAL,"an isolated low surrogate is refused");
	write.data=valid_description_pair;
	write.data_len=sizeof(valid_description_pair);
	set_calls=0;
	reply=set_efi(&write);
	check(reply.done&&reply.status==0&&set_calls==1&&
		set_data_len==sizeof(valid_description_pair)&&
		!memcmp(set_data,valid_description_pair,sizeof(valid_description_pair)),
		"a paired surrogate in a load-option description is preserved");
	write.data=invalid_node_length;
	write.data_len=sizeof(invalid_node_length);
	rejected(&write,-EINVAL,"an out-of-bounds device-path node is refused");
	write.data=invalid_path_length;
	write.data_len=sizeof(invalid_path_length);
	rejected(&write,-EINVAL,"an out-of-bounds device-path list is refused");
	write.data=empty_instance;write.data_len=sizeof(empty_instance);
	rejected(&write,-EINVAL,"an empty device-path instance is refused");
	write.data=truncated_pci;write.data_len=sizeof(truncated_pci);
	rejected(&write,-EINVAL,"a truncated PCI device-path node is refused");
	write.data=truncated_bbs;write.data_len=sizeof(truncated_bbs);
	rejected(&write,-EINVAL,"a truncated BBS device-path node is refused");
	write.data=unterminated_file_path;write.data_len=sizeof(unterminated_file_path);
	rejected(&write,-EINVAL,"an unterminated file-path node is refused");
	write.data=valid_uri;write.data_len=sizeof(valid_uri);
	set_calls=0;
	reply=set_efi(&write);
	check(reply.done&&reply.status==0&&set_calls==1&&
		set_data_len==sizeof(valid_uri)&&!memcmp(set_data,valid_uri,sizeof(valid_uri)),
		"a URI node may omit its NUL terminator");
	write.data=multi_instance;write.data_len=sizeof(multi_instance);
	set_calls=0;
	reply=set_efi(&write);
	check(reply.done&&reply.status==0&&set_calls==1&&
		set_data_len==sizeof(multi_instance)&&
		!memcmp(set_data,multi_instance,sizeof(multi_instance)),
		"multiple device-path instances with End Entire are accepted");
	write.data=multi_instance_no_end;write.data_len=sizeof(multi_instance_no_end);
	rejected(&write,-EINVAL,"a device-path list without End Entire is refused");
	write.data=unterminated_bbs;write.data_len=sizeof(unterminated_bbs);
	rejected(&write,-EINVAL,"a BBS node without a NUL terminator is refused");
	write.data=empty_bbs;write.data_len=sizeof(empty_bbs);
	rejected(&write,-EINVAL,"a BBS node without its description string is refused");
	write.data=truncated_firmware_guid;write.data_len=sizeof(truncated_firmware_guid);
	rejected(&write,-EINVAL,"a truncated firmware-volume GUID node is refused");
	long_device_path[0]=1;
	long_device_path[1]=1;
	long_device_path[4]=4;
	long_device_path[5]=1;
	long_device_path[8]=3;
	long_device_path[9]=10;
	long_device_path[11]=1;
	long_device_path[264]=0x7f;
	long_device_path[265]=0xff;
	long_device_path[266]=4;
	write.data=long_device_path;
	write.data_len=sizeof(long_device_path);
	set_calls=0;
	reply=set_efi(&write);
	check(reply.done&&reply.status==0&&set_calls==1&&
		set_data_len==sizeof(long_device_path)&&
		!memcmp(set_data,long_device_path,sizeof(long_device_path)),
		"little-endian multi-byte device-path lengths are preserved");
	long_device_path[4]=1;
	long_device_path[5]=4;
	rejected(&write,-EINVAL,"an oversized little-endian path length is refused");
	write.data=option_with_data;
	write.data_len=sizeof(option_with_data);
	set_calls=0;
	reply=set_efi(&write);
	check(reply.done&&reply.status==0&&set_calls==1&&
		set_data_len==sizeof(option_with_data)&&
		!memcmp(set_data,option_with_data,sizeof(option_with_data)),
		"optional data after the complete device path is preserved");
	{
		efi_write first={.name="Boot0001",.guid=global_guid,
			.guid_len=sizeof(global_guid),.data=load_option,
			.data_len=sizeof(load_option),.attributes=7,.has_attributes=true};
		efi_write second={.name="Boot0002",.guid=global_guid,
			.guid_len=sizeof(global_guid),.data="bad",.data_len=3,
			.attributes=7,.has_attributes=true};
		set_calls=0;
		reply=set_efi_batch(&first,&second);
		check(reply.done&&reply.status==-EINVAL&&set_calls==0,
			"malformed batch fails before forwarding");
		reply=set_efi_batch_invalid(true,0);
		check(reply.done&&reply.status==-EINVAL&&set_calls==0,
			"a batch without Variables is refused through IPC");
		reply=set_efi_batch_invalid(false,33);
		check(reply.done&&reply.status==-EINVAL&&set_calls==0,
			"an oversized batch is refused through IPC");
		second=first;
		second.guid=other_guid;
		reply=set_efi_batch(&first,&second);
		check(reply.done&&reply.status==-EACCES&&set_calls==0,
			"a batch preserves the policy error and writes nothing");
		second=first;
		second.attributes=0;
		second.data="";
		second.data_len=0;
		reply=set_efi_batch(&first,&second);
		check(reply.done&&reply.status==-EEXIST&&set_calls==0,
			"a batch cannot write and delete the same variable");
	}
	write.name="Boot0003";
	write.data=load_option;
	write.data_len=sizeof(load_option);
	{
		efi_write second=write;
		second.name="Boot0004";
		set_calls=0;
		set_names_count=0;
		reply=set_efi_batch(&write,&second);
		check(reply.done&&reply.status==0&&set_calls==2&&set_names_count==2&&
			!strcmp(set_names[0],"Boot0003")&&!strcmp(set_names[1],"Boot0004"),
			"valid batch writes use the same guarded backend");
		set_calls=0,set_failure=1;
		set_names_count=0;
		reply=set_efi_batch(&write,&second);
		check(reply.done&&reply.status==-EIO&&set_calls==1&&set_names_count==0,
			"failure before any batch write reports the backend error");
		set_calls=0,set_failure=2;
		set_names_count=0;
		reply=set_efi_batch(&write,&second);
		check(reply.done&&reply.status==-EIO&&!reply.partial_write&&set_calls==3&&
			set_names_count==2&&!strcmp(set_names[0],"Boot0003")&&
			!strcmp(set_names[1],"Boot0003")&&!set_attributes&&!set_data_len,
			"a failed batch deletes the variable it had already created");
		set_calls=0,set_names_count=0,fake_rollback_failure=true;
		reply=set_efi_batch(&write,&second);
		check(reply.done&&reply.status==-ENOTRECOVERABLE&&reply.partial_write&&
			set_calls==3&&set_names_count==1&&!strcmp(set_names[0],"Boot0003"),
			"a rollback rejected by strict validation is reported as a partial write");
		fake_rollback_failure=false;
		set_failure=0;
	}
	{
		static const uint8_t existing[]={0,0},missing[]={2,0},staged[]={3,0};
		static uint8_t long_order[33U*2U];
		efi_write order={.name="BootOrder",.guid=global_guid,
			.guid_len=sizeof(global_guid),.data=existing,.data_len=sizeof(existing),
			.attributes=7,.has_attributes=true};
		efi_write option={.name="Boot0003",.guid=global_guid,
			.guid_len=sizeof(global_guid),.data=load_option,.data_len=sizeof(load_option),
			.attributes=7,.has_attributes=true};
		set_calls=0;
		reply=set_efi(&order);
		if(!reply.done||reply.status||set_calls!=1)debug_efi_failure("BootOrder existing",&reply);
		check(reply.done&&reply.status==0&&set_calls==1,
			"BootOrder accepts an existing valid firmware option");
		order.name="BootNext";
		set_calls=0;
		reply=set_efi(&order);
		if(!reply.done||reply.status||set_calls!=1)debug_efi_failure("BootNext existing",&reply);
		check(reply.done&&reply.status==0&&set_calls==1,
			"BootNext accepts an existing valid firmware option");
		order.data=missing;
		set_calls=0;
		reply=set_efi(&order);
		if(!reply.done||reply.status!=-ENOENT||set_calls)debug_efi_failure("BootNext missing",&reply);
		check(reply.done&&reply.status==-ENOENT&&!set_calls,
			"BootNext rejects a missing firmware option");
		order.name="BootOrder";
		order.data=missing;
		set_calls=0;
		reply=set_efi(&order);
		if(!reply.done||reply.status!=-ENOENT||set_calls)debug_efi_failure("BootOrder missing",&reply);
		check(reply.done&&reply.status==-ENOENT&&!set_calls,
			"BootOrder rejects a missing firmware option");
		order.data=missing;
		fake_bad_option=true;
		reply=set_efi(&order);
		fake_bad_option=false;
		check(reply.done&&reply.status==-EINVAL&&!set_calls,
			"BootOrder rejects a malformed firmware option");
		order.data=existing;
		fake_variable_read_failure=true;
		reply=set_efi(&order);
		fake_variable_read_failure=false;
		check(reply.done&&reply.status==-EIO&&!set_calls,
			"a firmware option read failure prevents the write");
		order.name="DriverOrder";
		order.data=existing;
		reply=set_efi(&order);
		check(reply.done&&reply.status==-ENOENT&&!set_calls,
			"DriverOrder rejects a missing firmware option");
		order.name="BootNext";
		order.data=existing;
		set_calls=0;
		reply=set_efi_batch(&option,&order);
		if(!reply.done||reply.status||set_calls!=2)debug_efi_failure("batch BootNext existing",&reply);
		check(reply.done&&reply.status==0&&set_calls==2,
			"EfiSetVariables accepts a mapped BootNext alongside a load option");
		order.data=missing;
		set_calls=0;
		reply=set_efi_batch(&option,&order);
		if(!reply.done||reply.status!=-ENOENT||set_calls)debug_efi_failure("batch BootNext missing",&reply);
		check(reply.done&&reply.status==-ENOENT&&!set_calls,
			"EfiSetVariables rejects an unmapped BootNext before writing");
	order.data=existing;
	set_calls=0;
	{
		size_t saved_count=server.list.count;
		server.list.count=0;
		reply=set_efi_batch(&option,&order);
		server.list.count=saved_count;
	}
	check(reply.done&&reply.status==-ENOENT&&!set_calls,
		"EfiSetVariables rejects zero without a mapped Boot0000");
		order.name="BootOrder";
		order.data=staged;
		set_names_count=0;
		reply=set_efi_batch(&option,&order);
		if(!reply.done||reply.status||set_calls!=2)debug_efi_failure("batch BootOrder staged option",&reply);
		check(reply.done&&reply.status==0&&set_calls==2&&set_names_count==2&&
			!strcmp(set_names[0],"Boot0003")&&!strcmp(set_names[1],"BootOrder"),
			"a batch may order a valid option created by the same batch");
		option.attributes=0;
		option.data="";
		option.data_len=0;
		set_calls=0;
		reply=set_efi_batch(&option,&order);
		check(reply.done&&reply.status==-ENOENT&&!set_calls,
			"a batch cannot order an option it deletes");
		static const uint8_t optional=0x6d;
		efi_write append={.name="Boot0000",.guid=global_guid,
			.guid_len=sizeof(global_guid),.data=&optional,.data_len=1,
			.attributes=7|EFI_VARIABLE_APPEND_WRITE,.has_attributes=true};
		order.data=existing;
		order.data_len=sizeof(existing);
		set_calls=0;
		set_names_count=0;
		reply=set_efi_batch(&append,&order);
		check(reply.done&&reply.status==0&&set_calls==2&&set_names_count==2&&
			!strcmp(set_names[0],"Boot0000")&&!strcmp(set_names[1],"BootOrder"),
			"BootOrder validates the complete value of a staged append");
		append.data=NULL;
		append.data_len=0;
		append.data_null=true;
		set_calls=0;
		variable_calls=0;
		reply=set_efi_batch(&append,&order);
		check(reply.done&&reply.status==0&&set_calls==2,
			"a null staged append validates the existing option");
		check(write_reads==1,"a null staged append reuses one snapshot");
		append.data=&optional;
		append.data_len=1;
		append.data_null=false;
		static uint16_t repeated[128];
		order.data=repeated;
		order.data_len=sizeof(repeated);
		set_calls=0;
		variable_calls=0;
		reply=set_efi_batch(&append,&order);
		check(reply.done&&reply.status==0&&set_calls==2&&write_reads==1,
			"duplicate BootOrder references reuse one snapshot and validate once");
		order.data=existing;
		order.data_len=sizeof(existing);
		set_calls=0;
		for(size_t index=0;index<33U;index++)long_order[index*2U]=(uint8_t)index;
		order.data=long_order;
		order.data_len=sizeof(long_order);
		fake_many_options=true;
		reply=set_efi(&order);
		fake_many_options=false;
		if(!reply.done||reply.status||set_calls!=1)debug_efi_failure("BootOrder 33 options",&reply);
		check(reply.done&&reply.status==0&&set_calls==1&&
			set_data_len==sizeof(long_order),
			"BootOrder accepts 33 existing valid firmware options");
	}
		{
			efi_write remove={.name="Boot0001",.guid=global_guid,
				.guid_len=sizeof(global_guid),.attributes=0,.has_attributes=true,
				.data_null=true};
			set_calls=0;
			set_names_count=0;
			reply=set_efi(&remove);
			check(reply.done&&reply.status==0&&set_calls==2&&set_names_count==2&&
				!strcmp(set_names[0],"Boot0001")&&!strcmp(set_names[1],"BootOrder")&&
				set_data_len==2&&!set_data[0]&&!set_data[1],
				"deleting a boot option removes it from BootOrder");
			remove.name="Driver0001";
			set_calls=0;
			set_names_count=0;
			reply=set_efi(&remove);
			check(reply.done&&reply.status==0&&set_calls==2&&set_names_count==2&&
				!strcmp(set_names[0],"Driver0001")&&!strcmp(set_names[1],"DriverOrder")&&
				!set_data_len,
				"deleting a driver option removes it from DriverOrder");
		}
		{
			static const uint8_t appended[]={1,0};
			static const uint8_t expected[]={1,0,1,0};
			efi_write remove={.name="Boot0000",.guid=global_guid,
				.guid_len=sizeof(global_guid),.attributes=0,.has_attributes=true,
				.data_null=true};
			efi_write order={.name="BootOrder",.guid=global_guid,
				.guid_len=sizeof(global_guid),.data=appended,.data_len=sizeof(appended),
				.attributes=7|EFI_VARIABLE_APPEND_WRITE,.has_attributes=true};
			set_calls=0;
			set_names_count=0;
			fake_many_options=true;
			reply=set_efi_batch(&remove,&order);
			fake_many_options=false;
			check(reply.done&&reply.status==0&&set_calls==2&&set_names_count==2&&
				!strcmp(set_names[0],"Boot0000")&&!strcmp(set_names[1],"BootOrder")&&
				set_attributes==7&&set_data_len==sizeof(expected)&&
				!memcmp(set_data,expected,sizeof(expected)),
				"an appended BootOrder drops an option deleted by the same batch");
			set_calls=0;
			fake_order_attributes=6;
			fake_many_options=true;
			reply=set_efi_batch(&remove,&order);
			fake_order_attributes=7;
			fake_many_options=false;
			check(reply.done&&reply.status==-EINVAL&&!set_calls,
				"an appended BootOrder rejects attributes that differ from the snapshot");
		}
		{
			efi_write remove={.name="Boot0001",.guid=global_guid,
				.guid_len=sizeof(global_guid),.attributes=0,.has_attributes=true,
				.data_null=true};
			efi_write append={.name="Boot0099",.guid=global_guid,
				.guid_len=sizeof(global_guid),.data="bad",.data_len=3,
				.attributes=7|EFI_VARIABLE_APPEND_WRITE,.has_attributes=true};
			set_calls=0;
			reply=set_efi_batch(&remove,&append);
			check(reply.done&&reply.status==-EINVAL&&!set_calls,
				"an invalid unreferenced append is rejected before any batch write");
		}
	write.data="bad";
	write.data_len=3;
	write.name="BootOrder";
	rejected(&write,-EINVAL,"an odd BootOrder length is refused");
	write.name="DriverOrder";
	rejected(&write,-EINVAL,"an odd DriverOrder length is refused");
	write.name="BootNext";
	rejected(&write,-EINVAL,"an invalid BootNext length is refused");
	write.name="Timeout";
	rejected(&write,-EINVAL,"an invalid Timeout length is refused");
	write.name="OsIndications";
	rejected(&write,-EINVAL,"an invalid OsIndications length is refused");
	write.name="Boot0001";
	write.data=load_option;
	write.data_len=sizeof(load_option);
	write.attributes=0;
	rejected(&write,-EINVAL,"zero attributes with nonempty data are refused");
	write.attributes=EFI_VARIABLE_APPEND_WRITE;
	rejected(&write,-EINVAL,"append does not bypass variable attributes");
	write.name="Boot0000";
	write.attributes=7|EFI_VARIABLE_APPEND_WRITE;
	write.data="x";
	write.data_len=1;
	set_calls=0;
	set_data_len=0;
	reply=set_efi(&write);
	check(reply.done&&reply.status==0&&set_calls==1&&
		set_attributes==(7|EFI_VARIABLE_APPEND_WRITE)&&
		set_data_len==1&&set_data[0]=='x',
		"append fragments are forwarded for complete firmware validation");
	write.name="Boot0001";
	write.data=load_option;
	write.data_len=sizeof(load_option);
	write.attributes=7;

	write.data=short_next;
	write.data_len=1;
	write.name="BootNext";
	rejected(&write,-EINVAL,"a one-shot boot choice needs its two-byte payload");
	static const uint8_t valid_next_initial[2]={0,0};
	write.data=valid_next_initial;
	write.data_len=2;
	set_calls=0;
	{
		size_t saved_count=server.list.count;
		server.list.count=0;
		reply=set_efi(&write);
		server.list.count=saved_count;
	}
	check(reply.done&&reply.status==-ENOENT&&!set_calls,
		"BootNext rejects zero without a mapped Boot0000");
	set_calls=0;
	set_variable[0]=0;
	reply=set_efi(&write);
	if(!reply.done||reply.status||strcmp(set_variable,"BootNext"))debug_efi_failure("BootNext mapped",&reply);
	check(reply.done&&reply.status==0&&!strcmp(set_variable,"BootNext"),
		"BootNext accepts the mapped firmware boot number");
	static const uint8_t unknown_next_initial[2]={0x34,0x12};
	write.data=unknown_next_initial;
	write.data_len=2;
	rejected(&write,-ENOENT,
		"BootNext rejects a boot number absent from the mapping");
	write.data_string=true;
	rejected(&write,-EINVAL,"a one-shot boot choice rejects text payloads");
	write.data_string=false;
	write.data="value";
	write.data_len=5;
	write.name="Boot0001";
	write.data="value";
	write.data_len=5;
	write.name="Boot0001";

	write.name="ChosenVar";
	rejected(&write,-EACCES,"a variable outside the boot policy is refused");
	write.name=NULL;
	rejected(&write,-EINVAL,"a missing variable name is refused");
	write.name="";
	rejected(&write,-EINVAL,"an empty variable name is refused");
	write.name=long_name;
	rejected(&write,-EINVAL,"an oversized variable name is refused");
	write.name="Boot0001";
	write.attributes=7;
	write.name="Boot000a";
	rejected(&write,-EINVAL,"a lower-case boot variable index is refused");
	write.name="Driver00ff";
	rejected(&write,-EINVAL,"a lower-case driver variable index is refused");
	write.name="Boot0001";
	write.attributes=EFI_VARIABLE_NON_VOLATILE|EFI_VARIABLE_BOOTSERVICE_ACCESS|
		EFI_VARIABLE_HARDWARE_ERROR_RECORD;
	rejected(&write,-EACCES,"hardware error records are refused");
	write.attributes=7;
	write.guid_len=15;
	rejected(&write,-EINVAL,"a malformed GUID is refused");
	write.guid_len=sizeof(global_guid);
	write.guid=NULL;
	rejected(&write,-EINVAL,"a missing GUID is refused");
	write.guid=other_guid;
	rejected(&write,-EACCES,"a GUID outside the boot namespace is refused");
	write.guid=global_guid;
	write.attributes=0x80;
	rejected(&write,-EINVAL,"unknown attribute bits are refused");
	write.attributes=7|0x20;
	rejected(&write,-EACCES,"authenticated writes are refused");
	write.attributes=7;
	write.has_attributes=false;
	rejected(&write,-EINVAL,"missing attributes are refused");
	write.has_attributes=true;
	write.attributes=EFI_VARIABLE_RUNTIME_ACCESS;
	rejected(&write,-EINVAL,"runtime access without boot service access is refused");
	write.attributes=EFI_VARIABLE_NON_VOLATILE;
	rejected(&write,-EINVAL,"a non-delete write without boot service access is refused");
	write.attributes=7;
	write.data_string=true;
	rejected(&write,-EINVAL,"a non-blob value is refused");
	write.data_string=false;
	write.data=large;
	write.data_len=sizeof(large);
	rejected(&write,-EINVAL,"oversized variable data is refused");
	write.data=load_option;
	write.data_len=sizeof(load_option);
	write.no_data=true;
	rejected(&write,-EINVAL,"a missing data value is refused");
	write.no_data=false;
	write.duplicate=true;
	rejected(&write,-EEXIST,"a duplicate request key is refused");
	write.duplicate=false;
	write.extra=true;
	rejected(&write,-EINVAL,"an unknown request key is refused");
	write.extra=false;

	saved=geteuid();
	check(drop_to(BOOTMGRD_BOOT_GID,false),"a process outside the boot group");
	reply=call("EfiVariables",NULL);
	check(reply.done&&reply.status==-EACCES,"cannot read the firmware variable database");
	{
		ipcbus_result direct={0};
		int r=ipcbus_call_method(client,"/kernel/efi/variables","List",NULL,&direct);
		check(r<0&&(errno==EACCES||errno==ENOENT),"and cannot reach it in the kernel itself");
		if(r>=0)ipcbus_result_release(client,&direct);
	}
	check(restore_root(),"the test restores its own user");
	check(drop_to(BOOTMGRD_BOOT_GID,true),"a member of the boot group");
	reply=call("EfiVariables",NULL);
	if(!reply.done||reply.status||reply.variable_count!=4||reply.variable_data)
		fprintf(stderr,"bootmgrd EFI filtered list: done=%d status=%d count=%zu payload=%d order=%d first=%s\n",
			reply.done,reply.status,reply.variable_count,reply.variable_data,
			reply.order_variable,reply.variable[0]?reply.variable:"(none)");
	check(reply.done&&reply.status==0&&reply.variable_count==4&&!reply.variable_data,
		"reads the boot namespace without the variable payloads");
	{
		static const uint8_t next[2]={0,0};
		write.data=next;
		write.data_len=2;
		write.name="BootNext";
		set_variable[0]=0;
		reply=set_efi(&write);
		check(reply.done&&reply.status==-EACCES&&!set_variable[0],
			"only root may write the one-shot boot choice");
	}
	write.name="Boot0001";
	write.data=load_option;
	write.data_len=sizeof(load_option);
	set_variable[0]=0;
	set_calls=0;
	reply=set_efi_batch(&write,&write);
	check(reply.done&&reply.status==-EACCES&&!set_calls,
		"only root may write an EFI batch through bootmgrd");
	reply=set_efi(&write);
	check(reply.done&&reply.status==0&&!strcmp(set_variable,"Boot0001")&&
		set_data_len==sizeof(load_option)&&!memcmp(set_data,load_option,sizeof(load_option)),
		"the bootadmin group writes boot variables");
	check(restore_root(),"and the test returns to its own user");
	(void)saved;
}

static void test_payloads(void){
	uint8_t bytes[32];
	efi_write write={.name="Boot1234",.guid=global_guid,.guid_len=16,
		.data=bytes,.attributes=7,.has_attributes=true};
	static const struct { const char *name; uint32_t attributes; bool valid; } attribute_cases[] = {
		{"Boot1234", 0xffffffffU, false}, {"Boot1234", 0x00000004U, false},
		{"Boot1234", 0x80000000U, false}, {"Boot1234", 0x00000200U, false},
		{"Boot1234", 0x00001f00U, false}, {"Boot1234", 0x00000000U, true},
		{"Boot1234", 0x0000010bU, true}, {"Driver1234", 0x00000100U, true},
		{"Driver1234", 0x00000200U, true}, {"Driver1234", 0x00001f00U, true},
		{"Driver1234", 0x80000000U, false}, {"Driver1234", 0x0000000bU, true},
	};
	for(size_t index=0;index<sizeof(attribute_cases)/sizeof(*attribute_cases);index++){
		uint32_t attributes=attribute_cases[index].attributes;
		memcpy(bytes,load_option,sizeof(load_option));
		for(size_t byte=0;byte<4;byte++)bytes[byte]=(uint8_t)(attributes>>(byte*8));
		write.name=attribute_cases[index].name;
		write.data_len=sizeof(load_option);
		if(attribute_cases[index].valid){
			set_variable[0]=0;
			check(set_efi(&write).status==0&&!strcmp(set_variable,write.name),
				"a defined load option category and attributes reach the backend");
		}else rejected(&write,-EINVAL,"invalid load option attributes never reach the backend");
	}
	write.name="Boot1234";
	for(size_t size=1;size<sizeof(load_option);size++){
		memcpy(bytes,load_option,sizeof(load_option));
		write.data_len=size;
		rejected(&write,-EINVAL,"every truncated load option is refused");
	}
	write.data_len=sizeof(load_option);
	memcpy(bytes,load_option,sizeof(load_option));
	bytes[4]=5;
	rejected(&write,-EINVAL,"a path longer than the payload is refused");
	bytes[4]=0;
	rejected(&write,-EINVAL,"an absent path is refused");
	memcpy(bytes,load_option,sizeof(load_option));
	bytes[6]=1;
	rejected(&write,-EINVAL,"a description without its terminator is refused");
	memcpy(bytes,load_option,sizeof(load_option));
	bytes[10]=0;
	rejected(&write,-EINVAL,"a zero-length device path node is refused");
	bytes[10]=3;
	rejected(&write,-EINVAL,"a short device path node is refused");
	memcpy(bytes,load_option,sizeof(load_option));
	bytes[9]=1;
	rejected(&write,-EINVAL,"a path without an entire terminator is refused");
	memcpy(bytes,load_option,sizeof(load_option));
	bytes[4]=8;
	memcpy(bytes+12,bytes+8,4);
	write.data_len=16;
	rejected(&write,-EINVAL,"bytes after the entire path terminator are refused");
	write.name="Driver1234";
	write.data_len=sizeof(load_option);
	memcpy(bytes,load_option,sizeof(load_option));
	check(set_efi(&write).status==0,"a complete driver option is accepted");
	write.name="Boot1234";
	bytes[12]=0xa5;
	write.data_len=13;
	check(set_efi(&write).status==0,"load option optional data is accepted");
	const char*names[]={"BootOrder","DriverOrder","BootNext","Timeout","OsIndications"};
	for(unsigned i=0;i<sizeof(names)/sizeof(*names);i++){
		write.name=names[i];
		for(size_t size=1;size<=9;size++){
			bool valid=i<2?size%2==0:i<4?size==2:size==8;
			memset(bytes,0,size);
			if(i==1)for(size_t at=0;at+1<size;at+=2)bytes[at]=1;
			write.data_len=size;
			if(valid)check(set_efi(&write).status==0,"the variable's exact payload length is accepted");
			else rejected(&write,-EINVAL,"the variable's invalid payload length is refused");
		}
	}
	write.name="ResetCount";
	write.guid=reset_guid;
	write.guid_len=sizeof(reset_guid);
	write.data=bytes;
	write.data_len=sizeof(uint32_t);
	memset(bytes,0,write.data_len);
	rejected(&write,-EACCES,"bootadmin cannot write the internal reset budget");
	write.guid=global_guid;
	write.guid_len=sizeof(global_guid);
	write.name="Boot1234";
	write.data_len=0;
	write.data_null=true;
	check(set_efi(&write).status==0,"zero data explicitly deletes a boot option");
	write.attributes=0;
	check(set_efi(&write).status==0,"zero attributes and null data explicitly delete");
	write.data_null=false;
	write.data_len=12;
	rejected(&write,-EINVAL,"zero attributes cannot disguise a malformed nonempty write");
}

static void test_boot_group(void){
	ipcbus_result result={0};
	call_reply reply;
	unsigned calls;
	efi_write write={
		.name="Boot0001",.guid=global_guid,.guid_len=sizeof(global_guid),
		.data=load_option,.data_len=sizeof(load_option),.attributes=7,.has_attributes=true,
	};
	check(drop_to(BOOTMGRD_BOOT_GID,false),"an unprivileged boot-menu uid");
	reply=call("EfiVariables",NULL);
	check(reply.done&&reply.status==-EACCES,"EfiVariables remains private");
	reply=call("EfiSetVariable",NULL);
	check(reply.done&&reply.status==-EACCES,"EfiSetVariable remains private");
	calls=*boot_calls;
	reply=call("Boot","disk0");
	if(!reply.done||reply.status!=-EACCES)
		printf("Boot deny: done %d status %d boot %u\n",reply.done,reply.status,*boot_calls);
	check(reply.done&&reply.status==-EACCES&&*boot_calls==calls,"Boot remains private");
	check(restore_root(),"restore the test identity");
	check(drop_to(BOOTMGRD_BOOT_GID,true),"the bootadmin group");
	reply=call("EfiVariables",NULL);
	check(reply.done&&reply.status==0&&!reply.variable_data,"bootadmin reads filtered variables");
	write.name="Boot0001";
	set_variable[0]=0;
	reply=set_efi(&write);
	check(reply.done&&reply.status==0&&!strcmp(set_variable,"Boot0001"),
		"bootadmin can call EfiSetVariable");
	reply=call("Boot","disk0");
	check(reply.done&&reply.status==0&&*boot_calls>0,"bootadmin boots an entry");
	check(restore_root(),"restore the test identity");
	ipcbus_result_release(client,&result);
}

static void test_read_boot_groups(void){
	for(unsigned mode=0;mode<3;mode++){
		bool allowed=mode!=0;
		check(group_identity(mode==1,mode==2),"set a distinct boot group membership");
		call_reply reply=call("EfiVariables",NULL);
		check(reply.done&&reply.status==(allowed?0:-EACCES),
			"EFI reads use primary or supplementary membership");
		reply=call("Boot","missing");
		check(reply.done&&reply.status==(allowed?-ENOENT:-EACCES),
			"Boot uses primary or supplementary membership");
			efi_write write={.name="Boot0001",.guid=global_guid,.guid_len=16,
				.data=load_option,.data_len=sizeof(load_option),.attributes=7,.has_attributes=true};
		set_variable[0]=0;
		reply=set_efi(&write);
		check(reply.done&&reply.status==(allowed?0:-EACCES)&&
				(allowed?!strcmp(set_variable,"Boot0001"):!set_variable[0]),
			"EFI writes use primary or supplementary membership");
		if(!allowed){
			gid_t forged=BOOTMGRD_BOOT_GID;
			check(setgroups(1,&forged)<0&&errno==EPERM,"a caller cannot forge supplementary groups");
			check(setegid(forged)<0&&errno==EPERM,"a caller cannot forge its primary group");
			reply=call("Boot","missing");
			check(reply.done&&reply.status==-EACCES,"forged membership never reaches Boot");
			reply=set_efi(&write);
			check(reply.done&&reply.status==-EACCES&&!set_variable[0],
				"forged membership never reaches the EFI writer");
		}
		check(restore_root(),"restore identity after each membership case");
	}
}

static int32_t hijack(int bus,ipcbus_call*call,const ipcbus_message*message,void*data){
	(void)bus;(void)call;(void)message;(void)data;
	return 0;
}

static void test_namespace(void){
	int method,error;
	bootmgrd_close(&server);
	check(drop_to(BOOTMGRD_BOOT_GID,false),"an unprivileged process during a restart");
	method=ipcbus_create_method(client,TEST_PATH,"Boot",hijack,NULL);
	error=errno;
	check(method<0&&error==EACCES,"cannot replace the privileged Boot method");
	if(method>=0)ipcbus_close(method);
	method=ipcbus_create_method(client,TEST_PATH,"EfiVariables",hijack,NULL);
	error=errno;
	check(method<0&&error==EACCES,"cannot replace the EFI variable view");
	if(method>=0)ipcbus_close(method);
	check(restore_root(),"restore root after the restart boundary");
}

static void test_missing_watch(void){
	int64_t state=0;
	ipcbus_result result={0};
	ipcbus_close(efi_changed);
	check(set_runtimes(3)==0,"the kernel changes before Changed exists");
	check(bootmgrd_open(&server,TEST_PATH,&fake_ops)==0,"start without Changed");
	ipcbus_close(server.runtimes_watch);
	server.runtimes_watch=-1;
	check(set_runtimes(4)==0,"the kernel changes without a subscription");
	(void)bootmgrd_step(&server,0);
	check(runtime_summary(&state,&result)&&state==4,
		"a missing Changed subscription still refreshes runtimes");
	ipcbus_result_release(client,&result);
	efi_changed=ipcbus_create_channel(client,TEST_EFI,"Changed");
	(void)bootmgrd_step(&server,0);
	check(server.runtimes_watch>=0,"bootmgrd retries the Changed subscription");
	ipcbus_close(server.runtimes_watch);
	server.runtimes_watch=-1;
	server.runtimes_dirty=false;
	(void)ipcbus_poll(server.bus,0);
	{
		pid_t child=fork();
		int status;
		pid_t done;
		if(child==0)_exit(bootmgrd_step(&server,-1)<0);
		check(child>0,"fork the daemon idle waiter");
		if(child<0)return;
		usleep(1200000);
		done=waitpid(child,&status,WNOHANG);
		check(done==0,"bootmgrd without a runtime watch stays asleep while idle");
		if(done==0)kill(child,SIGKILL);
		while(waitpid(child,&status,0)<0&&errno==EINTR);
	}
}

static const char*dma_roots[2];

static int fake_dma_survey(bootmgrd_dma_survey*survey){
	for(size_t i=0;i<sizeof(dma_roots)/sizeof(*dma_roots);i++){
		int r=bootmgrd_dma_survey_store(dma_roots[i],survey);
		if(r)return r;
	}
	return 0;
}

static struct{
	const char*backing_root;
	int mount_result;
	unsigned url_calls;
	unsigned mount_calls;
	unsigned unmount_calls;
	char source[64];
	char options[32];
	char target[128];
}fake_forced_dma;

static int fake_forced_survey_store(const char*root,bootmgrd_dma_survey*survey){
	if(!strncmp(root,"ntfs://",7U)){
		fake_forced_dma.url_calls++;
		return -EROFS;
	}
	if(strcmp(root,fake_forced_dma.target))return -EINVAL;
	return bootmgrd_dma_survey_store(fake_forced_dma.backing_root,survey);
}

static int fake_forced_mount_ntfs(const char*source,const char*target,const char*options){
	fake_forced_dma.mount_calls++;
	snprintf(fake_forced_dma.source,sizeof(fake_forced_dma.source),"%s",source?source:"");
	snprintf(fake_forced_dma.target,sizeof(fake_forced_dma.target),"%s",target?target:"");
	snprintf(fake_forced_dma.options,sizeof(fake_forced_dma.options),"%s",options?options:"");
	return fake_forced_dma.mount_result;
}

static int fake_forced_unmount(const char*target){
	fake_forced_dma.unmount_calls++;
	return strcmp(target,fake_forced_dma.target)?-EINVAL:0;
}

static int fake_hibernated_dma_survey(bootmgrd_dma_survey*survey){
	static const bootmgrd_dma_disk_ops disk_ops={
		.survey_store=fake_forced_survey_store,
		.mount_ntfs=fake_forced_mount_ntfs,
		.unmount=fake_forced_unmount,
	};
	return bootmgrd_dma_survey_partition("sda18",&disk_ops,survey);
}

static bool make_driver_store(const char*root,const char*package){
	char path[256];
	snprintf(path,sizeof(path),"%s/Windows/System32/DriverStore/FileRepository/%s",root,package);
	for(char*at=path+1;*at;at++){
		if(*at!='/')continue;
		*at=0;
		if(mkdir(path,0700)<0&&errno!=EEXIST)return false;
		*at='/';
	}
	return mkdir(path,0700)==0;
}

static void test_windows_dma_handoff(void){
	static const char windows[]="fat://[block:partlabel:esp]/EFI/Microsoft/Boot/bootmgfw.efi";
	static const char other[]="fat://[block:partlabel:esp]/EFI/BOOT/BOOTAA64.EFI";
	bootmgrd_ops ops={.dma_survey=fake_dma_survey};
	bootmgrd_ops hibernated_ops={.dma_survey=fake_hibernated_dma_survey};
	char first[]="/tmp/bootmgrd-dma-XXXXXX",second[]="/tmp/bootmgrd-dma-XXXXXX";
	dma_roots[0]=mkdtemp(first);
	dma_roots[1]=mkdtemp(second);
	check(dma_roots[0]&&dma_roots[1],"make two scratch volumes for the DriverStore survey");
	if(!dma_roots[0]||!dma_roots[1])return;
	check(bootmgrd_windows_dma_handoff(&ops,windows)==AUX_EFI_DMA_HANDOFF_DEFAULT,
		"no DriverStore uses the kernel DMA mode");
	check(make_driver_store(first,"qcspi8750.inf_arm64_1"),"create a DriverStore without a mapping driver");
	check(make_driver_store(second,"qcsmmu8750.cat"),"create a DriverStore with a non-INF entry");
	check(bootmgrd_windows_dma_handoff(&ops,windows)==AUX_EFI_DMA_HANDOFF_IDENTITY,
		"Windows installs without a mapping driver select identity DMA handoff");
	check(bootmgrd_windows_dma_handoff(&ops,other)==AUX_EFI_DMA_HANDOFF_DEFAULT,
		"a non-Windows loader uses the kernel DMA mode");
	check(make_driver_store(first,"QCSMMU8750.INF_ARM64_1"),"add an uppercase mapping package");
	check(bootmgrd_windows_dma_handoff(&ops,windows)==AUX_EFI_DMA_HANDOFF_DEFAULT,
		"mixed Windows installs use the kernel DMA mode");
	check(make_driver_store(second,"qcsmmu8750.inf_arm64_2"),"add another mapping package");
	check(bootmgrd_windows_dma_handoff(&ops,windows)==AUX_EFI_DMA_HANDOFF_UNMAP,
		"Windows installs with mapping drivers select explicit unmap");
	memset(&fake_forced_dma,0,sizeof(fake_forced_dma));
	fake_forced_dma.backing_root=first;
	check(bootmgrd_windows_dma_handoff(&hibernated_ops,windows)==AUX_EFI_DMA_HANDOFF_UNMAP&&
		fake_forced_dma.url_calls==1U&&fake_forced_dma.mount_calls==1U&&
		fake_forced_dma.unmount_calls==1U&&!strcmp(fake_forced_dma.source,"/dev/sda18")&&
		!strcmp(fake_forced_dma.options,"force")&&
		access(fake_forced_dma.target,F_OK)<0&&errno==ENOENT,
		"hibernated NTFS volumes retry with -o force and select explicit unmap");
	memset(&fake_forced_dma,0,sizeof(fake_forced_dma));
	fake_forced_dma.backing_root=first;
	fake_forced_dma.mount_result=-EIO;
	check(bootmgrd_windows_dma_handoff(&hibernated_ops,windows)==AUX_EFI_DMA_HANDOFF_DEFAULT&&
		fake_forced_dma.mount_calls==1U&&fake_forced_dma.unmount_calls==0U&&
		access(fake_forced_dma.target,F_OK)<0&&errno==ENOENT,
		"a failed forced NTFS mount cleans up and falls back to the kernel DMA mode");
}

/* Boot debugger yield: which BCDs make AuxOS let go of the USB debug port. */
static void put16(uint8_t*data,size_t offset,uint16_t value){
	data[offset]=(uint8_t)value,data[offset+1]=(uint8_t)(value>>8);
}

static void put32(uint8_t*data,size_t offset,uint32_t value){
	for(size_t i=0;i<4;i++)data[offset+i]=(uint8_t)(value>>(i*8));
}

/* The smallest hive hivex opens: a root key and nothing else. */
static int make_bcd_hive(const char*path){
	static uint8_t hive[0x2000];
	FILE*file;
	uint32_t checksum=0;
	memset(hive,0,sizeof(hive));
	memcpy(hive,"regf",4);
	put32(hive,4,1),put32(hive,8,1);
	put32(hive,0x14,1),put32(hive,0x18,5),put32(hive,0x20,1);
	put32(hive,0x24,0x20),put32(hive,0x28,0x1000),put32(hive,0x2c,1);
	for(size_t offset=0;offset<0x1fc;offset+=4){
		uint32_t value=0;
		memcpy(&value,hive+offset,4);
		checksum^=value;
	}
	put32(hive,0x1fc,checksum);
	memcpy(hive+0x1000,"hbin",4);
	put32(hive,0x1008,0x1000);
	put32(hive,0x1020,(uint32_t)-(int32_t)0x54);
	memcpy(hive+0x1024,"nk",2);
	put16(hive,0x1026,0x2c);
	put32(hive,0x1034,0xffffffff);
	put32(hive,0x1040,0xffffffff),put32(hive,0x1044,0xffffffff);
	put32(hive,0x104c,0xffffffff),put32(hive,0x1050,0x74);
	put32(hive,0x1054,0xffffffff);
	put16(hive,0x106c,4),put16(hive,0x106e,0);
	memcpy(hive+0x1070,"ROOT",4);
	put32(hive,0x1074,(uint32_t)-(int32_t)0x20);
	memcpy(hive+0x1078,"sk",2);
	put16(hive,0x107a,0);
	put32(hive,0x107c,0x74),put32(hive,0x1080,0x74);
	put32(hive,0x1084,1),put32(hive,0x1088,0);
	put32(hive,0x1094,(uint32_t)-(int32_t)0xf6c);
	if(!(file=fopen(path,"wb")))return -1;
	if(fwrite(hive,1,sizeof(hive),file)!=sizeof(hive)){fclose(file);return -1;}
	return fclose(file);
}

static int prepare_bcd_hive(const char*path){
	hive_h*hive;
	hive_node_h root;
	char temporary[256];
	if(make_bcd_hive(path)<0)return -1;
	if(!(hive=hivex_open(path,HIVEX_OPEN_WRITE)))return -1;
	snprintf(temporary,sizeof(temporary),"%s.tmp",path);
	if(!(root=hivex_root(hive))||
		!hivex_node_add_child(hive,root,"Objects")||
		hivex_commit(hive,temporary,0)<0||rename(temporary,path)<0){
		unlink(temporary);
		hivex_close(hive);
		return -1;
	}
	hivex_close(hive);
	return 0;
}

static bool make_parent_dirs(const char*path){
	char copy[256];
	if(!path||strlen(path)>=sizeof(copy))return false;
	strlcpy(copy,path,sizeof(copy));
	for(char*at=copy+1;*at;at++){
		if(*at!='/')continue;
		*at=0;
		if(mkdir(copy,0700)<0&&errno!=EEXIST)return false;
		*at='/';
	}
	return true;
}

static bcd_object*bcd_test_object(bcd_store*store,const char*guid_text,uint32_t type){
	bcd_guid guid;
	if(!bcd_guid_parse(guid_text,&guid))return NULL;
	return bcd_store_create_object(store,&guid,type,NULL);
}

static void test_windows_debug_yield(void){
	char root_template[]="/tmp/bootmgrd-bcd-XXXXXX";
	char*root;
	char loader_path[256],path[256],directory[256];
	static const char settings[]="{4636856e-540f-4170-a130-a84776f4c654}";
	bcd_store*store;
	bcd_object*manager,*loader,*other,*inherited,*debug;
	bcd_element*transport;
	bcd_guid inherited_guid;
	bcd_object*sequence[1];
	FILE*file;
	check(bootmgrd_windows_bcd_path("fat://[block:kernel:loop0p1]/EFI/BOOT/BOOTAA64.EFI",path,sizeof(path))&&
		!strcmp(path,"fat://[block:kernel:loop0p1]/EFI/Microsoft/Boot/BCD"),
		"the fallback loader finds the BCD of its volume");
	check(bootmgrd_windows_bcd_path("fat://[block:kernel:loop0p1]\\EFI\\BOOT\\BOOTAA64.EFI",path,sizeof(path))&&
		!strcmp(path,"fat://[block:kernel:loop0p1]/EFI/Microsoft/Boot/BCD"),
		"a backslash loader finds the BCD of its volume");
	check(bootmgrd_windows_bcd_path("fat://[block:partlabel:esp]/efi/microsoft/boot/bootmgfw.efi",path,sizeof(path))&&
		!strcmp(path,"fat://[block:partlabel:esp]/EFI/Microsoft/Boot/BCD"),
		"bootmgfw.efi finds the BCD of its volume");
	check(!bootmgrd_windows_bcd_path("fat://[block:partlabel:esp]/EFI/grub/grubaa64.efi",path,sizeof(path)),
		"another loader has no BCD");
	check(!bootmgrd_windows_bcd_path("fat://[block:kernel:sda7]/Image",path,sizeof(path)),
		"an image outside EFI has no BCD");
	check(!bootmgrd_windows_bcd_path("fat://[block:partlabel:esp]/EFI/BOOT/BOOTAA64.EFI",path,16),
		"a short buffer is refused");
	check(!bootmgrd_windows_debug_yield("fat://[block:kernel:missing]/EFI/BOOT/BOOTAA64.EFI"),
		"a volume with no BCD never yields");
	check(!bootmgrd_bcd_usb_boot_debugger(NULL),"no store never yields");
	root=mkdtemp(root_template);
	check(root!=NULL,"create a BCD volume fixture");
	if(!root)return;
	snprintf(path,sizeof(path),"%s/EFI/Microsoft/Boot/BCD",root);
	snprintf(directory,sizeof(directory),"%s/EFI/Microsoft/Boot",root);
	check(make_parent_dirs(path),"create the BCD directory");
	snprintf(loader_path,sizeof(loader_path),"%s/EFI\\BOOT\\BOOTAA64.EFI",root);
	check((file=fopen(path,"wb"))!=NULL,"create a corrupt BCD fixture");
	if(file){
		bool written=fwrite("bad",1,3,file)==3;
		int closed=fclose(file);
		check(written&&closed==0,
			"write a corrupt BCD fixture");
		check(!bootmgrd_windows_debug_yield(loader_path),
			"a corrupt BCD never yields");
	}
	check(prepare_bcd_hive(path)==0,"create a BCD fixture");
	if(!(store=bcd_store_open(path,true))){
		check(false,"open the BCD fixture");
		goto cleanup;
	}
	manager=bcd_test_object(store,"{9dea862c-5cdd-4e70-acc1-f32b344d4795}",0x10100002U);
	loader=bcd_test_object(store,"{7619dcc9-fafe-11d9-b411-000476eba25f}",0x10200003U);
	other=bcd_test_object(store,"{11111111-2222-3333-4444-555555555555}",0x10200003U);
	inherited=bcd_test_object(store,"{66666666-7777-8888-9999-aaaaaaaaaaaa}",0x20200003U);
	debug=bcd_test_object(store,settings,0x20100000U);
	check(manager&&loader&&other&&inherited&&debug,"create the manager, loaders and debug settings");
	if(!manager||!loader||!other||!inherited||!debug){bcd_store_close(store);goto cleanup;}
	check(bcd_store_set_default(store,loader)==0,"select the default loader");
	check(!bootmgrd_bcd_usb_boot_debugger(store),"no debug transport never yields");
	check((transport=bcd_object_create_element(debug,0x15000011U))&&bcd_element_set_number(transport,3)==0,
		"select the network debug transport");
	check(bcd_element_set_number(transport,99)==0&&
		!bootmgrd_bcd_usb_boot_debugger(store)&&errno==EINVAL,
		"a malformed debug transport is reported");
	check(bcd_element_set_number(transport,3)==0,
		"restore the network debug transport");
	{
		bcd_element*malformed=bcd_object_create_element(loader,0x16000010U);
		check(malformed&&bcd_element_set_string(malformed,"bad")==0&&
			!bootmgrd_bcd_usb_boot_debugger(store)&&errno==EINVAL,
			"a malformed debugger setting is reported");
		if(malformed)bcd_object_delete_element(loader,malformed);
	}
	check(!bootmgrd_bcd_usb_boot_debugger(store),"a transport with neither bootdebug nor debug never yields");
	{
		bcd_element*malformed=bcd_object_create_element(loader,0x260000a0U);
		check(malformed&&bcd_element_set_string(malformed,"bad")==0&&
			!bootmgrd_bcd_usb_boot_debugger(store)&&errno==EINVAL,
			"a malformed kernel debugger setting is reported");
		if(malformed)bcd_object_delete_element(loader,malformed);
	}
	check(bcd_object_set_boolean(other,0x260000a0U,true)==0&&
		!bootmgrd_bcd_usb_boot_debugger(store),
		"the kernel debugger of an unrelated loader does not yield");
	check(bcd_object_set_boolean(manager,0x260000a0U,true)==0&&
		!bootmgrd_bcd_usb_boot_debugger(store),
		"debug on the boot manager does not yield");
	check(bcd_object_delete_element(manager,
		bcd_object_element_by_type(manager,0x260000a0U))==0&&
		bcd_object_delete_element(other,
		bcd_object_element_by_type(other,0x260000a0U))==0,"take the debug settings back");
	check(bcd_object_set_boolean(other,0x16000010U,true)==0&&
		!bootmgrd_bcd_usb_boot_debugger(store),
		"an unrelated loader does not enable the selected entry");
	sequence[0]=other;
	check(bcd_store_set_boot_sequence(store,sequence,1)==0&&
		bootmgrd_bcd_usb_boot_debugger(store),
		"the selected boot sequence controls the debugger decision");
	check(bcd_store_set_boot_sequence(store,NULL,0)==0,
		"clear the one-time boot sequence");
	check(bcd_object_set_boolean(loader,0x260000a0U,true)==0,"turn on the kernel debugger only");
	check(bootmgrd_bcd_usb_boot_debugger(store),"the kernel debugger over the network transport yields");
	check(bcd_element_set_number(transport,2)==0&&bootmgrd_bcd_usb_boot_debugger(store),
		"the kernel debugger over USB yields");
	check(bcd_element_set_number(transport,0)==0&&!bootmgrd_bcd_usb_boot_debugger(store),
		"the kernel debugger over a serial line never yields");
	check(bcd_element_set_number(transport,1)==0&&!bootmgrd_bcd_usb_boot_debugger(store),
		"the kernel debugger over IEEE 1394 never yields");
	check(bcd_element_set_number(transport,4)==0&&!bootmgrd_bcd_usb_boot_debugger(store),
		"local kernel debugging never yields");
	check(bcd_element_set_number(transport,3)==0&&
		bcd_object_set_boolean(loader,0x260000a0U,false)==0&&
		!bootmgrd_bcd_usb_boot_debugger(store),"both debuggers off never yields");
	check(bcd_guid_parse("{66666666-7777-8888-9999-aaaaaaaaaaaa}",&inherited_guid)&&
		bcd_object_set_boolean(inherited,0x260000a0U,true)==0&&
		bcd_object_set_guid_list(loader,0x14000006U,&inherited_guid,1)==0&&
		!bootmgrd_bcd_usb_boot_debugger(store),
		"a local debug false overrides inherited true");
	check(bcd_object_delete_element(loader,
		bcd_object_element_by_type(loader,0x260000a0U))==0&&
		bootmgrd_bcd_usb_boot_debugger(store),
		"inherited debug settings enable the selected loader");
	check(bcd_object_delete_element(inherited,
		bcd_object_element_by_type(inherited,0x260000a0U))==0&&
		bcd_object_delete_element(loader,
		bcd_object_element_by_type(loader,0x14000006U))==0&&
		!bootmgrd_bcd_usb_boot_debugger(store),"no debugger setting left");
	check(bcd_object_set_boolean(loader,0x16000010U,true)==0,"turn on bootdebug for the loader");
	check(bootmgrd_bcd_usb_boot_debugger(store),"bootdebug over the network transport yields");
	check(bcd_object_set_boolean(loader,0x16000010U,false)==0&&
		bcd_guid_parse("{66666666-7777-8888-9999-aaaaaaaaaaaa}",&inherited_guid)&&
		bcd_object_set_boolean(inherited,0x16000010U,true)==0&&
		bcd_object_set_guid_list(loader,0x14000006U,&inherited_guid,1)==0&&
		!bootmgrd_bcd_usb_boot_debugger(store),
		"a local bootdebug false overrides inherited true");
	check(bcd_object_delete_element(loader,
		bcd_object_element_by_type(loader,0x16000010U))==0&&
		bootmgrd_bcd_usb_boot_debugger(store),
		"inherited bootdebug settings enable the selected loader");
	check(bcd_element_set_number(transport,0)==0,"select the serial transport");
	check(!bootmgrd_bcd_usb_boot_debugger(store),"bootdebug over a serial line never yields");
	check(bcd_element_set_number(transport,2)==0,"select the USB transport");
	check(bootmgrd_bcd_usb_boot_debugger(store),"bootdebug over USB yields");
	check(bcd_element_set_number(transport,1)==0&&
		!bootmgrd_bcd_usb_boot_debugger(store),
		"bootdebug over IEEE 1394 never yields");
	check(bcd_element_set_number(transport,4)==0&&
		!bootmgrd_bcd_usb_boot_debugger(store),
		"bootdebug over local debugging never yields");
	check(bcd_element_set_number(transport,2)==0,
		"restore the USB debug transport");
	check(bcd_store_commit(store)==0,"commit the BCD debug settings");
	bcd_store_close(store);
	check(bootmgrd_windows_debug_yield(loader_path),
		"a backslash Windows loader reads its BCD before yielding");
cleanup:
	unlink(path);
	snprintf(directory,sizeof(directory),"%s/EFI/Microsoft/Boot",root);
	rmdir(directory);
	snprintf(directory,sizeof(directory),"%s/EFI/Microsoft",root);
	rmdir(directory);
	snprintf(directory,sizeof(directory),"%s/EFI",root);
	rmdir(directory);
	rmdir(root);
}

static void test_linux_item(void){
	static boot_item item;
	static linux_boot_config result,previous;
	strcpy(item.id,"linux");strcpy(item.name,"Linux");
	item.mode=BOOT_ITEM_LINUX;
	strcpy(item.extra.linux_data.kernel,"/boot/Image");
	strcpy(item.extra.linux_data.initrd[0],"/boot/initrd");
	item.extra.linux_data.initrd_count=1;
	strcpy(item.extra.linux_data.cmdline,"console=ttyS0");
	check(bootmgrd_item_linux_config(&item,&result)==0&&result.use_initrd&&
		!strcmp(result.kernel,"/boot/Image")&&!strcmp(result.initrd,"/boot/initrd")&&
		!strcmp(result.commandline,"console=ttyS0"),"map a Linux boot item to kexec");
	previous=result;
	strcpy(item.extra.linux_data.initrd[1],"/boot/second");
	item.extra.linux_data.initrd_count=2;
	check(bootmgrd_item_linux_config(&item,&result)<0&&errno==EOPNOTSUPP&&
		!memcmp(&result,&previous,sizeof(result)),"reject unsupported multiple initrds without changing output");
	item.extra.linux_data.skip_initrd=true;
	check(bootmgrd_item_linux_config(&item,&result)==0&&!result.use_initrd&&!result.initrd[0],
		"skip configured initrds when requested");
	item.extra.linux_data.memory.size=4096;
	check(bootmgrd_item_linux_config(&item,&result)<0&&errno==EOPNOTSUPP,
		"reject unsupported memory configuration");
	item.extra.linux_data.memory.size=0;
	item.extra.linux_data.use_efi=true;
	check(bootmgrd_item_linux_config(&item,&result)<0&&errno==EOPNOTSUPP,
		"reject unsupported EFI Linux handoff");
	item.extra.linux_data.use_efi=false;
	memset(item.extra.linux_data.kernel,'k',LINUX_BOOT_PATH_MAX);
	item.extra.linux_data.kernel[LINUX_BOOT_PATH_MAX]=0;
	previous=result;
	check(bootmgrd_item_linux_config(&item,&result)<0&&errno==ENAMETOOLONG&&
		!memcmp(&result,&previous,sizeof(result)),"reject an oversized kexec path without changing output");
}

int main(void){
	test_linux_item();
	boot_calls=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
	if(boot_calls==MAP_FAILED){
		printf("FAIL: share the backend call count: %s\n",strerror(errno));
		return 1;
	}
	if((client=ipcbus_create())<0){
		printf("FAIL: open a bus: %s\n",strerror(errno));
		return 1;
	}
	test_kernel_dma_handoff();
	test_kernel_map_limit();
	efi_changed=ipcbus_create_channel(client,TEST_EFI,"Changed");
	if(efi_changed<0)printf("FAIL: create the kernel's EFI channel: %s\n",strerror(errno));
	if(set_runtimes(1)<0)printf("FAIL: publish the kernel's EFI runtimes: %s\n",strerror(errno));
	test_entries();
	test_late_record();
	test_autoboot();
	test_boot();
	test_efi_api();
	test_payloads();
	test_boot_group();
	test_read_boot_groups();
	test_namespace();
	test_missing_watch();
	test_windows_dma_handoff();
	test_windows_debug_yield();
	test_reset();
	test_shutdown();
	test_handoff();
	test_boot_image();
	bootmgrd_close(&server);
	fake_conf_end();
	(void)ipcbus_destroy(client);
	if(failures){
		printf("bootmgrd selftest: %u failure(s)\n",failures);
		return 1;
	}
	puts("bootmgrd selftest: all checks passed");
	return 0;
}
