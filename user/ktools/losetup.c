/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"ktools.h"
#include<limits.h>
#include<linux/loop.h>

static void usage(void){
	puts("Usage:\n"
		" losetup [-r] FILE      attach FILE and print the new device name\n"
		" losetup -d DEVICE      detach DEVICE\n\n"
		"Options:\n"
		" -r, --read-only        refuse writes to the device\n"
		" -P, --partscan         read the partition table of the new device\n"
		" -d, --detach DEVICE    detach DEVICE (loopN or /dev/loopN)\n"
		" -h, --help             display this help and exit");
}

static int loop_number(const char*name){
	const char*base=ktool_basename(name);
	unsigned long number=0;
	if(!base||strncmp(base,"loop",4)||!base[4])return -1;
	for(const char*p=base+4;*p;p++){
		if(*p<'0'||*p>'9'||number>UINT_MAX/10U)return -1;
		number=number*10U+(unsigned)(*p-'0');
	}
	return number>INT_MAX?-1:(int)number;
}

int losetup_main(int argc,char**argv){
	static const struct option options[]={
		{"read-only",no_argument,NULL,'r'},
		{"partscan",no_argument,NULL,'P'},
		{"detach",required_argument,NULL,'d'},
		{"help",no_argument,NULL,'h'},
		{NULL,0,NULL,0},
	};
	const char*detach=NULL;
	bool read_only=false,partscan=false;
	int option;
	while((option=getopt_long(argc,argv,"rPd:h",options,NULL))!=-1)switch(option){
		case 'r':read_only=true;break;
		case 'P':partscan=true;break;
		case 'd':detach=optarg;break;
		case 'h':usage();return 0;
		default:usage();return 2;
	}
	if(detach?optind!=argc:optind+1!=argc){
		usage();
		return 2;
	}
	if(detach){
		int number=loop_number(detach);
		char path[32];
		if(number<0||snprintf(path,sizeof(path),"/dev/loop%d",number)>=
			(int)sizeof(path)){
			ktool_error("%s: invalid loop device",detach);
			return 1;
		}
		int fd=open(path,O_RDONLY|O_CLOEXEC);
		if(fd<0){ktool_perror(path);return 1;}
		int result=ioctl(fd,LOOP_CLR_FD,0);
		close(fd);
		if(result<0){ktool_perror(path);return 1;}
		return 0;
	}
	const char*backing_path=argv[optind];
	int backing=open(backing_path,(read_only?O_RDONLY:O_RDWR)|O_CLOEXEC);
	if(backing<0){ktool_perror(backing_path);return 1;}
	int control=open("/dev/loop-control",O_RDWR|O_CLOEXEC);
	if(control<0){ktool_perror("/dev/loop-control");close(backing);return 1;}
	int number=ioctl(control,LOOP_CTL_GET_FREE,0);
	close(control);
	if(number<0){ktool_perror("/dev/loop-control");close(backing);return 1;}
	char loop_path[32];
	if(snprintf(loop_path,sizeof(loop_path),"/dev/loop%d",number)>=
		(int)sizeof(loop_path)){
		ktool_error("loop device name too long");
		close(backing);
		return 1;
	}
	int loopfd=open(loop_path,(read_only?O_RDONLY:O_RDWR)|O_CLOEXEC);
	if(loopfd<0){ktool_perror(loop_path);close(backing);return 1;}
	struct loop_config config={0};
	config.fd=(__u32)backing;
	config.info.lo_flags=(read_only?LO_FLAGS_READ_ONLY:0)|(partscan?LO_FLAGS_PARTSCAN:0);
	int result=ioctl(loopfd,LOOP_CONFIGURE,&config);
	close(loopfd);
	close(backing);
	if(result<0){ktool_perror(backing_path);return 1;}
	puts(loop_path);
	return 0;
}
