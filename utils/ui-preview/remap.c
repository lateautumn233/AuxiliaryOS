/* SPDX-License-Identifier: LGPL-3.0-or-later */

/*
 * The applications read what the image installs under /usr/share/auxiliaryos
 * (desktop entries, for one).  The preview stages those files under
 * PREVIEW_ROOT and, through the linker's --wrap, sends such paths there.
 * Nothing else on the host is touched.
 */

#include<fcntl.h>
#include<stdarg.h>
#include<stdio.h>
#include<string.h>
#include<sys/stat.h>
#include<unistd.h>

#ifndef PREVIEW_ROOT
#error PREVIEW_ROOT must name the staged image root
#endif

static const char*remap(const char*path,char*buffer,size_t size){
	static const char*const prefixes[]={"/usr/share/auxiliaryos","/usr/share/icons/auxiliaryos"};
	for(size_t index=0;path&&index<sizeof(prefixes)/sizeof(prefixes[0]);index++){
		size_t length=strlen(prefixes[index]);
		if(strncmp(path,prefixes[index],length)||(path[length]&&path[length]!='/'))continue;
		snprintf(buffer,size,"%s%s",PREVIEW_ROOT,path);
		return buffer;
	}
	return path;
}

extern int __real_open(const char*path,int flags,...);
extern int __real_openat(int dir,const char*path,int flags,...);
extern FILE*__real_fopen(const char*path,const char*mode);
extern int __real_stat(const char*path,struct stat*st);
extern int __real_access(const char*path,int mode);

int __wrap_open(const char*path,int flags,...){
	char buffer[4096];
	mode_t mode=0;
	if(flags&(O_CREAT|O_TMPFILE)){
		va_list list;
		va_start(list,flags);
		mode=(mode_t)va_arg(list,int);
		va_end(list);
	}
	return __real_open(remap(path,buffer,sizeof(buffer)),flags,mode);
}

int __wrap_openat(int dir,const char*path,int flags,...){
	char buffer[4096];
	mode_t mode=0;
	if(flags&(O_CREAT|O_TMPFILE)){
		va_list list;
		va_start(list,flags);
		mode=(mode_t)va_arg(list,int);
		va_end(list);
	}
	return __real_openat(dir,remap(path,buffer,sizeof(buffer)),flags,mode);
}

FILE*__wrap_fopen(const char*path,const char*mode){
	char buffer[4096];
	return __real_fopen(remap(path,buffer,sizeof(buffer)),mode);
}

int __wrap_stat(const char*path,struct stat*st){
	char buffer[4096];
	return __real_stat(remap(path,buffer,sizeof(buffer)),st);
}

int __wrap_access(const char*path,int mode){
	char buffer[4096];
	return __real_access(remap(path,buffer,sizeof(buffer)),mode);
}
