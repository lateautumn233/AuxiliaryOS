/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"preview.h"
#include<arpa/inet.h>
#include<errno.h>
#include<fcntl.h>
#include<netinet/in.h>
#include<poll.h>
#include<pthread.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<sys/socket.h>
#include<time.h>
#include<unistd.h>
#include<zlib.h>

/*
 * A deliberately small HTTP/1.0 server, one request per connection:
 *   GET /                 the page (read from disk each time)
 *   GET /info             JSON describing the running preview
 *   GET /frame?seq=N&s=S  the window's pixels as RGBA at 1/S (1 or 2) when newer than
 *                         N, else 204; only the changed X-Rect when N was the last sent
 *   GET /ev?t=..&x=..&y=..&c=..&v=..  one input event, answered 204
 */

#define SERVER_MAX_CLIENTS 8
#define SERVER_REQUEST_MAX 2048

static int listen_fd=-1;
static preview_server_ops server_ops;

/* PREVIEW_BIND_ALL set and not "0": listen on every interface, not just loopback. */
bool preview_server_bind_all(void){
	const char*value=getenv("PREVIEW_BIND_ALL");
	return value&&value[0]&&strcmp(value,"0");
}
#define bind_all preview_server_bind_all

int preview_server_start(const preview_server_ops*ops,int port){
	struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons((uint16_t)port)};
	int one=1;
	server_ops=*ops;
	address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
	if(bind_all())address.sin_addr.s_addr=htonl(INADDR_ANY);
	if((listen_fd=socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0))<0)return -1;
	(void)setsockopt(listen_fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
	if(bind(listen_fd,(struct sockaddr*)&address,sizeof(address))<0||listen(listen_fd,16)<0){
		int saved=errno;
		close(listen_fd);
		listen_fd=-1;
		errno=saved;
		return -1;
	}
	return 0;
}

static void send_all(int fd,const void*data,size_t length){
	const char*bytes=data;
	while(length){
		ssize_t n=send(fd,bytes,length,MSG_NOSIGNAL);
		if(n<0){
			struct pollfd wait={.fd=fd,.events=POLLOUT};
			if(errno==EINTR)continue;
			if(errno!=EAGAIN||poll(&wait,1,200)<=0)return;
			continue;
		}
		bytes+=n,length-=(size_t)n;
	}
}

static void reply(int fd,const char*status,const char*type,const char*extra,const void*body,size_t length){
	char head[512];
	int n=snprintf(head,sizeof(head),
		"HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
		"Cache-Control: no-store\r\nConnection: close\r\n%s\r\n",
		status,type,length,extra?extra:"");
	send_all(fd,head,(size_t)n);
	if(length)send_all(fd,body,length);
}

static const char*query_value(const char*query,const char*key,char*out,size_t size){
	size_t length=strlen(key);
	while(query&&*query){
		if(!strncmp(query,key,length)&&query[length]=='='){
			const char*value=query+length+1;
			size_t count=strcspn(value,"&");
			if(count>=size)count=size-1;
			memcpy(out,value,count);
			out[count]=0;
			return out;
		}
		query=strchr(query,'&');
		if(query)query++;
	}
	return NULL;
}

static long query_long(const char*query,const char*key,long fallback){
	char buffer[32];
	return query_value(query,key,buffer,sizeof(buffer))?strtol(buffer,NULL,10):fallback;
}

static void serve_page(int fd){
	const char*directory=getenv("PREVIEW_WEB_DIR");
	char path[512];
	FILE*file;
	char*body;
	long size;
#ifdef PREVIEW_WEB_DEFAULT
	if(!directory)directory=PREVIEW_WEB_DEFAULT;
#endif
	snprintf(path,sizeof(path),"%s/index.html",directory?directory:".");
	if(!(file=fopen(path,"rb"))){
		static const char message[]="index.html not found; set PREVIEW_WEB_DIR\n";
		reply(fd,"404 Not Found","text/plain",NULL,message,sizeof(message)-1);
		return;
	}
	fseek(file,0,SEEK_END);
	size=ftell(file);
	fseek(file,0,SEEK_SET);
	body=malloc((size_t)size+1);
	if(body&&fread(body,1,(size_t)size,file)==(size_t)size)
		reply(fd,"200 OK","text/html; charset=utf-8",NULL,body,(size_t)size);
	else reply(fd,"500 Internal Server Error","text/plain",NULL,"read failed\n",12);
	free(body);
	fclose(file);
}

