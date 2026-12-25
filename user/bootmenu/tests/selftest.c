/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"../bootmenu-private.h"
#include"../bootmenu-ui.h"
#include"../boot-item.h"
#include"../boot-item-form.h"
#include<gui/lvgl-window.h>
#include<lvgl.h>
#include<errno.h>
#include<stdio.h>
#include<string.h>

extern unsigned bootmenu_ui_selftest(void);

static unsigned failures;

static void check(bool condition,const char*message){
	if(condition)return;
	failures++;
	printf("FAIL: %s\n",message);
}

static void test_card_input_focus(void);

static void test_flush_ready(lv_display_t*display,const lv_area_t*area,uint8_t*map){
	(void)area,(void)map;
	lv_display_flush_ready(display);
}

static void test_guid(void){
	static const uint8_t esp[16]={
		0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b,
	};
	uint8_t guid[16];
	check(
		bootmenu_guid_parse("C12A7328-F81F-11D2-BA4B-00A0C93EC93B",guid)==0&&!memcmp(guid,esp,sizeof(esp)),
		"the ESP type GUID parses to its on-disk byte order"
	);
	check(bootmenu_guid_parse("C12A7328F81F-11D2-BA4B-00A0C93EC93B0",guid)<0,"a GUID without its dashes is rejected");
	check(bootmenu_guid_parse("C12A7328-F81F-11D2-BA4B-00A0C93EC93G",guid)<0,"a GUID with a non-hex digit is rejected");
}

static void test_version_compare(void){
	check(bootmenu_version_compare("6.10","6.9")>0,"numeric segments compare by value");
	check(bootmenu_version_compare("6.9","6.10")<0,"a shorter number is older");
	check(bootmenu_version_compare("1.0~rc1","1.0")<0,"a tilde sorts before the release");
	check(bootmenu_version_compare("1.0","1.0-1")<0,"the end of a version sorts before a dash");
	check(bootmenu_version_compare("1.0-1","1.0.1")<0,"a dash sorts before a dot");
	check(bootmenu_version_compare("1.0^1","1.0.1")<0,"a caret sorts before a dot");
	check(bootmenu_version_compare("1.0a","1.01")<0,"letters sort before digits");
	check(bootmenu_version_compare("007","7")==0,"leading zeros do not count");
	check(bootmenu_version_compare("abc","abcde")<0,"a longer word is newer");
	check(bootmenu_version_compare("_1.0","1.0")==0,"characters outside the format are skipped");
}

static void test_boot_counter(void){
	char name[64];
	bool bad;
	strcpy(name,"arch+3-1");
	bootmenu_strip_boot_counter(name,&bad);
	check(!strcmp(name,"arch")&&!bad,"a boot counter with tries left is stripped");
	strcpy(name,"arch+0-3");
	bootmenu_strip_boot_counter(name,&bad);
	check(!strcmp(name,"arch")&&bad,"an entry with no tries left is bad");
	strcpy(name,"arch+5");
	bootmenu_strip_boot_counter(name,&bad);
	check(!strcmp(name,"arch")&&!bad,"a counter without done tries is stripped");
	strcpy(name,"c++");
	bootmenu_strip_boot_counter(name,&bad);
	check(!strcmp(name,"c++")&&!bad,"a plus not followed by digits stays");
	strcpy(name,"a+1x");
	bootmenu_strip_boot_counter(name,&bad);
	check(!strcmp(name,"a+1x"),"a counter must end the name");
}

static void test_vdisk_names(void){
	static const char*const wrong[]={"vdisk","vdisk0","vdisk0a","vdiska0","vdisk000","vdisk001","vdisk00p","vdisk00p0","vdisk00p1a","vdisk00-1","dm-0","xvdisk00"};
	char disk[8]="",name[16];
	bool refused=true;
	check(bootmenu_vdisk_name("vdisk00",disk)&&!strcmp(disk,"vdisk00"),"a vdisk is told by its two digits");
	check(bootmenu_vdisk_name("vdisk12p1",disk)&&!strcmp(disk,"vdisk12"),"and its first partition is of it");
	check(bootmenu_vdisk_name("vdisk03p15",disk)&&!strcmp(disk,"vdisk03"),"as is its fifteenth");
	check(bootmenu_partition_name(name,sizeof(name),"sda",12)&&!strcmp(name,"sda12"),"a number follows a letter");
	check(bootmenu_partition_name(name,sizeof(name),"dm-1",1)&&!strcmp(name,"dm-1p1"),"and is set off from a digit");
	check(!bootmenu_partition_name(name,7,"dm-1",12),"a name that does not fit is none");
	for(size_t i=0;i<sizeof(wrong)/sizeof(*wrong);i++)
		if(bootmenu_vdisk_name(wrong[i],disk))refused=false;
	check(refused,"no other name is one of a vdisk");
}

static void test_bls_ids_include_volume(void){
	char first[BOOTMENU_ID_MAX],second[BOOTMENU_ID_MAX],third[BOOTMENU_ID_MAX];
	check(bootmenu_bls_entry_id(first,sizeof(first),"vda1","bls","auxiliaryos.conf",5)==0&&
		bootmenu_bls_entry_id(second,sizeof(second),"vdb1","bls","auxiliaryos.conf",5)==0&&
		bootmenu_bls_entry_id(third,sizeof(third),"vda1","uki","auxiliaryos.efi",4)==0&&
		strcmp(first,second)&&strcmp(first,third)&&strcmp(first,BOOTMENU_ID_AUXILIARYOS)&&
		!strcmp(first,"vda1:bls:auxiliaryos"),
		"BLS IDs include volume and entry kind without colliding with built-in IDs");
}

static bool wish_is(const char*cmdline,bootmenu_wish_kind kind,const char*text){
	bootmenu_wish wish;
	return bootmenu_wish_parse(cmdline,&wish)==0&&wish.kind==kind&&!strcmp(wish.text,text);
}

static bool wish_fails(const char*cmdline,int error){
	bootmenu_wish wish={.kind=BOOTMENU_WISH_FILE};
	return bootmenu_wish_parse(cmdline,&wish)<0&&errno==error&&wish.kind==BOOTMENU_WISH_NONE;
}

static bootmenu_entry*wish_entry(bootmenu_list*list,const char*id,const char*partuuid,const char*image){
	bootmenu_entry*entry=bootmenu_list_add(list);
	strlcpy(entry->id,id,sizeof(entry->id));
	strlcpy(entry->partuuid,partuuid,sizeof(entry->partuuid));
	strlcpy(entry->image,image,sizeof(entry->image));
	return entry;
}

