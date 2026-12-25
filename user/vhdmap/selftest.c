/* SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Behavioral selftest for VHDX v1.00 parser: verifies a valid sparse/present
 * image and confirms all 12 malicious on-disk graph mutations are rejected.
 */

#include"follow.h"
#include"vhdx.h"
#include<errno.h>
#include<fcntl.h>
#include<stdbool.h>
#include<stdint.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>

static uint32_t st_crc32c(const uint8_t*buf,size_t len){
	uint32_t crc=0xffffffffU;
	for(size_t i=0;i<len;i++){
		crc^=buf[i];
		for(unsigned b=0;b<8U;b++)crc=(crc>>1)^(0x82f63b78U&(0U-(crc&1U)));
	}
	return ~crc;
}

static void w16(uint8_t*p,uint16_t v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static void w32(uint8_t*p,uint32_t v){
	for(unsigned i=0;i<4U;i++)p[i]=(uint8_t)(v>>(i*8U));
}
static void w64(uint8_t*p,uint64_t v){w32(p,(uint32_t)v);w32(p+4,(uint32_t)(v>>32));}

static const uint8_t g_bat[16]={
	0x66,0x77,0xc2,0x2d,0x23,0xf6,0x00,0x42,0x9d,0x64,0x11,0x5e,0x9b,0xfd,0x4a,0x08,
};
static const uint8_t g_meta[16]={
	0x06,0xa2,0x7c,0x8b,0x90,0x47,0x9a,0x4b,0xb8,0xfe,0x57,0x5f,0x05,0x0f,0x88,0x6e,
};
static const uint8_t g_params[16]={
	0x37,0x67,0xa1,0xca,0x36,0xfa,0x43,0x4d,0xb3,0xb6,0x33,0xf0,0xaa,0x44,0xe7,0x6b,
};
static const uint8_t g_size[16]={
	0x24,0x42,0xa5,0x2f,0x1b,0xcd,0x76,0x48,0xb2,0x11,0x5d,0xbe,0xd8,0x3b,0xf4,0xb8,
};
static const uint8_t g_sector[16]={
	0x1d,0xbf,0x41,0x81,0x6f,0xa9,0x09,0x47,0xba,0x47,0xf2,0x33,0xa8,0xfa,0xab,0x5f,
};
static const uint8_t g_parent_loc[16]={
	0x2d,0x5f,0xd3,0xa8,0x0b,0xb3,0x4d,0x45,0xab,0xf7,0xd3,0xd8,0x48,0x34,0xab,0x0c,
};

#define TEST_IMG_SIZE (5ULL<<20)
#define OFF_META (1ULL<<20)
#define OFF_BAT  (2ULL<<20)
#define OFF_BLK0 (3ULL<<20)
#define OFF_BLK2 (4ULL<<20)

static void sign_headers(uint8_t*img){
	for(unsigned k=0;k<2U;k++){
		uint8_t*h=img+(k?0x20000ULL:0x10000ULL);
		w32(h+4,0);
		w32(h+4,st_crc32c(h,4096U));
	}
}

static void sign_regions(uint8_t*img){
	for(unsigned k=0;k<2U;k++){
		uint8_t*r=img+(k?0x40000ULL:0x30000ULL);
		w32(r+4,0);
		w32(r+4,st_crc32c(r,65536U));
	}
}

static void build_valid_vhdx(uint8_t*img){
	memset(img,0,(size_t)TEST_IMG_SIZE);
	memcpy(img,"vhdxfile",8);

	for(unsigned k=0;k<2U;k++){
		uint8_t*h=img+(k?0x20000ULL:0x10000ULL);
		memcpy(h,"head",4);
		w64(h+8,k+1ULL);
		for(unsigned j=0;j<16U;j++){h[16+j]=(uint8_t)(0x10+j);h[32+j]=(uint8_t)(0x40+j);}
		w16(h+64,0U);
		w16(h+66,1U);
		w32(h+68,1U<<20);
		w64(h+72,1ULL<<20);
	}
	sign_headers(img);

	for(unsigned k=0;k<2U;k++){
		uint8_t*r=img+(k?0x40000ULL:0x30000ULL);
		memcpy(r,"regi",4);
		w32(r+8,2U);
		uint8_t*e0=r+16;
		memcpy(e0,g_meta,16);w64(e0+16,OFF_META);w32(e0+24,1U<<20);w32(e0+28,1U);
		uint8_t*e1=r+48;
		memcpy(e1,g_bat,16);w64(e1+16,OFF_BAT);w32(e1+24,1U<<20);w32(e1+28,1U);
	}
	sign_regions(img);

	uint8_t*m=img+OFF_META;
	memcpy(m,"metadata",8);
	w16(m+10,3U);
	uint8_t*m0=m+32;
	memcpy(m0,g_params,16);w32(m0+16,65536U);w32(m0+20,8U);w32(m0+24,4U);
	w32(m+65536U,1U<<20);w32(m+65540U,0U);

	uint8_t*m1=m+64;
	memcpy(m1,g_size,16);w32(m1+16,65552U);w32(m1+20,8U);w32(m1+24,4U);
	w64(m+65552U,4ULL<<20);

	uint8_t*m2=m+96;
	memcpy(m2,g_sector,16);w32(m2+16,65568U);w32(m2+20,4U);w32(m2+24,4U);
	w32(m+65568U,512U);

	uint8_t*bat=img+OFF_BAT;
	w64(bat+0*8,OFF_BLK0|6ULL);
	w64(bat+1*8,0ULL);
	w64(bat+2*8,OFF_BLK2|6ULL);
	w64(bat+3*8,0ULL);

	memcpy(img+OFF_BLK0,"VHDX-VALID-BLK0-MARKER",22);
	memcpy(img+OFF_BLK2,"VHDX-VALID-BLK2-MARKER",22);
}

static int write_img(int fd,const uint8_t*img,size_t len){
	if(lseek(fd,0,SEEK_SET)<0)return errno;
	size_t off=0;
	while(off<len){
		ssize_t n=write(fd,img+off,len-off);
		if(n<0){if(errno==EINTR)continue;return errno;}
		off+=(size_t)n;
	}
	return 0;
}

static int test_open_img(int fd,const uint8_t*img,vhdx_info*info){
	int r=write_img(fd,img,(size_t)TEST_IMG_SIZE);
	if(r)return r;
	return vhdx_open(fd,TEST_IMG_SIZE,info);
}

static int count_blocks_cb(void*ctx,uint64_t voff,uint64_t foff,uint64_t len,bool present){
	(void)voff;(void)foff;(void)len;
	unsigned*c=ctx;
	c[present?1:0]++;
	return 0;
}

int vhdx_selftest(void){
	unsigned passed=0,failed=0;
	#define scheck(c,w) do{if(c)passed++;else{failed++;fprintf(stderr,"FAIL vhdx: %s\n",w);}}while(0)

	uint8_t*img=malloc((size_t)TEST_IMG_SIZE);
	if(!img){fprintf(stderr,"FAIL vhdx: OOM\n");return 1;}
	char path[]="/tmp/vhdmap-selftest.vhdx";
	int fd=open(path,O_RDWR|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
	if(fd<0){
		snprintf(path,sizeof(path),"vhdmap-selftest.vhdx");
		fd=open(path,O_RDWR|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
	}
	if(fd<0){perror("vhdmap selftest tmp");free(img);return 1;}

	vhdx_info info;
	build_valid_vhdx(img);
	int r=test_open_img(fd,img,&info);
	scheck(!r&&info.disk_size==(4ULL<<20)&&info.block_size==(1U<<20)&&info.num_blocks==4,
		"valid VHDX v1.00 opens with expected geometry");
	unsigned counts[2]={0,0};
	if(!r){
		scheck(!vhdx_for_each_block(fd,&info,count_blocks_cb,counts)&&counts[1]==2&&counts[0]==2,
			"valid VHDX walks 2 present and 2 sparse blocks");
		char buf[32]={0};
		scheck(!vhdx_read(fd,&info,0,buf,22)&&!memcmp(buf,"VHDX-VALID-BLK0-MARKER",22),
			"valid VHDX reads block 0 payload");
		memset(buf,0xff,sizeof(buf));
		scheck(!vhdx_read(fd,&info,1ULL<<20,buf,16)&&!memcmp(buf,"\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0",16),
			"valid VHDX reads sparse block 1 as zero");
		scheck(!vhdx_read(fd,&info,2ULL<<20,buf,22)&&!memcmp(buf,"VHDX-VALID-BLK2-MARKER",22),
			"valid VHDX reads block 2 payload");
	}

	build_valid_vhdx(img);
	img[0x10004]^=0xff;img[0x20004]^=0xff;
	scheck(test_open_img(fd,img,&info)!=0,"reject corrupted header CRC");

	build_valid_vhdx(img);
	img[0x10000+48]=0x11;img[0x20000+48]=0x11;
	sign_headers(img);
	scheck(test_open_img(fd,img,&info)==ENOTSUP&&info.has_log,"a LogGuid at offset 48 is for the kernel");

	build_valid_vhdx(img);
	img[0x10000+56]=0x01;img[0x20000+56]=0x01;
	sign_headers(img);
	scheck(test_open_img(fd,img,&info)==ENOTSUP&&info.has_log,"and so is one with byte 56 alone set");

	build_valid_vhdx(img);
	w16(img+0x10000+66,2U);w16(img+0x20000+66,2U);
	sign_headers(img);
	scheck(test_open_img(fd,img,&info)!=0,"reject unsupported VHDX header Version at offset 66");

	build_valid_vhdx(img);
	w16(img+0x10000+64,1U);w16(img+0x20000+64,1U);
	sign_headers(img);
	scheck(test_open_img(fd,img,&info)!=0,"reject non-zero VHDX header LogVersion at offset 64");

	build_valid_vhdx(img);
	w16(img+OFF_META+10,4U);
	memcpy(img+OFF_META+128,g_parent_loc,16);
	w32(img+OFF_META+128+16,65600U);w32(img+OFF_META+128+20,16U);w32(img+OFF_META+128+24,0U);
	scheck(test_open_img(fd,img,&info)==ENOTSUP&&info.has_parent&&!info.has_log,
		"a parent locator tells that the disk differs from another");

	build_valid_vhdx(img);
	w32(img+OFF_META+65540U,2U);
	scheck(test_open_img(fd,img,&info)==ENOTSUP&&info.has_parent,"and so does the flag");

	build_valid_vhdx(img);
	img[0x30004]^=0xff;img[0x40004]^=0xff;
	scheck(test_open_img(fd,img,&info)!=0,"reject corrupted region table CRC");

	build_valid_vhdx(img);
	for(unsigned k=0;k<2U;k++){
		uint8_t*rt=img+(k?0x40000ULL:0x30000ULL);
		w64(rt+48+16,OFF_META);
	}
	sign_regions(img);
	scheck(test_open_img(fd,img,&info)!=0,"reject overlapping regions");

	build_valid_vhdx(img);
	for(unsigned k=0;k<2U;k++){
		uint8_t*rt=img+(k?0x40000ULL:0x30000ULL);
		w32(rt+8,3U);
		uint8_t*e2=rt+80;
		memcpy(e2,g_bat,16);w64(e2+16,OFF_BLK0);w32(e2+24,1U<<20);w32(e2+28,0U);
	}
	sign_regions(img);
	scheck(test_open_img(fd,img,&info)!=0,"reject duplicate region GUID");

	build_valid_vhdx(img);
	w32(img+OFF_META+32+16,128U);
	scheck(test_open_img(fd,img,&info)!=0,"reject metadata item overlapping table");

	build_valid_vhdx(img);
	w32(img+OFF_META+64+16,65540U);
	scheck(test_open_img(fd,img,&info)!=0,"reject overlapping metadata items");

	build_valid_vhdx(img);
	w16(img+OFF_META+10,4U);
	memcpy(img+OFF_META+128,g_size,16);
	w32(img+OFF_META+128+16,65600U);w32(img+OFF_META+128+20,8U);w32(img+OFF_META+128+24,4U);
	w64(img+OFF_META+65600U,4ULL<<20);
	scheck(test_open_img(fd,img,&info)!=0,"reject duplicate required metadata item");

	build_valid_vhdx(img);
	w64(img+OFF_META+65552U,128ULL<<40);
	scheck(test_open_img(fd,img,&info)!=0,"reject disk_size exceeding 64 TiB");
	build_valid_vhdx(img);
	w32(img+OFF_META+65536U,(3U<<20));
	scheck(test_open_img(fd,img,&info)!=0,"reject non-power-of-2 block_size");

	build_valid_vhdx(img);
	w64(img+OFF_BAT+0*8,OFF_BLK0|6ULL|(1ULL<<5));
	scheck(test_open_img(fd,img,&info)!=0,"reject BAT entry with reserved bits set");

	build_valid_vhdx(img);
	w64(img+OFF_BAT+0*8,OFF_META|6ULL);
	scheck(test_open_img(fd,img,&info)!=0,"reject BAT payload aliasing metadata region");
	build_valid_vhdx(img);
	w64(img+OFF_BAT+0*8,TEST_IMG_SIZE|6ULL);
	scheck(test_open_img(fd,img,&info)!=0,"reject BAT payload beyond file_size");

	build_valid_vhdx(img);
	w64(img+OFF_BAT+2*8,OFF_BLK0|6ULL);
	scheck(test_open_img(fd,img,&info)!=0,"reject two BAT entries aliasing same payload block");

	/* The settings /storage/android-data holds. */
	const unsigned scan=FOLLOW_VHDX_SCAN;
	scheck(follow_value(scan,NULL)&&follow_value(FOLLOW_NEXT_OS_WRITE,NULL)&&!follow_value(FOLLOW_KEY_HANDOFF,NULL),
		"without settings the scan and the write are on, the keys off");
	ipcbus_value*values[]={ipcbus_value_bool(true),ipcbus_value_bool(false),ipcbus_value_int(1),ipcbus_value_string("true")};
	scheck(values[0]&&follow_value(FOLLOW_KEY_HANDOFF,values[0]),"true switches a setting on");
	scheck(values[1]&&!follow_value(scan,values[1]),"a false setting is off");
	scheck(values[2]&&!follow_value(scan,values[2])&&values[3]&&!follow_value(scan,values[3]),"a setting of another type is off");
	for(size_t i=0;i<sizeof(values)/sizeof(*values);i++)ipcbus_value_free(values[i]);

	close(fd);
	(void)unlink(path);
	free(img);
	#undef scheck
	printf("VHDX selftest done: %u passed, %u failed\n",passed,failed);
	return failed?1:0;
}