static void serve_info(int fd){
	char body[512];
	int n=snprintf(body,sizeof(body),
		"{\"boot\":\"%ld\",\"app\":\"%s\",\"width\":%u,\"height\":%u,\"dpi\":%u,\"title\":\"%s\"}",
		server_ops.boot_id,server_ops.app,server_ops.output_width,server_ops.output_height,
		server_ops.dpi,server_ops.title?server_ops.title():"");
	reply(fd,"200 OK","application/json",NULL,body,(size_t)n);
}

/*
 * The last image sent, at the scale it was sent, so a viewer that already has
 * it gets only the rectangle that changed. One viewer is the usual case; a
 * second one (or a reload) just gets whole frames until it catches up.
 */
static uint8_t*sent_image;
static uint32_t sent_width,sent_height,sent_scale;
static long sent_sequence=-1;

/* The output as RGBA at 1/scale, averaging each scale×scale block. */
static void frame_rgba(const preview_frame*frame,uint32_t scale,uint8_t*rgba,uint32_t width,uint32_t height){
	for(uint32_t y=0;y<height;y++){
		uint8_t*target=rgba+(size_t)y*width*4U;
		if(scale==1){
			const uint8_t*source=frame->pixels+(size_t)y*frame->stride;
			/* ARGB8888 little-endian is B,G,R,A in memory. */
			for(uint32_t x=0;x<width;x++,source+=4,target+=4)
				target[0]=source[2],target[1]=source[1],target[2]=source[0],target[3]=255;
			continue;
		}
		{
			const uint8_t*row0=frame->pixels+(size_t)y*2U*frame->stride;
			const uint8_t*row1=row0+frame->stride;
			for(uint32_t x=0;x<width;x++,row0+=8,row1+=8,target+=4){
				target[0]=(uint8_t)((row0[2]+row0[6]+row1[2]+row1[6]+2U)>>2);
				target[1]=(uint8_t)((row0[1]+row0[5]+row1[1]+row1[5]+2U)>>2);
				target[2]=(uint8_t)((row0[0]+row0[4]+row1[0]+row1[4]+2U)>>2);
				target[3]=255;
			}
		}
	}
}

/*
 * gzip of data, deflated in GZIP_PARTS pieces on threads and joined as pigz
 * does: each piece starts afresh and ends byte aligned (a sync flush), the last
 * one finishes the stream, and the CRCs are combined. Level 1: UI frames, flat
 * colour mostly, shrink 15-45 times at it, in a few ms.
 */
#define GZIP_PARTS 4
typedef struct gzip_part{
	const uint8_t*in;
	size_t in_size,out_size;
	uint8_t*out;
	uLong crc;
	bool last,ok;
}gzip_part;

static void*gzip_part_run(void*opaque){
	gzip_part*part=opaque;
	z_stream stream={0};
	part->crc=crc32(0L,part->in,(uInt)part->in_size);
	if(deflateInit2(&stream,1,Z_DEFLATED,-15,8,Z_DEFAULT_STRATEGY)!=Z_OK)return NULL;
	part->out_size=deflateBound(&stream,part->in_size)+16;
	if((part->out=malloc(part->out_size))){
		stream.next_in=(Bytef*)part->in,stream.avail_in=(uInt)part->in_size;
		stream.next_out=part->out,stream.avail_out=(uInt)part->out_size;
		part->ok=deflate(&stream,part->last?Z_FINISH:Z_SYNC_FLUSH)==(part->last?Z_STREAM_END:Z_OK);
		part->out_size-=stream.avail_out;
	}
	deflateEnd(&stream);
	return NULL;
}