static void test_wish(void){
	#define KEY BOOTMENU_WISH_KEY
	#define GUID "0f3a11c2-9b1d-4d6e-8a77-00a0c93ec93b"
	static const uint8_t disk_guid[16]={
		0xc2,0x11,0x3a,0x0f,0x1d,0x9b,0x6e,0x4d,0x8a,0x77,0x00,0xa0,0xc9,0x3e,0xc9,0x3b,
	};
	static const char*const wrong[]={
		KEY,KEY "file:",KEY "partuuid:",KEY "windows:sda7",KEY "file:auxos/a.vhdx",KEY "file:/a/../b",KEY "file:/..",
		KEY "file:/a/./b",KEY "file://a",KEY "file:/a/",KEY "file:/",KEY "file:/a%2",KEY "file:/a%zz",KEY "file:/a%00b",
		KEY "file:/a%0ab",KEY "file:/a/%2e%2e/b",KEY "partuuid:" GUID "0",KEY "partuuid:0f3a11c29b1d-4d6e-8a77-00a0c93ec93b0",
		KEY "partuuid:0f3a11c2-9b1d-4d6e-8a77-00a0c93ec93g",
	};
	char text[37],line[BOOTMENU_IMAGE_MAX+64U];
	bool refused=true,many;
	bootmenu_wish wish;
	bootmenu_list list={0};
	const char*found;
	bootmenu_guid_text(disk_guid,text);
	check(!strcmp(text,GUID),"a GUID on the disk is written as people write it");
	check(wish_is("a=b " KEY "partuuid:0F3A11C2-9B1D-4D6E-8A77-00A0C93EC93B quiet\n",BOOTMENU_WISH_PARTUUID,GUID),
		"a partition is asked for by its GUID, in letters of either size");
	check(wish_is(KEY "file:/auxos/disks/win%2011%25.vhdx",BOOTMENU_WISH_FILE,"/auxos/disks/win 11%.vhdx"),
		"a disk image is asked for by its path");
	check(wish_is(KEY "file:/%E7%A3%81%e7%9b%98.vhdx",BOOTMENU_WISH_FILE,"/\xe7\xa3\x81\xe7\x9b\x98.vhdx"),
		"which may have any letters");
	for(size_t at=0;at<sizeof(wrong)/sizeof(*wrong);at++)if(!wish_fails(wrong[at],EINVAL)){
		refused=false;
		printf("not refused: %s\n",wrong[at]);
	}
	check(refused,"anything else is refused");
	check(wish_fails("quiet x" KEY "file:/a",ENOENT)&&wish_fails("",ENOENT),"without the parameter nothing is asked for");
	strcpy(line,KEY "file:/");
	memset(line+strlen(line),'a',BOOTMENU_IMAGE_MAX-1U);
	line[sizeof(KEY "file:/")-1U+BOOTMENU_IMAGE_MAX-1U]=0;
	check(wish_fails(line,EINVAL),"a path that is too long is refused, not cut");
	line[sizeof(KEY "file:/")-1U+BOOTMENU_IMAGE_MAX-2U]=0;
	check(bootmenu_wish_parse(line,&wish)==0,"the longest one is taken");

	(void)bootmenu_wish_parse(KEY "partuuid:" GUID,&wish);
	check(!bootmenu_wish_find(&wish,&list,&many)&&!many,"in an empty list there is none");
	wish_entry(&list,"sda17:bls:arch",GUID,"");
	wish_entry(&list,"windows:sda3","","");
	check(!bootmenu_wish_find(&wish,&list,&many)&&!many,"entries of other kinds and volumes are not meant");
	wish_entry(&list,"uefi:sda17",GUID,"");
	check((found=bootmenu_wish_find(&wish,&list,&many))&&!strcmp(found,"uefi:sda17"),"the UEFI default of the volume is meant");
	wish_entry(&list,"windows:sda17",GUID,"");
	check((found=bootmenu_wish_find(&wish,&list,&many))&&!strcmp(found,"windows:sda17"),"but Windows on it goes first");
	wish_entry(&list,"windows:sdb1",GUID,"");
	check(!bootmenu_wish_find(&wish,&list,&many)&&many,"of two with the same GUID none is chosen");
	(void)bootmenu_wish_parse(KEY "file:/auxos/disks/a.vhdx",&wish);
	wish_entry(&list,"windows:dm-21","","/auxos/disks/a.vhdx.old");
	wish_entry(&list,"windows:dm-31","","/auxos/disks/a.vhdx");
	check((found=bootmenu_wish_find(&wish,&list,&many))&&!strcmp(found,"windows:dm-31"),"an image is told by its whole path");
	wish.kind=BOOTMENU_WISH_NONE;
	check(!bootmenu_wish_find(&wish,&list,&many),"and nothing is found when nothing is asked for");
	bootmenu_list_clear(&list);
	#undef GUID
	#undef KEY
}

static void test_view_policy(void){
	bootmenu_list list={0};
	bootmenu_entry *entry;
	bootmenu_view_policy policy={.order="disk2,disk2,disk0",.hidden="disk1",.next_id="disk2"};
	uint8_t payload[2];
	size_t length=sizeof(payload);
	size_t selected_next=0;
	const char*ids[]={"disk0","disk1","disk2"};
	for(size_t at=0;at<3;at++){
		entry=bootmenu_list_add(&list);
		strlcpy(entry->id,ids[at],sizeof(entry->id));
	}
	bootmenu_view_apply(&list,&policy);
	check(list.count==2&&!strcmp(list.entries[0].id,"disk2")&&!strcmp(list.entries[1].id,"disk0"),
		"the item order and hidden policy are applied");
	check(bootmenu_view_default_index(&list,"disk0",&policy)==0,
		"the one-shot item takes precedence over the default");
	list.entries[0].boot_number=0x1234;
	list.entries[0].boot_number_valid=true;
	list.entries[1].boot_number=7;
	list.entries[1].boot_number_valid=true;
	check(bootmenu_view_key(LV_KEY_RIGHT,0,2,&selected_next)&&selected_next==1,
		"arrow navigation wraps");
	check(!bootmenu_view_is_error_key(LV_KEY_ESC)&&bootmenu_view_is_error_key(LV_KEY_BACKSPACE),
		"escape cancels selection while backspace requests fallback");
	check(bootmenu_view_countdown_key(LV_KEY_ENTER)&&bootmenu_view_countdown_key(LV_KEY_ESC)&&
		bootmenu_view_countdown_key(LV_KEY_LEFT)&&!bootmenu_view_countdown_key('x'),
		"navigation, cancel and action keys abort the countdown");
	check(bootmenu_view_one_shot_payload(&list.entries[0],payload,&length)==0&&
		payload[0]==0x34&&payload[1]==0x12&&length==2,"BootNext uses the entry's boot number");
	length=sizeof(payload);
	strlcpy(list.entries[1].id,"windows:sda1",sizeof(list.entries[1].id));
	check(bootmenu_view_one_shot_payload(&list.entries[1],payload,&length)==0&&
		payload[0]==7&&payload[1]==0,"a Windows UEFI entry id uses its boot number");
	length=sizeof(payload);
	list.entries[1].boot_number_valid=false;
	check(bootmenu_view_one_shot_payload(&list.entries[1],payload,&length)<0,
		"an entry without a boot number is rejected");
	policy.next_once=true;
	bootmenu_view_finish_one_shot(&policy,-EIO);
	check(policy.next_once,"a failed one-shot request stays pending");
	bootmenu_view_finish_one_shot(&policy,0);
	check(!policy.next_once,"a successful one-shot request is consumed");
	bootmenu_list_clear(&list);
}

static void test_view_policy_duplicate_order(void){
	bootmenu_list list={0};
	bootmenu_entry*entry;
	const char*ids[]={"first","second","third"};
	for(size_t at=0;at<3;at++){
		entry=bootmenu_list_add(&list);
		strlcpy(entry->id,ids[at],sizeof(entry->id));
	}
	bootmenu_view_policy policy={.order="first,second,first"};
	bootmenu_view_apply(&list,&policy);
	check(list.count==3&&!strcmp(list.entries[0].id,"first")&&
	      !strcmp(list.entries[1].id,"second")&&!strcmp(list.entries[2].id,"third"),
		"duplicate order tokens neither overflow nor duplicate entries");
	bootmenu_list_clear(&list);
}

