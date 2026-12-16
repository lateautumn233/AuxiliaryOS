// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include<stdint.h>
#include<stdbool.h>
#include<stddef.h>

enum {
	BRL_MAX_TOUCH=10, BRL_HEADER_SIZE=8, BRL_TOUCH_SIZE=8,
	BRL_EVENT_SIZE=BRL_HEADER_SIZE+BRL_TOUCH_SIZE*BRL_MAX_TOUCH+2,
	BRL_IC_INFO_MAX_LEN=1024, BRL_CMD_LEN=16,
	BRL_BOOTOPTION_ADDR=0x10000, BRL_FW_VERSION_ADDR=0x10014, BRL_IC_INFO_ADDR=0x10070,
	/* Vendor commands: switch the raw-frame (host computing) stream and the coordinate report. */
	BRL_CMD_RAW_DATA=0x90, BRL_CMD_COORD=0x91, BRL_CMD_ACK_OK=0x80,
};

typedef struct {
	uint32_t command,event;
}brl_map;

typedef struct {
	unsigned mask;
	struct {uint16_t x,y,major;} finger[BRL_MAX_TOUCH];
}brl_frame;

typedef enum {BRL_IDLE,BRL_INVALID,BRL_OTHER,BRL_RESET,BRL_CONTACTS}brl_result;

static inline uint16_t brl_le16(const uint8_t*p){
	return (uint16_t)(p[0]|((uint16_t)p[1]<<8));
}

static inline uint32_t brl_le32(const uint8_t*p){
	return brl_le16(p)|((uint32_t)brl_le16(p+2)<<16);
}

static inline bool brl_checksum_valid(const uint8_t*p,size_t n){
	uint16_t sum=0;
	if(n<2)return false;
	for(size_t i=0;i<n-2;i++)sum+=p[i];
	return sum==brl_le16(p+n-2);
}

static inline bool brl_parse_map(const uint8_t*p,size_t n,brl_map*out){
	static const unsigned limits[]={5,10,10,10,8};
	/* Version, feature flags, channel counts, then five frequency arrays. */
	size_t pos=2+16+10+4;
	if(n<pos||n>BRL_IC_INFO_MAX_LEN||brl_le16(p)!=n||!brl_checksum_valid(p,n))return false;
	for(unsigned i=0;i<5;i++){
		if(pos>=n-2||p[pos]>limits[i])return false;
		pos+=1+2U*p[pos];
	}
	if(pos+52+2>n)return false;
	const uint8_t*m=p+pos;
	brl_map map={brl_le32(m),brl_le32(m+44)};
	if(brl_le16(m+48)!=BRL_HEADER_SIZE||brl_le16(m+50)!=BRL_TOUCH_SIZE)return false;
	/* Both fields become write destinations. Reject wrap, overlap and
	 * addresses outside the Berlin-D firmware data window. */
	if(map.command<BRL_IC_INFO_ADDR+n||map.command>0x20000-BRL_CMD_LEN||
	   map.event<BRL_IC_INFO_ADDR+n||map.event>0x20000-BRL_EVENT_SIZE||
	   (map.command<map.event+BRL_EVENT_SIZE&&map.event<map.command+BRL_CMD_LEN))return false;
	*out=map;
	return true;
}

static inline brl_result brl_decode(const uint8_t*p,size_t n,uint32_t xmax,uint32_t ymax,brl_frame*out){
	brl_frame frame={0};
	if(n<BRL_HEADER_SIZE)return BRL_INVALID;
	if(!p[0])return BRL_IDLE;
	if(!brl_checksum_valid(p,BRL_HEADER_SIZE))return BRL_INVALID;
	/* Byte 2 is a request code only in a request, never a finger count. */
	if(!(p[0]&0x80))return (p[0]&0x40)&&p[2]==3?BRL_RESET:BRL_OTHER;
	unsigned count=p[2]&15;
	if(count>BRL_MAX_TOUCH)return BRL_INVALID;
	p+=BRL_HEADER_SIZE;
	size_t size=count*BRL_TOUCH_SIZE+2;
	if(count&&(n-BRL_HEADER_SIZE<size||!brl_checksum_valid(p,size)))return BRL_INVALID;
	for(unsigned i=0;i<count;i++,p+=BRL_TOUCH_SIZE){
		unsigned id=p[0]>>4,type=p[0]&15;
		if(type==1||type==3)return BRL_OTHER;
		if(id>=BRL_MAX_TOUCH||(frame.mask&(1U<<id)))return BRL_INVALID;
		frame.mask|=1U<<id;
		frame.finger[id].x=brl_le16(p+2);
		frame.finger[id].y=brl_le16(p+4);
		frame.finger[id].major=brl_le16(p+6);
		if(frame.finger[id].x>xmax||frame.finger[id].y>ymax)return BRL_INVALID;
	}
	*out=frame;
	return BRL_CONTACTS;
}