static uint8_t*gzip_parallel(const uint8_t*data,size_t size,size_t*length){
	static const uint8_t header[10]={0x1f,0x8b,8,0,0,0,0,0,0,0xff};
	gzip_part parts[GZIP_PARTS]={0};
	pthread_t threads[GZIP_PARTS];
	bool started[GZIP_PARTS]={false},ok=true;
	size_t step=(size+GZIP_PARTS-1)/GZIP_PARTS,total=sizeof(header)+8;
	uLong crc=crc32(0L,Z_NULL,0);
	uint8_t*out=NULL,*at;
	for(size_t index=0;index<GZIP_PARTS;index++){
		size_t from=index*step<size?index*step:size,to=from+step<size?from+step:size;
		parts[index]=(gzip_part){.in=data+from,.in_size=to-from,.last=index+1==GZIP_PARTS};
		if(index+1<GZIP_PARTS&&pthread_create(&threads[index],NULL,gzip_part_run,&parts[index])==0)
			started[index]=true;
		else gzip_part_run(&parts[index]);
	}
	for(size_t index=0;index<GZIP_PARTS;index++){
		if(started[index])pthread_join(threads[index],NULL);
		ok=ok&&parts[index].ok;
		total+=parts[index].out_size;
		crc=crc32_combine(crc,parts[index].crc,(z_off_t)parts[index].in_size);
	}
	if(ok&&(out=malloc(total))){
		memcpy(out,header,sizeof(header));
		at=out+sizeof(header);
		for(size_t index=0;index<GZIP_PARTS;index++){
			memcpy(at,parts[index].out,parts[index].out_size);
			at+=parts[index].out_size;
		}
		for(int shift=0;shift<32;shift+=8)*at++=(uint8_t)(crc>>shift);
		for(int shift=0;shift<32;shift+=8)*at++=(uint8_t)((uint32_t)size>>shift);
		*length=total;
	}
	for(size_t index=0;index<GZIP_PARTS;index++)free(parts[index].out);
	return out;
}

static void serve_frame_now(int fd,long seen,uint32_t scale,bool gzip);

/* Frame requests with wait=1 that found nothing newer: answered later by the flush. */
#define SERVER_WAITING_MAX 4
#define SERVER_WAIT_MS 500
typedef struct server_waiting{
	int fd;
	long seen;
	uint32_t scale;
	bool gzip;
	struct timespec deadline;
}server_waiting;
static server_waiting waiting[SERVER_WAITING_MAX];
static size_t waiting_count;

static bool timespec_passed(const struct timespec*when){
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC,&now);
	return now.tv_sec>when->tv_sec||(now.tv_sec==when->tv_sec&&now.tv_nsec>=when->tv_nsec);
}

/* Whether fd was kept to be answered by a later flush. */
static bool serve_frame(int fd,const char*query){
	preview_frame frame;
	long seen=query_long(query,"seq",-1);
	uint32_t scale=query_long(query,"s",1)==2?2U:1U;
	bool gzip=query_long(query,"z",0)!=0;
	bool newer=server_ops.frame(&frame)&&(long)frame.sequence>seen;
	if(!newer&&query_long(query,"wait",0)&&waiting_count<SERVER_WAITING_MAX){
		server_waiting*entry=&waiting[waiting_count++];
		*entry=(server_waiting){.fd=fd,.seen=seen,.scale=scale,.gzip=gzip};
		clock_gettime(CLOCK_MONOTONIC,&entry->deadline);
		entry->deadline.tv_nsec+=SERVER_WAIT_MS*1000000L;
		if(entry->deadline.tv_nsec>=1000000000L)entry->deadline.tv_sec++,entry->deadline.tv_nsec-=1000000000L;
		return true;
	}
	serve_frame_now(fd,seen,scale,gzip);
	return false;
}

void preview_server_flush(void){
	preview_frame frame;
	for(size_t index=0;index<waiting_count;){
		server_waiting*entry=&waiting[index];
		bool newer=server_ops.frame(&frame)&&(long)frame.sequence>entry->seen;
		if(!newer&&!timespec_passed(&entry->deadline)){index++;continue;}
		serve_frame_now(entry->fd,entry->seen,entry->scale,entry->gzip);
		close(entry->fd);
		*entry=waiting[--waiting_count];
	}
}