/* Ids that were saved when the partition nvme0n1p1 was called nvme0n11 */
static void test_view_policy_old_names(void){
	static const char*const ids[]={"windows:sda1","windows:nvme0n1p1","nvme0n1p2:bls:linux","item:a1p1","windows:nvme0n1p12","windows:nvme0n11p2"};
	static const struct{const char*name,*old;bool was;}names[]={
		{"dm-1p1","dm-11",true},{"dm-1p12","dm-112",true},{"dm-11p2","dm-112",true},{"dm-1p1","dm-1p1",false},{"dm-1p1","dm-12",false},
		{"sdap1","sda1",false},{"dm-1p","dm-1",false},{"dm-1p1a","dm-11a",false},{"p1","1",false},{"dm-11","dm-1",false},
	};
	static const struct{const char*saved,*now;}texts[]={
		{"windows:nvme0n11","windows:nvme0n1p1"},{"nvme0n12:bls:linux","nvme0n1p2:bls:linux"},{"windows:nvme0n1p1","windows:nvme0n1p1"},
		{"item:a11","item:a11"},/* no partition */
		{"windows:nvme0n112","windows:nvme0n112"},/* two had it */
		{",x,,windows:nvme0n11,windows:nvme0n112,nvme0n12:bls:linux",",x,,windows:nvme0n1p1,windows:nvme0n112,nvme0n1p2:bls:linux"},
		{"",""},{",",","},
	};
	char text[96];
	bootmenu_list list={0};
	bool right=true;
	for(size_t i=0;i<sizeof(names)/sizeof(*names);i++)
		if(bootmenu_partition_was(names[i].name,strlen(names[i].name),names[i].old,strlen(names[i].old))!=names[i].was)right=false;
	check(right,"a partition is told by its name without the p");
	for(size_t at=0;at<sizeof(ids)/sizeof(*ids);at++)
		strlcpy(bootmenu_list_add(&list)->id,ids[at],sizeof(list.entries[at].id));
	right=true;
	for(size_t i=0;i<sizeof(texts)/sizeof(*texts);i++){
		strlcpy(text,texts[i].saved,sizeof(text));
		bootmenu_settle_ids(&list,text,sizeof(text));
		if(strcmp(text,texts[i].now)){
			fprintf(stderr,"%s became %s\n",texts[i].saved,text);
			right=false;
		}
	}
	check(right,"saved ids get the partition names of today, and only where one partition is meant");
	strlcpy(text,"x,windows:nvme0n11",sizeof(text));
	bootmenu_settle_ids(&list,text,strlen(text)+1U);
	check(!strcmp(text,"x,windows:nvme0n11"),"a list without room stays as it is");
	/* Hidden first, one of the two that nvme0n112 was must not make it mean the other. */
	strlcpy(text,"windows:nvme0n112",sizeof(text));
	bootmenu_settle_ids(&list,text,sizeof(text));
	bootmenu_view_apply(&list,&(bootmenu_view_policy){.hidden="windows:nvme0n1p12"});
	check(list.count==5&&bootmenu_view_default_index(&list,text,NULL)==0&&
		!strcmp(bootmenu_resolve_default(&list,text,true),BOOTMENU_ID_AUXILIARYOS),"hiding one of two does not settle it");
	strlcpy(list.entries[0].id,"windows:nvme0n11",sizeof(list.entries[0].id));
	strlcpy(text,"windows:nvme0n11",sizeof(text));
	bootmenu_settle_ids(&list,text,sizeof(text));
	check(!strcmp(text,"windows:nvme0n11"),"a disk that has the name now comes first");
	bootmenu_list_clear(&list);
}

/* Entries with one title, from volumes of which each is told by its image, its label or its device */
static void test_tell_apart(void){
	static const bootmenu_volume volumes[]={
		{.device="dm-1p1",.root="fat://[block:kernel:dm-1p1]",.label="ESP",.source="sda1 /auxos/disks/test.vhdx",.image="/auxos/disks/test.vhdx"},
		{.device="vdisk00p1",.root="fat://[block:kernel:vdisk00p1]",.label="ESP",.source="sda1 /auxos/disks/windows11.vhdx"},
		{.device="sda7",.root="fat://[block:kernel:sda7]",.label="SYSTEM"},
		{.device="sda8",.root="fat://[block:kernel:sda8]"},
		{.device="dm-2p1",.root="fat://[block:kernel:dm-2p1]",.source="sda1 /other/test.vhdx",.image="/other/test.vhdx"},
		{.device="dm-3p1",.root="fat://[block:kernel:dm-3p1]",
			.image="/a/一個名字很長很長很長很長很長很長很長很長的磁碟映像檔-第二份.vhdx"},
		{.device="dm-4p1",.root="fat://[block:kernel:dm-4p1]",
			.image="/a/a-long-name-that-goes-on-for-a-while-ONE-before-it-comes-to-its-end.vhdx"},
		{.device="dm-5p1",.root="fat://[block:kernel:dm-5p1]",
			.image="/a/a-long-name-that-goes-on-for-a-while-TWO-before-it-comes-to-its-end.vhdx"},
	};
	static const struct{unsigned volume;const char*title,*want;}cases[]={
		{0,"Windows Boot Manager","Windows Boot Manager (dm-1p1)"},
		{1,"Windows Boot Manager","Windows Boot Manager (windows11.vhdx)"},
		{2,"Windows Boot Manager","Windows Boot Manager (SYSTEM)"},
		{3,"Windows Boot Manager","Windows Boot Manager (sda8)"},
		{4,"Windows Boot Manager","Windows Boot Manager (dm-2p1)"},
		{0,"UEFI OS (ESP)","UEFI OS (ESP) (test.vhdx)"},{1,"UEFI OS (ESP)","UEFI OS (ESP) (windows11.vhdx)"},
		{2,"Linux","Linux"},{2,"Linux","Linux"},{3,"Only one","Only one"},
		{6,"Long","Long (dm-4p1)"},{7,"Long","Long (dm-5p1)"},
	};
	bootmenu_list list={0};
	bool right=true;
	for(size_t at=0;at<sizeof(cases)/sizeof(*cases);at++){
		bootmenu_entry*entry=bootmenu_list_add(&list);
		strlcpy(entry->title,cases[at].title,sizeof(entry->title));
		snprintf(entry->path,sizeof(entry->path),"%s/EFI/BOOT/BOOTAA64.EFI",volumes[cases[at].volume].root);
		snprintf(entry->id,sizeof(entry->id),"id%zu",at);
	}
	bootmenu_note_volumes(&list,volumes,sizeof(volumes)/sizeof(*volumes));
	bootmenu_tell_apart(&list);
	for(size_t at=0;at<sizeof(cases)/sizeof(*cases);at++)
		if(strcmp(list.entries[at].title,cases[at].want)||strncmp(list.entries[at].id,"id",2)){
			fprintf(stderr,"title %zu: %s\n",at,list.entries[at].title);
			right=false;
		}
	check(right,"entries with one title are told apart, others are left alone");
	bootmenu_list_clear(&list);
	for(unsigned at=0;at<2;at++){
		bootmenu_entry*entry=bootmenu_list_add(&list);
		strlcpy(entry->title,"Windows",sizeof(entry->title));
		snprintf(entry->path,sizeof(entry->path),"%s/x.efi",volumes[at?5:2].root);
	}
	bootmenu_note_volumes(&list,volumes,sizeof(volumes)/sizeof(*volumes));
	bootmenu_tell_apart(&list);
	const char*title=list.entries[1].title;
	size_t length=strlen(title);
	check(length<=strlen("Windows ()")+BOOTMENU_TITLE_NAME_MAX&&!strncmp(title,"Windows (一個名字",strlen("Windows (一個名字"))&&
		strstr(title,"…")&&length>strlen("第二份.vhdx)")&&!strcmp(title+length-strlen("第二份.vhdx)"),"第二份.vhdx)"),
		"a long name keeps its start and its end, in whole characters");
	bootmenu_list_clear(&list);
}

