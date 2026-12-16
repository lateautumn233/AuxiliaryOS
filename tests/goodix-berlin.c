// SPDX-License-Identifier: GPL-2.0-or-later
#include<assert.h>
#include<stdio.h>
#include"../kernel/drivers/interaction/input/touchscreen/goodix-berlin-wire.h"

static void seal(uint8_t*p,size_t n){
	unsigned sum=0;
	for(size_t i=0;i<n-2;i++)sum+=p[i];
	p[n-2]=(uint8_t)sum;
	p[n-1]=(uint8_t)(sum>>8);
}

static void test_map(void){
	uint8_t info[200]={200};
	brl_map map={0};
	info[32]=5;
	info[43]=10;
	/* Misc follows three empty frequency tables. */
	uint8_t*m=info+67;
	m[0]=0x74;m[1]=1;m[2]=1;
	m[44]=8;m[45]=3;m[46]=1;
	m[48]=8;m[50]=8;
	seal(info,sizeof(info));
	assert(brl_parse_map(info,sizeof(info),&map));
	assert(map.command==0x10174&&map.event==0x10308);
	m[44]=0x75;m[45]=1;
	seal(info,sizeof(info));
	assert(!brl_parse_map(info,sizeof(info),&map));
	assert(map.event==0x10308);
	info[43]=11;
	seal(info,sizeof(info));
	assert(!brl_parse_map(info,sizeof(info),&map));
	for(unsigned n=2;n<121;n++){
		info[0]=n;
		info[43]=10;
		seal(info,n);
		assert(!brl_parse_map(info,n,&map));
	}
}

int main(void){
	test_map();
	uint8_t p[BRL_EVENT_SIZE]={0x80,0,10};
	brl_frame f={0};
	for(unsigned i=0;i<10;i++){
		uint8_t*q=p+8+i*8;
		q[0]=(9-i)<<4;
		q[2]=255;q[3]=4;q[4]=0xd3;q[5]=10;
	}
	seal(p,8);
	seal(p+8,sizeof(p)-8);
	for(size_t n=0;n<sizeof(p);n++)
		assert(brl_decode(p,n,1279,2771,&f)==BRL_INVALID);
	assert(brl_decode(p,sizeof(p),1279,2771,&f)==BRL_CONTACTS);
	assert(f.mask==1023&&f.finger[9].x==1279&&f.finger[0].y==2771);
	assert(brl_decode(p,sizeof(p),1278,2771,&f)==BRL_INVALID);
	p[8]=0;
	assert(brl_decode(p,sizeof(p),1279,2771,&f)==BRL_INVALID);
	seal(p+8,sizeof(p)-8);
	assert(brl_decode(p,sizeof(p),1279,2771,&f)==BRL_INVALID);
	assert(f.mask==1023);
	p[0]=0x40;p[2]=3;
	seal(p,8);
	assert(brl_decode(p,8,1279,2771,&f)==BRL_RESET);
	p[0]=0xc0;
	seal(p,8);
	assert(brl_decode(p,8,1279,2771,&f)==BRL_INVALID);
	p[0]=0x80;p[2]=0;
	seal(p,8);
	assert(brl_decode(p,8,1279,2771,&f)==BRL_CONTACTS&&!f.mask);
	p[0]=0;
	assert(brl_decode(p,8,1279,2771,&f)==BRL_IDLE);
	puts("GT9916 register map, frames, contacts and reset requests passed");
}