static void serve_frame_now(int fd,long seen,uint32_t scale,bool gzip){
	preview_frame frame;
	uint8_t*rgba,*body;
	char extra[384];
	uint32_t width,height;
	uint32_t top=0,bottom,left,right;
	size_t row_bytes,length;
	bool delta;
	if(!server_ops.frame(&frame)||(long)frame.sequence<=seen){
		reply(fd,"204 No Content","text/plain",NULL,NULL,0);
		return;
	}
	width=frame.width/scale,height=frame.height/scale;
	row_bytes=(size_t)width*4U;
	if(!(rgba=malloc(row_bytes*height))){reply(fd,"500 Internal Server Error","text/plain",NULL,NULL,0);return;}
	frame_rgba(&frame,scale,rgba,width,height);
	bottom=height,left=0,right=width;
	delta=sent_image&&seen>=0&&seen==sent_sequence&&sent_scale==scale&&
		sent_width==width&&sent_height==height;
	if(delta){
		/* The rows, then the columns, that differ from what the viewer shows. */
		while(top<height&&!memcmp(rgba+top*row_bytes,sent_image+top*row_bytes,row_bytes))top++;
		while(bottom>top&&!memcmp(rgba+(bottom-1)*row_bytes,sent_image+(bottom-1)*row_bytes,row_bytes))bottom--;
		if(top==bottom)left=right=0;
		else{
			bool same=true;
			for(left=0;left<width&&same;left++)
				for(uint32_t y=top;y<bottom&&same;y++)
					same=!memcmp(rgba+y*row_bytes+left*4U,sent_image+y*row_bytes+left*4U,4);
			left=left?left-1:0;
			same=true;
			for(right=width;right>left&&same;right--)
				for(uint32_t y=top;y<bottom&&same;y++)
					same=!memcmp(rgba+y*row_bytes+(right-1)*4U,sent_image+y*row_bytes+(right-1)*4U,4);
			right=right<width?right+1:width;
		}
	}
	length=(size_t)(right-left)*(bottom-top)*4U;
	if(!(body=malloc(length?length:1))){free(rgba);reply(fd,"500 Internal Server Error","text/plain",NULL,NULL,0);return;}
	for(uint32_t y=top;y<bottom;y++)
		memcpy(body+(size_t)(y-top)*(right-left)*4U,rgba+y*row_bytes+left*4U,(size_t)(right-left)*4U);
	snprintf(extra,sizeof(extra),
		"X-Seq: %llu\r\nX-Width: %u\r\nX-Height: %u\r\nX-Scale: %u\r\n"
		"X-Rect: %u,%u,%u,%u\r\nX-Raw-Length: %zu\r\n",
		(unsigned long long)frame.sequence,width,height,scale,
		left,top,right-left,bottom-top,length);
	{
		/* A page over a slow link (a forwarded port) asks for the frame gzipped; its browser inflates it. */
		size_t packed_length=0;
		uint8_t*packed=gzip&&length?gzip_parallel(body,length,&packed_length):NULL;
		if(packed){
			strncat(extra,"Content-Encoding: gzip\r\n",sizeof(extra)-strlen(extra)-1);
			reply(fd,"200 OK","application/octet-stream",extra,packed,packed_length);
			free(packed);
		}else reply(fd,"200 OK","application/octet-stream",extra,body,length);
	}
	free(body);
	free(sent_image);
	sent_image=rgba,sent_width=width,sent_height=height,sent_scale=scale;
	sent_sequence=(long)frame.sequence;
}

/* Whether fd was kept open, to be answered later. */
static bool handle_client(int fd){
	char request[SERVER_REQUEST_MAX];
	char*query,*end;
	ssize_t n=recv(fd,request,sizeof(request)-1,0);
	if(n<=0)return false;
	request[n]=0;
	if(strncmp(request,"GET ",4)){
		reply(fd,"405 Method Not Allowed","text/plain",NULL,NULL,0);
		return false;
	}
	end=strchr(request+4,' ');
	if(end)*end=0;
	query=strchr(request+4,'?');
	if(query)*query++=0;
	if(!strcmp(request+4,"/"))serve_page(fd);
	else if(!strcmp(request+4,"/info"))serve_info(fd);
	else if(!strcmp(request+4,"/frame"))return serve_frame(fd,query);
	else if(!strcmp(request+4,"/ev")){
		char type[8]={0};
		(void)query_value(query,"t",type,sizeof(type));
		server_ops.input(type,query_long(query,"x",0),query_long(query,"y",0),
			query_long(query,"c",0),query_long(query,"v",0));
		reply(fd,"204 No Content","text/plain",NULL,NULL,0);
	}else reply(fd,"404 Not Found","text/plain",NULL,NULL,0);
	return false;
}

int preview_server_fd(void){return listen_fd;}

void preview_server_poll(int timeout_ms){
	struct pollfd wait={.fd=listen_fd,.events=POLLIN};
	if(listen_fd<0)return;
	/* Serve everything that is waiting, then give the caller back its turn. */
	while(poll(&wait,1,timeout_ms)>0){
		int fd=accept4(listen_fd,NULL,NULL,SOCK_CLOEXEC);
		struct timeval limit={.tv_sec=1};
		if(fd<0)break;
		(void)setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&limit,sizeof(limit));
		if(!handle_client(fd))close(fd);
		timeout_ms=0;
	}
}