/* What is shown is told apart, not only what the entries were called */
static void test_tell_apart_shown(void){
	static const bootmenu_volume volumes[]={
		{.device="sda1",.root="fat://[block:kernel:sda1]",.label="foo"},
		{.device="sdb1",.root="fat://[block:kernel:sdb1]",.label="bar"},
		{.device="sdc1",.root="fat://[block:kernel:sdc1]",.label="other"},
		{.device="sdd1",.root="fat://[block:kernel:sdd1]",.label="a\tb\x7f\xe2\x80\xae" "c\xc2\x85\xe2\x81\xa6"},
		{.device=""},	/* none: a boot item that somebody made */
	};
	static const struct{unsigned volume;const char*title,*want;}cases[]={
		/* a name added gives the title of a third one */
		{0,"Windows","Windows (sda1)"},{1,"Windows","Windows (bar)"},{2,"Windows (foo)","Windows (foo) (other)"},
		/* a name with characters that break the line or turn its order */
		{2,"Tool","Tool (other)"},{3,"Tool","Tool (a?b??c?\?)"},
		/* boot items keep their titles, whatever those look like */
		{0,"Same","Same (sda1, 2)"},{1,"Same","Same (bar)"},{4,"Same (foo)","Same (foo)"},{4,"Same (sda1)","Same (sda1)"},
		{4,"Mine","Mine"},{2,"Mine","Mine (other)"},
	};
	bootmenu_list list={0};
	bool right=true;
	char title[BOOTMENU_TEXT_MAX];
	for(size_t at=0;at<sizeof(cases)/sizeof(*cases);at++){
		bootmenu_entry*entry=bootmenu_list_add(&list);
		strlcpy(entry->title,cases[at].title,sizeof(entry->title));
		snprintf(entry->path,sizeof(entry->path),"%s/x.efi",volumes[cases[at].volume].root);
	}
	bootmenu_note_volumes(&list,volumes,sizeof(volumes)/sizeof(*volumes));
	bootmenu_tell_apart(&list);
	for(size_t at=0;at<sizeof(cases)/sizeof(*cases);at++)
		if(strcmp(list.entries[at].title,cases[at].want)){
			fprintf(stderr,"title %zu: %s\n",at,list.entries[at].title);
			right=false;
		}
	check(right,"a name that gives the title of another entry is not enough, and shows no control characters");
	bootmenu_list_clear(&list);
	/* from one that leaves room for the device only to one that leaves none */
	right=true;
	for(size_t length=90;length<sizeof(title);length++){
		memset(title,'x',length);
		title[length]=0;
		for(unsigned at=0;at<2;at++){
			bootmenu_entry*entry=bootmenu_list_add(&list);
			strlcpy(entry->title,title,sizeof(entry->title));
			snprintf(entry->path,sizeof(entry->path),"%s/x.efi",volumes[at].root);
		}
		bootmenu_note_volumes(&list,volumes,sizeof(volumes)/sizeof(*volumes));
		bootmenu_tell_apart(&list);
		for(unsigned at=0;at<2;at++){
			const char*shown=list.entries[at].title,*name=length>92?at?" (sdb1)":" (sda1)":at?" (bar)":" (foo)";
			size_t used=strlen(shown);
			if(used>strlen(name)&&!strcmp(shown+used-strlen(name),name))continue;
			fprintf(stderr,"title of %zu: %s\n",length,shown);
			right=false;
		}
		bootmenu_list_clear(&list);
	}
	check(right,"long titles are told apart too");
}

static void test_wire_policy(void){
	bootmenu_list source={0},copy={0};
	bootmenu_entry*entry=bootmenu_list_add(&source);
	ipcbus_writer writer={0};
	ipcbus_view value;
	uint64_t generation;
	strlcpy(source.order,"disk1,disk0",sizeof(source.order));
	strlcpy(source.hidden,"disk2",sizeof(source.hidden));
	strlcpy(source.next_id,"disk1",sizeof(source.next_id));
	strlcpy(entry->id,"disk1",sizeof(entry->id));
	strlcpy(entry->partuuid,"0f3a11c2-9b1d-4d6e-8a77-00a0c93ec93b",sizeof(entry->partuuid));
	strlcpy(entry->image,"/auxos/disks/a.vhdx",sizeof(entry->image));
	entry->boot_number=7;
	entry->boot_number_valid=true;
	ipcbus_writer_init(&writer,NULL,0);
	bootmenu_wire_write(&writer,42,&source);
	value=ipcbus_view_root(writer.buf,writer.len,NULL);
	check(bootmenu_wire_read(value,&generation,&copy)==0&&generation==42&&
		!strcmp(copy.order,source.order)&&!strcmp(copy.hidden,source.hidden)&&
		!strcmp(copy.next_id,source.next_id)&&copy.entries[0].boot_number==7&&
		!strcmp(copy.entries[0].partuuid,entry->partuuid)&&!strcmp(copy.entries[0].image,entry->image),
		"wire preserves the boot policy and boot number");
	ipcbus_writer_fini(&writer);
	bootmenu_list_clear(&copy);
}

static void test_wire_bounds(void){
	bootmenu_list list={0};
	ipcbus_writer writer={0};
	ipcbus_view value;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"generation");ipcbus_write_int(&writer,1);
	ipcbus_write_key(&writer,"entries");ipcbus_write_array_begin(&writer);
	for(size_t at=0;at<BOOTMENU_ENTRY_MAX+1U;at++){
		char id[16];
		snprintf(id,sizeof(id),"item%zu",at);
		ipcbus_write_map_begin(&writer);
		ipcbus_write_key(&writer,"id");ipcbus_write_string(&writer,id);
		ipcbus_write_key(&writer,"parent");ipcbus_write_string(&writer,"");
		ipcbus_write_key(&writer,"title");ipcbus_write_string(&writer,id);
		ipcbus_write_key(&writer,"detail");ipcbus_write_string(&writer,"");
		ipcbus_write_key(&writer,"backend");ipcbus_write_string(&writer,"test");
		ipcbus_write_key(&writer,"badge");ipcbus_write_string(&writer,"");
		ipcbus_write_key(&writer,"icon");ipcbus_write_string(&writer,"");
		ipcbus_write_key(&writer,"version");ipcbus_write_string(&writer,"");
		ipcbus_write_key(&writer,"action");ipcbus_write_int(&writer,BOOTMENU_ACTION_EFI);
		ipcbus_write_map_end(&writer);
	}
	ipcbus_write_array_end(&writer);
	ipcbus_write_key(&writer,"order");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"hidden");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"next_id");ipcbus_write_string(&writer,"");
	ipcbus_write_map_end(&writer);
	value=ipcbus_view_root(writer.buf,writer.len,NULL);
	check(bootmenu_wire_read(value,NULL,&list)==0&&list.count==BOOTMENU_ENTRY_MAX,
		"wire truncates an entry list above the bound");
	ipcbus_writer_fini(&writer);
	bootmenu_list_clear(&list);
}

static void test_wire_rejects_truncation(void){
	bootmenu_list copy={0};
	ipcbus_writer writer={0};
	ipcbus_view value;
	char long_id[BOOTMENU_TEXT_MAX+2U];
	memset(long_id,'x',sizeof(long_id)-1U);
	long_id[sizeof(long_id)-1U]=0;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"generation");ipcbus_write_int(&writer,1);
	ipcbus_write_key(&writer,"entries");ipcbus_write_array_begin(&writer);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"id");ipcbus_write_string(&writer,long_id);
	ipcbus_write_key(&writer,"title");ipcbus_write_string(&writer,"Long");
	ipcbus_write_key(&writer,"detail");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"backend");ipcbus_write_string(&writer,"UEFI");
	ipcbus_write_key(&writer,"badge");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"icon");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"version");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"boot_number_valid");ipcbus_write_bool(&writer,true);
	ipcbus_write_key(&writer,"boot_number");ipcbus_write_int(&writer,1);
	ipcbus_write_key(&writer,"bad");ipcbus_write_bool(&writer,false);
	ipcbus_write_key(&writer,"action");ipcbus_write_int(&writer,BOOTMENU_ACTION_EFI);
	ipcbus_write_map_end(&writer);ipcbus_write_array_end(&writer);
	ipcbus_write_key(&writer,"order");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"hidden");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"next_id");ipcbus_write_string(&writer,"");
	ipcbus_write_map_end(&writer);
	value=ipcbus_view_root(writer.buf,writer.len,NULL);
	check(bootmenu_wire_read(value,NULL,&copy)==0&&!copy.count,
		"wire drops an entry whose ID would be truncated");
	ipcbus_writer_fini(&writer);
	bootmenu_list_clear(&copy);
}

static void test_vhdmap_image_limits(void){
	char image[BOOTMENU_IMAGE_MAX],source[BOOTMENU_TEXT_MAX];
	char oversize[BOOTMENU_IMAGE_MAX+64U];
	size_t prefix;
	check(bootmenu_vhdmap_parse("sda10 /data/auxos/disks/win11.vhdx\n",
		image,sizeof(image),source,sizeof(source))==0&&
		!strcmp(image,"/auxos/disks/win11.vhdx"),
		"vhdmap parses an Android-data disk image path");
	prefix=(size_t)snprintf(oversize,sizeof(oversize),"sda10 /data/");
	memset(oversize+prefix,'x',BOOTMENU_IMAGE_MAX);
	oversize[prefix+BOOTMENU_IMAGE_MAX]=0;
	errno=0;
	check(bootmenu_vhdmap_parse(oversize,image,sizeof(image),source,sizeof(source))<0&&
		errno==ENAMETOOLONG&&!image[0],
		"vhdmap refuses a disk image path that does not fit in BOOTMENU_IMAGE_MAX");
	errno=0;
	check(bootmenu_vhdmap_parse("malformed-without-space\n",image,sizeof(image),NULL,0)<0&&
		errno==EINVAL,"vhdmap refuses a malformed record without a path");
}

static void test_wire_rejects_oversize_image(void){
	bootmenu_list copy={0};
	ipcbus_writer writer={0};
	ipcbus_view value;
	char oversize[BOOTMENU_IMAGE_MAX+2U];
	oversize[0]='/';
	memset(oversize+1,'a',BOOTMENU_IMAGE_MAX-1U);
	oversize[BOOTMENU_IMAGE_MAX]=0;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"generation");ipcbus_write_int(&writer,1);
	ipcbus_write_key(&writer,"entries");ipcbus_write_array_begin(&writer);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"id");ipcbus_write_string(&writer,"img-over");
	ipcbus_write_key(&writer,"parent");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"title");ipcbus_write_string(&writer,"Windows");
	ipcbus_write_key(&writer,"detail");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"backend");ipcbus_write_string(&writer,"UEFI");
	ipcbus_write_key(&writer,"badge");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"icon");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"version");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"image");ipcbus_write_string(&writer,oversize);
	ipcbus_write_key(&writer,"bad");ipcbus_write_bool(&writer,false);
	ipcbus_write_key(&writer,"action");ipcbus_write_int(&writer,BOOTMENU_ACTION_EFI);
	ipcbus_write_map_end(&writer);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"id");ipcbus_write_string(&writer,"plain-efi");
	ipcbus_write_key(&writer,"parent");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"title");ipcbus_write_string(&writer,"Plain");
	ipcbus_write_key(&writer,"detail");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"backend");ipcbus_write_string(&writer,"UEFI");
	ipcbus_write_key(&writer,"badge");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"icon");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"version");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"image");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"bad");ipcbus_write_bool(&writer,false);
	ipcbus_write_key(&writer,"action");ipcbus_write_int(&writer,BOOTMENU_ACTION_EFI);
	ipcbus_write_map_end(&writer);
	ipcbus_write_array_end(&writer);
	ipcbus_write_key(&writer,"order");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"hidden");ipcbus_write_string(&writer,"");
	ipcbus_write_key(&writer,"next_id");ipcbus_write_string(&writer,"");
	ipcbus_write_map_end(&writer);
	value=ipcbus_view_root(writer.buf,writer.len,NULL);
	check(bootmenu_wire_read(value,NULL,&copy)==0&&copy.count==1&&
		!strcmp(copy.entries[0].id,"plain-efi")&&!copy.entries[0].image[0],
		"wire drops an entry whose image path would be truncated instead of clearing it");
	ipcbus_writer_fini(&writer);
	bootmenu_list_clear(&copy);
}

static void test_wire_rejects_duplicate_ids(void){
	bootmenu_list list={0},copy={0};
	bootmenu_entry *entry;
	ipcbus_writer writer={0};
	ipcbus_view value;
	for(size_t at=0;at<2;at++){
		entry=bootmenu_list_add(&list);
		strlcpy(entry->id,"duplicate",sizeof(entry->id));
		entry->boot_number=(uint16_t)at;
		entry->boot_number_valid=true;
	}
	ipcbus_writer_init(&writer,NULL,0);
	bootmenu_wire_write(&writer,1,&list);
	value=ipcbus_view_root(writer.buf,writer.len,NULL);
	check(bootmenu_wire_read(value,NULL,&copy)==0&&copy.count==1,
		"wire drops a duplicate entry ID without rejecting the list");
	ipcbus_writer_fini(&writer);
	bootmenu_list_clear(&copy);
	bootmenu_list_clear(&list);
}

static void test_wire_preserves_missing_boot_number(void){
	bootmenu_list source={0},copy={0};
	bootmenu_entry*entry=bootmenu_list_add(&source);
	ipcbus_writer writer={0};
	ipcbus_view value;
	if(!entry){check(false,"allocate continuation entry");return;}
	strlcpy(entry->id,BOOTMENU_ID_AUXILIARYOS,sizeof(entry->id));
	entry->action=BOOTMENU_ACTION_CONTINUE;
	ipcbus_writer_init(&writer,NULL,0);
	bootmenu_wire_write(&writer,1,&source);
	value=ipcbus_view_root(writer.buf,writer.len,NULL);
	check(bootmenu_wire_read(value,NULL,&copy)==0&&copy.count==1&&
		!copy.entries[0].boot_number_valid&&
		copy.entries[0].action==BOOTMENU_ACTION_CONTINUE,
		"wire preserves a continuation without a firmware boot number");
	ipcbus_writer_fini(&writer);
	bootmenu_list_clear(&source);
	bootmenu_list_clear(&copy);
}

static void test_view_selection(void){
	bootmenu_list list={0};
	bootmenu_entry *entry;
	bootmenu_view_policy policy={.next_id="next"};
	size_t index=99;
	const char*ids[]={"default","next","fallback"};
	for(size_t at=0;at<3;at++){
		entry=bootmenu_list_add(&list);
		strlcpy(entry->id,ids[at],sizeof(entry->id));
	}
	list.entries[0].bad=true;
	check(bootmenu_view_select(false,NULL,0,"default",&policy,&list,&index)&&index==1,
		"unloaded policy selection keeps the one-shot item over the default");
	list.entries[1].bad=true;
	check(bootmenu_view_select(false,NULL,0,"default",&policy,&list,&index)&&index==2,
		"bad default and next items fall back to a usable item");
	list.entries[1].bad=false;
	check(bootmenu_view_select(true,"default",1,"default",&policy,&list,&index)&&index==0,
		"interactive selection survives a data update");
	check(bootmenu_view_select(true,NULL,2,"default",&policy,&list,&index)&&index==2,
		"keyboard and remote selections share the same index");
	bootmenu_list_clear(&list);
}

static void test_fallback_once(void){
	bootmenu_list list={0};
	bootmenu_entry *entry;
	size_t next=99;
	const char*ids[]={"bad","first","other-folder","second"};
	for(size_t at=0;at<4;at++){
		entry=bootmenu_list_add(&list);
		strlcpy(entry->id,ids[at],sizeof(entry->id));
		if(at==2)strlcpy(entry->parent,"folder2",sizeof(entry->parent));
		else strlcpy(entry->parent,"folder",sizeof(entry->parent));
	}
	list.entries[0].bad=true;
	check(bootmenu_view_fallback(&list,0,&next)&&next==1,"fallback advances one usable item");
	next=99;
	check(bootmenu_view_fallback(&list,1,&next)&&next==3,
		"fallback skips usable items hidden in another folder");
	next=99;
	check(bootmenu_view_fallback(&list,3,&next)&&next==1,"fallback wraps once among visible siblings");
	bootmenu_list_clear(&list);
}

static void test_fallback_single_usable(void){
	bootmenu_list list={0};
	bootmenu_entry*entry=bootmenu_list_add(&list);
	size_t next=99;
	strlcpy(entry->id,"only",sizeof(entry->id));
	check(!bootmenu_view_fallback(&list,0,&next),"a single usable item does not jump");
	bootmenu_list_clear(&list);
}

static void test_countdown_starts_after_entries(void){
	check(bootmenu_view_start_timeout(false,false,10),
		"timeout has a fallback before the first entries update");
	check(bootmenu_view_start_timeout(true,false,10),
		"timeout starts after the first entries update");
	check(!bootmenu_view_start_timeout(true,true,10),
		"interaction before the timeout suppresses automatic boot");
	check(!bootmenu_view_start_timeout(true,false,-1),
		"negative timeout waits for a choice");
}

static void test_fallback_policy(void){
	bootmenu_list list={0};
	bootmenu_entry*entry;
	const char*ids[]={"bad","next"};
	for(size_t at=0;at<2;at++){
		entry=bootmenu_list_add(&list);
		strlcpy(entry->id,ids[at],sizeof(entry->id));
	}
	list.entries[0].bad=true;
	check(bootmenu_view_default_index(&list,NULL,NULL)==1,
		"a bad default falls back to a usable item");
	list.entries[1].bad=true;
	check(bootmenu_view_default_index(&list,NULL,NULL)==0,
		"all bad items remain visible for error reporting");
	bootmenu_list_clear(&list);
}

static void test_policy_merge_keeps_explicit_next(void){
	bootmenu_view_policy target={.next_id="cli",.next_once=true,.next_cli=true};
	bootmenu_view_policy source={.next_id="conf",.next_once=true};
	bootmenu_view_policy defaults={.next_id="default"};
	bootmenu_view_policy_merge(&target,&source,&defaults);
	check(target.next_id&&!strcmp(target.next_id,"cli")&&target.next_once,
		"an explicit one-shot is not replaced by confd's stale one-shot");
	target=(bootmenu_view_policy){.next_id="cli",.next_once=true,.next_cli=true};
	source=(bootmenu_view_policy){.order="conf",.hidden="hidden"};
	defaults=(bootmenu_view_policy){.next_id="default"};
	bootmenu_view_policy_merge(&target,&source,&defaults);
	check(target.next_id&&!strcmp(target.next_id,"cli")&&target.next_once,
		"an explicit one-shot survives a data update without next_id");
	target=(bootmenu_view_policy){.order="cli-order",.hidden="cli-hidden"};
	source=(bootmenu_view_policy){.order="conf-order",.hidden="conf-hidden"};
	bootmenu_view_policy_merge(&target,&source,NULL);
	check(!strcmp(target.order,"cli-order")&&!strcmp(target.hidden,"cli-hidden"),
		"explicit command-line order and hidden policy stay highest priority");
}

static void test_bls_conf(void){
	static const char text[]=
		"\xef\xbb\xbf# comment\n"
		"title   Arch Linux  \n"
		"version 6.10.1-arch1\r\n"
		"machine-id 0123456789abcdef0123456789abcdef\n"
		"sort-key arch\n"
		"architecture aa64\n"
		"linux /vmlinuz-linux\n"
		"initrd /amd-ucode.img\n"
		"initrd /initramfs-linux.img\n"
		"options root=UUID=1234 rw\n"
		"options quiet\n"
		"devicetree /dtbs/board.dtb\n"
		"unknown-key whatever\n";
	bootmenu_bls_conf conf;
	check(bootmenu_bls_parse_conf(text,sizeof(text)-1U,&conf)==0,"a Type #1 entry parses");
	check(!strcmp(conf.title,"Arch Linux"),"the title loses its trailing spaces");
	check(!strcmp(conf.version,"6.10.1-arch1"),"a CRLF line ending is trimmed");
	check(!strcmp(conf.sort_key,"arch")&&!strcmp(conf.architecture,"aa64"),"sort-key and architecture parse");
	check(!strcmp(conf.linux_path,"/vmlinuz-linux")&&!conf.efi_path[0],"the linux key parses");
	check(conf.initrd_count==2&&!strcmp(conf.initrd[1],"/initramfs-linux.img"),"every initrd is kept in order");
	check(!strcmp(conf.options,"root=UUID=1234 rw quiet"),"repeated options are joined");
	check(conf.devicetree,"a devicetree key is noticed");
	check(bootmenu_bls_parse_conf("uki /EFI/Linux/x.efi\n",21,&conf)==0&&
		!strcmp(conf.efi_path,"/EFI/Linux/x.efi"),"the uki key names an EFI image");
}

static void test_os_release(void){
	static const char text[]=
		"NAME=\"Arch Linux\"\n"
		"PRETTY_NAME='Arch Linux ARM'\n"
		"ID=arch\n"
		"VERSION_ID=\"2026.10\\\"x\"\n"
		"# IMAGE_ID=ignored\n"
		"IMAGE_VERSION=7 \n";
	bootmenu_os_release release;
	check(bootmenu_os_release_parse(text,sizeof(text)-1U,&release)==0,"os-release parses");
	check(!strcmp(release.name,"Arch Linux")&&!strcmp(release.pretty_name,"Arch Linux ARM"),"quotes are removed");
	check(!strcmp(release.id,"arch"),"an unquoted value is kept");
	check(!strcmp(release.version_id,"2026.10\"x"),"a backslash escapes in double quotes");
	check(!release.image_id[0]&&!strcmp(release.image_version,"7"),"comments are skipped and values trimmed");
}

static void test_pe_section(void){
	uint8_t image[512]={0};
	size_t offset=0,length=0;
	image[0]='M',image[1]='Z',image[0x3c]=0x80;
	memcpy(image+0x80,"PE\0\0",4);
	image[0x80+6]=2;
	image[0x80+20]=0x10;
	memcpy(image+0x80+24+0x10,".linux",6);
	memcpy(image+0x80+24+0x10+40,".osrel",6);
	image[0x80+24+0x10+40+8]=0x20;
	image[0x80+24+0x10+40+12]=0x00,image[0x80+24+0x10+40+13]=0x02;
	image[0x80+24+0x10+40+16]=0x00,image[0x80+24+0x10+40+17]=0x02;
	image[0x80+24+0x10+40+20]=0x00,image[0x80+24+0x10+40+21]=0x04;
	check(
		bootmenu_pe_section(image,sizeof(image),".osrel",&offset,&length)==0&&offset==0x400&&length==0x20,
		"a section is found with its file offset and data size"
	);
	check(bootmenu_pe_section(image,sizeof(image),".linux",&offset,&length)==0,"the first section is found");
	check(bootmenu_pe_section(image,sizeof(image),".cmdline",&offset,&length)<0,"a missing section is reported");
	check(bootmenu_pe_section(image,sizeof(image),".osre",&offset,&length)<0,"a section name must match whole");
	image[0]='X';
	check(bootmenu_pe_section(image,sizeof(image),".osrel",&offset,&length)<0,"a file without MZ is not PE");
}

static void test_sort(void){
	static bootmenu_entry entries[5];
	memset(entries,0,sizeof(entries));
	strcpy(entries[0].id,"zzz-old"),strcpy(entries[0].sort_key,"arch"),strcpy(entries[0].version,"6.9");
	strcpy(entries[1].id,"aaa-new"),strcpy(entries[1].sort_key,"arch"),strcpy(entries[1].version,"6.10");
	strcpy(entries[2].id,"plain-1"),strcpy(entries[2].version,"1");
	strcpy(entries[3].id,"plain-2");
	strcpy(entries[4].id,"failed"),strcpy(entries[4].sort_key,"a"),entries[4].bad=true;
	bootmenu_sort_bls(entries,5);
	check(!strcmp(entries[0].id,"aaa-new")&&!strcmp(entries[1].id,"zzz-old"),"the newest version of a sort-key comes first");
	check(!strcmp(entries[2].id,"plain-2")&&!strcmp(entries[3].id,"plain-1"),"entries without sort-key follow, newest id first");
	check(!strcmp(entries[4].id,"failed"),"a failed boot-counted entry sorts last");
}

static void test_words(void){
	static bootmenu_entry entry;
	memset(&entry,0,sizeof(entry));
	check(bootmenu_entry_add_argument(&entry,"initrd=/a.img")==0,"an argument is added");
	check(bootmenu_entry_add_words(&entry,"  root=/dev/sda2 \t rw  quiet ")==0,"options are split into words");
	check(
		entry.arguments_size==sizeof("initrd=/a.img")+sizeof("root=/dev/sda2")+sizeof("rw")+sizeof("quiet")&&
		!strcmp(entry.arguments+sizeof("initrd=/a.img")+sizeof("root=/dev/sda2"),"rw"),
		"words keep their order, NUL-separated"
	);
}

static void test_boot_item(void){
	static boot_item item;
	memset(&item,0,sizeof(item));
	strcpy(item.id,"linux-1");
	strcpy(item.name,"Linux");
	item.mode=BOOT_ITEM_LINUX;
	check(boot_item_validate(&item)<0,"Linux items require an image");
	strcpy(item.extra.linux_data.kernel,"/boot/Image");
	check(boot_item_validate(&item)==0,"a Linux item accepts a kernel path");
	item.extra.linux_data.memory.base=0x1000;
	check(boot_item_validate(&item)<0,"a memory base without a size is refused");
	item.extra.linux_data.memory.size=0x1000;
	check(boot_item_validate(&item)==0,"a complete optional memory region is accepted");
	item.extra.linux_data.kernel_address.base=0x2000;
	check(boot_item_validate(&item)<0,"a partial custom region is refused even when disabled");
	item.extra.linux_data.kernel_address.base=0;
	item.extra.linux_data.memory.base=0;
	item.extra.linux_data.memory.size=0;
	strcpy(item.parent,item.id);
	check(boot_item_validate(&item)<0,"an item cannot be its own parent");
	item.parent[0]=0;
	strcpy(item.id,"../bad");
	check(boot_item_validate(&item)<0,"an item id cannot escape its config path");
	strcpy(item.id,"efi-1");
	memset(&item.extra,0,sizeof(item.extra));
	item.mode=BOOT_ITEM_EFI;
	check(boot_item_validate(&item)<0,"EFI items require a path or volume GUID");
	strcpy(item.extra.efi.path,"/EFI/BOOT/BOOTAA64.EFI");
	check(boot_item_validate(&item)==0,"an EFI item accepts a path");
	strcpy(item.extra.efi.firmware_volume_guid,"{12345678-1234-1234-1234-123456789abc}");
	check(boot_item_validate(&item)<0,"EFI paths and volume GUIDs are mutually exclusive");
	item.mode=BOOT_ITEM_UEFI_OPTION;
	check(boot_item_validate(&item)==0,"a firmware option item is accepted");
	item.mode=(boot_item_mode)99;
	check(boot_item_validate(&item)<0,"unknown boot item modes are rejected");
}

static void test_boot_item_codec(void){
	static boot_item item,decoded;
	ipcbus_value*value;
	memset(&item,0,sizeof(item));
	strcpy(item.id,"custom-linux");
	strcpy(item.name,"Custom Linux");
	strcpy(item.parent,"tools");
	item.enabled=true;
	item.shown=true;
	item.persist=true;
	item.mode=BOOT_ITEM_LINUX;
	strcpy(item.extra.linux_data.kernel,"/boot/Image");
	strcpy(item.extra.linux_data.initrd[0],"/boot/first.img");
	strcpy(item.extra.linux_data.initrd[1],"/boot/second.img");
	item.extra.linux_data.initrd_count=2;
	strcpy(item.extra.linux_data.dtbo[0],"/boot/overlay.dtbo");
	item.extra.linux_data.dtbo_count=1;
	strcpy(item.extra.linux_data.cmdline,"root=/dev/vda1 | console=ttyS0");
	item.extra.linux_data.memory.base=UINT64_C(0x8000000000000000);
	item.extra.linux_data.memory.size=0x1000;
	item.extra.linux_data.skip_dtb=true;
	value=boot_item_encode(&item);
	check(value&&boot_item_decode(&decoded,value)==0&&
		!strcmp(decoded.id,item.id)&&!strcmp(decoded.parent,item.parent)&&
		decoded.enabled&&decoded.shown&&decoded.persist&&
		decoded.extra.linux_data.initrd_count==2&&
		!strcmp(decoded.extra.linux_data.initrd[1],"/boot/second.img")&&
		decoded.extra.linux_data.dtbo_count==1&&
		!strcmp(decoded.extra.linux_data.cmdline,item.extra.linux_data.cmdline)&&
		decoded.extra.linux_data.memory.base==item.extra.linux_data.memory.base&&
		decoded.extra.linux_data.memory.size==item.extra.linux_data.memory.size&&
		decoded.extra.linux_data.skip_dtb,
		"structured Linux data preserves lists, regions and flags");
	if(value){
		check(ipcbus_value_set(value,"mode",ipcbus_value_int(99))==0&&
			boot_item_decode(&decoded,value)<0&&
			!strcmp(decoded.id,"custom-linux"),
			"a malformed item leaves the destination unchanged");
		ipcbus_value_free(value);
	}
	memset(&item.extra,0,sizeof(item.extra));
	item.mode=BOOT_ITEM_EFI;
	strcpy(item.extra.efi.path,"/EFI/BOOT/BOOTAA64.EFI");
	strcpy(item.extra.efi.options,"argument|with delimiter");
	item.extra.efi.options_widechar=true;
	value=boot_item_encode(&item);
	check(value&&boot_item_decode(&decoded,value)==0&&
		!strcmp(decoded.extra.efi.options,item.extra.efi.options)&&
		decoded.extra.efi.options_widechar,
		"structured EFI data preserves options and their encoding");
	ipcbus_value_free(value);
	item.mode=BOOT_ITEM_UEFI_OPTION;
	item.extra.uefi_option=UINT16_MAX;
	value=boot_item_encode(&item);
	check(value&&boot_item_decode(&decoded,value)==0&&
		decoded.extra.uefi_option==UINT16_MAX,
		"structured firmware options preserve the complete 16-bit value");
	ipcbus_value_free(value);
}

static void test_boot_item_form(void){
	static char paths[BOOT_CONFIG_PATH_COUNT_MAX][BOOT_CONFIG_PATH_MAX];
	boot_config_memory_region region={0};
	uint16_t option=0;
	size_t count=0;
	check(boot_item_parse_paths("/boot/first\n/boot/second",paths,&count)==0&&
		count==2&&!strcmp(paths[0],"/boot/first")&&!strcmp(paths[1],"/boot/second"),
		"the form preserves multiple paths and their order");
	check(boot_item_parse_paths("/boot/first\n\n/boot/third",paths,&count)<0&&
		count==2&&!strcmp(paths[1],"/boot/second"),
		"a blank path rejects the edit without changing the previous list");
	check(boot_item_parse_paths("1\n2\n3\n4\n5\n6\n7\n8\n9",paths,&count)<0&&
		errno==E2BIG&&count==2&&!strcmp(paths[1],"/boot/second"),
		"too many paths are rejected without truncation");
	check(boot_item_parse_region("0xffffffffffffe000","0x1000",&region)==0&&
		region.base==UINT64_C(0xffffffffffffe000)&&region.size==0x1000,
		"a memory region accepts bounded 64-bit hexadecimal values");
	check(boot_item_parse_region("0xffffffffffffffff","1",&region)<0&&
		errno==EOVERFLOW&&region.size==0x1000,
		"an overflowing memory region leaves the previous value intact");
	check(boot_item_parse_region_end("1000","3000",&region)==0&&
		region.base==0x1000&&region.size==0x2000,
		"a memory region can be defined by its end address");
	check(boot_item_parse_region_end("3000","1000",&region)<0&&
		region.base==0x1000&&region.size==0x2000,
		"an end before the base leaves the previous region intact");
	check(boot_item_parse_region_end("1000","1000",&region)<0&&
		region.base==0x1000&&region.size==0x2000,
		"an empty region leaves the previous region intact");
	check(boot_item_parse_region_end("1000","10000000000000000",&region)<0&&
		errno==EOVERFLOW&&region.size==0x2000,
		"an overflowing end address leaves the previous region intact");
	check(boot_item_parse_option("fF01",&option)==0&&option==0xff01&&
		boot_item_parse_option("+123",&option)<0&&option==0xff01,
		"a firmware option requires exactly four hexadecimal digits");
}

static void test_folder_wire(void){
	bootmenu_list source={0},received={0};
	bootmenu_entry*entry;
	ipcbus_writer writer;
	uint64_t generation=0;
	bool ok;
	entry=bootmenu_list_add(&source);
	if(!entry){check(false,"allocate folder entry");return;}
	strcpy(entry->id,"item:folder");entry->action=BOOTMENU_ACTION_FOLDER;
	entry=bootmenu_list_add(&source);
	if(!entry){bootmenu_list_clear(&source);check(false,"allocate child entry");return;}
	strcpy(entry->id,"item:child");strcpy(entry->parent,"item:folder");
	entry->action=BOOTMENU_ACTION_EFI;
	ipcbus_writer_init(&writer,NULL,0);
	bootmenu_wire_write(&writer,17,&source);
	ok=!writer.error&&bootmenu_wire_read(ipcbus_view_root(writer.buf,writer.len,NULL),&generation,&received)==0;
	check(ok&&generation==17&&received.count==2&&
		received.entries[0].action==BOOTMENU_ACTION_FOLDER&&
		received.entries[1].action==BOOTMENU_ACTION_EFI&&
		!strcmp(received.entries[1].parent,"item:folder"),
		"folder hierarchy and actions survive the menu protocol");
	ipcbus_writer_fini(&writer);
	bootmenu_list_clear(&source);bootmenu_list_clear(&received);
}

int main(void){
	test_guid();
	test_version_compare();
	test_boot_counter();
	test_vdisk_names();
	test_bls_ids_include_volume();
	test_wish();
	test_view_policy();
	test_view_policy_duplicate_order();
	test_view_policy_old_names();
	test_tell_apart();
	test_tell_apart_shown();
	test_wire_policy();
	test_wire_bounds();
	test_wire_rejects_truncation();
	test_vhdmap_image_limits();
	test_wire_rejects_oversize_image();
	test_wire_rejects_duplicate_ids();
	test_wire_preserves_missing_boot_number();
	test_view_selection();
	test_fallback_once();
	test_fallback_single_usable();
	test_countdown_starts_after_entries();
	test_card_input_focus();
	test_fallback_policy();
	test_policy_merge_keeps_explicit_next();
	test_bls_conf();
	test_os_release();
	test_pe_section();
	test_sort();
	test_words();
	test_boot_item();
	test_boot_item_codec();
	test_boot_item_form();
	test_folder_wire();
	check(bootmenu_ui_selftest()==0,
		"bootmenu UI receives delayed entries and preserves fallback timeout");
	if(failures){
		printf("bootmenu selftest: %u failure(s)\n",failures);
		return 1;
	}
	printf("bootmenu selftest: all checks passed\n");
	return 0;
}

static void test_card_input_focus(void){
	bootmenu_list list={0};
	lv_group_t*group;
	lv_display_t*display;
	static lv_color32_t pixels[64*64];
	lv_obj_t*cards[3];
	int init_result;
	size_t selected=0,next;
	init_result=aux_lv_init();
	check(init_result==0,"LVGL initializes for card input tests");
	if(init_result<0){
		bootmenu_list_clear(&list);
		return;
	}
	display=lv_display_create(64,64);
	check(display!=NULL,"LVGL creates a software display for card tests");
	if(display){
		lv_display_set_buffers(display,pixels,NULL,sizeof(pixels),
			LV_DISPLAY_RENDER_MODE_DIRECT);
		lv_display_set_flush_cb(display,test_flush_ready);
	}
	group=lv_group_create();
	for(size_t at=0;at<3;at++){
		bootmenu_entry*entry=bootmenu_list_add(&list);
		snprintf(entry->id,sizeof(entry->id),"item%zu",at);
		cards[at]=lv_obj_create(NULL);
		lv_group_add_obj(group,cards[at]);
	}
	lv_group_focus_obj(cards[0]);
	check(bootmenu_view_key(bootmenu_view_focus_key(LV_KEY_NEXT),selected,3,&next)&&next==1,
		"volume down maps to the boot card's next selection");
	selected=next;
	check(bootmenu_view_sync_focus(selected,cards,group,3)&&lv_group_get_focused(group)==cards[1],
		"remote selection and LVGL card focus stay synchronized");
	check(bootmenu_view_key(bootmenu_view_focus_key(LV_KEY_PREV),selected,3,&next)&&next==0,
		"volume up maps to the boot card's previous selection");
	selected=next;
	check(bootmenu_view_sync_focus(selected,cards,group,3)&&lv_group_get_focused(group)==cards[0],
		"keyboard, remote and touch selection share one state");
	for(size_t at=0;at<3;at++)lv_obj_delete(cards[at]);
	lv_group_delete(group);
	if(display)lv_display_delete(display);
	bootmenu_list_clear(&list);
}
