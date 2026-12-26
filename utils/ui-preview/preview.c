/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"preview.h"
#include<gui/tests/window-fake.h>
#include<gui/wm-client.h>
#include<gui/shell-prefs.h>
#include<gui/desktop-entry.h>
#include<errno.h>
#include<fcntl.h>
#include<getopt.h>
#include<limits.h>
#include<linux/input-event-codes.h>
#include<poll.h>
#include<pthread.h>
#include<signal.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<sys/mman.h>
#include<sys/eventfd.h>
#include<sys/prctl.h>
#include<sys/socket.h>
#include<sys/un.h>
#include<time.h>
#include<unistd.h>

/*
 * Runs AuxiliaryOS applications on the host and stands in for the window
 * manager.
 *
 * The process the user starts is the host: it composites every visible window
 * onto one output-sized image, serves it to the browser and routes browser
 * input. Windows it makes itself get a window_fake each. When the shell
 * launches an app, execv is redirected to that app's preview binary, which
 * runs as a client: its windows are window_fakes too, and it hands their
 * memfd buffers and state to the host over a unix socket and takes its input
 * from there. gui_wm_client_* calls (task list, activate, minimize, ...) are
 * answered by the host from the same window table, as the real manager would.
 */

#ifndef PREVIEW_APP_NAME
#define PREVIEW_APP_NAME "app"
#endif

/*
 * Slots for windows (the host's own and every app's) and for app connections.
 * A phone shell keeps each app it opened running behind its home screen, so a
 * session soon has a few dozen of each.
 */
#define PREVIEW_WINDOWS 256U
#define PREVIEW_QUEUE 512U
#define PREVIEW_CLIENTS 64U
#define PREVIEW_BACKGROUND 0xff202124U
#define PREVIEW_REMOTE_BASE 100U

enum preview_message_type{
	MSG_HELLO=1,     /* client -> host: pid */
	MSG_WINDOW,      /* client -> host: window state, buffer fd when it changed */
	MSG_GONE,        /* client -> host: window destroyed */
	MSG_EVENT,       /* host -> client: one window event */
	MSG_CONFIGURE,   /* host -> client: place and size a window */
	MSG_CLOSE,       /* host -> client: close the app */
	MSG_WM,          /* client -> host: a manager request on its own window (flags: the request) */
};

enum preview_wm_request{
	WM_REQUEST_MINIMIZE=1,
	WM_REQUEST_ACTIVATE,
};

typedef struct preview_message{
	uint32_t type;
	uint32_t window;         /* the client's window slot */
	int32_t pid;
	uint32_t flags,opacity,width,height,stride;
	int64_t x,y;
	uint64_t presents,map_size,stamp;
	uint32_t buffer;         /* MSG_WINDOW: which of the window's two front buffers holds the frame */
	char title[WINDOW_TITLE_MAX];
	char application[WINDOW_APPLICATION_ID_MAX];
	struct window_event event;
}preview_message;

typedef struct preview_window{
	window_fake fake;
	int64_t z;
	uint64_t birth;
	bool used,minimized,placed;
	char application[WINDOW_APPLICATION_ID_MAX];
	/* Host side of a client's window: which client, and its slot there. */
	int client;
	uint32_t remote;
	/* Host side: the client's two front buffers as mapped here. */
	uint8_t*host_map[2];
	size_t host_map_size[2];
	/*
	 * Client side: what the host last heard, and two front buffers. The app draws
	 * its next frame into its own buffer while the host may still be compositing
	 * the last one, so each presented frame is copied whole into the front buffer
	 * the host is not showing, and only those are shared.
	 */
	uint64_t sent_stamp;
	int front_fd[2];
	uint8_t*front[2];
	size_t front_size;
	int front_last;
	bool front_sent[2];
}preview_window;

typedef struct preview_client{
	int fd;
	pid_t pid;
}preview_client;

typedef struct preview_event{
	preview_window*target;
	struct window_event event;
}preview_event;

static preview_window windows[PREVIEW_WINDOWS];
static preview_client clients[PREVIEW_CLIENTS];
static window_fake output;
static preview_event queue[PREVIEW_QUEUE];
static size_t queued;
static uint32_t output_width=1280,output_height=800,output_dpi=160,form_factor;
static shell_prefs_mode shell_mode=SHELL_PREFS_MODE_AUTO;
static uint32_t*composite;
static uint64_t composite_stamp=UINT64_MAX,composite_sequence,births;
static preview_window*hover,*pressed,*focus;
static int64_t z_top,z_bottom;
static uint64_t sequence;
static int listen_fd=-1;      /* host: where clients connect */
static int host_fd=-1;        /* client: connection to the host */
static char socket_name[108];
static gui_safe_area safe_area;
static bool have_safe_area;
static const char*cutouts_text,*corners_text;

static void preview_caps(window_fake*fake){
	fake->caps.features|=WINDOW_FEATURE_PHYSICAL_SIZE|WINDOW_FEATURE_RESTACK;
	fake->caps.dpi_x=fake->caps.dpi_y=output_dpi;
	fake->caps.width_mm=(uint32_t)((double)output_width*25.4/output_dpi+0.5);
	fake->caps.height_mm=(uint32_t)((double)output_height*25.4/output_dpi+0.5);
	fake->caps.form_factor=form_factor;
	/* The panel's cutouts and rounded corners, as the kernel reads them from its DT node. */
	if(have_safe_area){
		fake->caps.features|=WINDOW_FEATURE_SAFE_AREA;
		fake->caps.safe_area=safe_area;
	}
}

/* "X,Y,W,H[;X,Y,W,H...]" */
static int parse_cutouts(const char*text){
	const char*cursor=text;
	while(cursor&&*cursor){
		unsigned x,y,w,h;
		gui_cutout*cutout;
		if(safe_area.cutout_count>=GUI_SAFE_AREA_MAX_CUTOUTS||
			sscanf(cursor,"%u,%u,%u,%u",&x,&y,&w,&h)!=4||!w||!h)return -1;
		cutout=&safe_area.cutouts[safe_area.cutout_count++];
		cutout->x=x,cutout->y=y,cutout->width=w,cutout->height=h;
		cursor=strchr(cursor,';');
		if(cursor)cursor++;
	}
	have_safe_area=true;
	return 0;
}

/* "R" for all four corners, or "TL,TR,BR,BL". */
static int parse_corners(const char*text){
	unsigned r[4];
	int count=sscanf(text,"%u,%u,%u,%u",&r[0],&r[1],&r[2],&r[3]);
	if(count!=1&&count!=4)return -1;
	for(size_t index=0;index<GUI_SAFE_AREA_CORNER_COUNT;index++)
		safe_area.corner_radius[index]=r[count==1?0:index];
	have_safe_area=true;
	return 0;
}

/* What the panel does not show: outside its rounded corners and inside its cutouts. */
static void mask_panel(void){
	for(size_t index=0;index<safe_area.cutout_count;index++){
		const gui_cutout*cutout=&safe_area.cutouts[index];
		for(uint32_t y=cutout->y;y<cutout->y+cutout->height&&y<output_height;y++)
			for(uint32_t x=cutout->x;x<cutout->x+cutout->width&&x<output_width;x++)
				composite[(size_t)y*output_width+x]=0xff000000U;
	}
	for(size_t corner=0;corner<GUI_SAFE_AREA_CORNER_COUNT;corner++){
		uint32_t r=safe_area.corner_radius[corner];
		if(!r||r>output_width/2||r>output_height/2)continue;
		for(uint32_t dy=0;dy<r;dy++)
			for(uint32_t dx=0;dx<r;dx++){
				/* Distance from the corner's centre, through the pixel's middle. */
				double fx=(double)r-dx-0.5,fy=(double)r-dy-0.5,d=fx*fx+fy*fy;
				uint32_t x=corner==1||corner==2?output_width-1-dx:dx;
				uint32_t y=corner>=2?output_height-1-dy:dy;
				uint32_t*pixel=&composite[(size_t)y*output_width+x];
				if(d<=((double)r-1)*((double)r-1))continue;
				if(d>=(double)r*r){*pixel=0xff000000U;continue;}
				{
					/* One pixel of edge, shaded by how far in it is. */
					double keep=(double)r-__builtin_sqrt(d);
					uint32_t out=0xff000000U;
					if(keep<0)keep=0;
					for(int shift=0;shift<24;shift+=8)
						out|=(uint32_t)(((*pixel>>shift)&255U)*keep+0.5)<<shift;
					*pixel=out;
				}
			}
	}
}

static uint32_t wm_id(const preview_window*window){
	return (uint32_t)(window-windows)+1U;
}

static preview_window*by_wm_id(uint32_t id){
	if(!id||id>PREVIEW_WINDOWS||!windows[id-1].used)return NULL;
	return &windows[id-1];
}

static bool visible(const preview_window*window){
	const window_fake*fake=&window->fake;
	return window->used&&!window->minimized&&fake->created&&fake->presents&&fake->pixels&&
		(fake->info.flags&WINDOW_CREATE_VISIBLE)&&fake->info.width&&fake->info.height;
}

static bool is_shell_surface(const preview_window*window){
	return window->client<0;
}

/* ------------------------------------------------------------ messages */

static int send_message(int fd,const preview_message*message,int pass_fd){
	struct iovec io={.iov_base=(void*)message,.iov_len=sizeof(*message)};
	char control[CMSG_SPACE(sizeof(int))];
	struct msghdr header={.msg_iov=&io,.msg_iovlen=1};
	if(pass_fd>=0){
		struct cmsghdr*cmsg;
		memset(control,0,sizeof(control));
		header.msg_control=control,header.msg_controllen=sizeof(control);
		cmsg=CMSG_FIRSTHDR(&header);
		cmsg->cmsg_level=SOL_SOCKET,cmsg->cmsg_type=SCM_RIGHTS;
		cmsg->cmsg_len=CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cmsg),&pass_fd,sizeof(int));
	}
	return sendmsg(fd,&header,MSG_NOSIGNAL|MSG_DONTWAIT)==sizeof(*message)?0:-1;
}

/* 1 with a message, 0 with none waiting, -1 when the peer went away. */
static int receive_message(int fd,preview_message*message,int*passed_fd){
	struct iovec io={.iov_base=message,.iov_len=sizeof(*message)};
	char control[CMSG_SPACE(sizeof(int))];
	struct msghdr header={.msg_iov=&io,.msg_iovlen=1,.msg_control=control,.msg_controllen=sizeof(control)};
	ssize_t length=recvmsg(fd,&header,MSG_DONTWAIT|MSG_CMSG_CLOEXEC);
	*passed_fd=-1;
	if(length<0)return errno==EAGAIN||errno==EINTR?0:-1;
	if(length!=sizeof(*message))return -1;
	for(struct cmsghdr*cmsg=CMSG_FIRSTHDR(&header);cmsg;cmsg=CMSG_NXTHDR(&header,cmsg))
		if(cmsg->cmsg_level==SOL_SOCKET&&cmsg->cmsg_type==SCM_RIGHTS)
			memcpy(passed_fd,CMSG_DATA(cmsg),sizeof(int));
	return 1;
}

/* ------------------------------------------------------------ stacking */

static void set_focus(preview_window*window);
static void client_snapshot(preview_window*window);

/* Host: set when one of its own windows presents, so a wait on the bus ends and the pump flushes. */
static int present_wake=-1;

static int restack_hook(window_fake*fake,const char*method,ipcbus_view args,gui_window_answer*answer){
	preview_window*window=(preview_window*)fake;
	bool raise=true,take=false;
	(void)answer;
	/* PREVIEW_TRACE=1 names every call an app makes on its windows. */
	if(getenv("PREVIEW_TRACE"))fprintf(stderr,"preview: window %u %s\n",fake->info.id,method);
	if(present_wake>=0&&!strcmp(method,"Present"))(void)eventfd_write(present_wake,1);
	/* An app's frame is whole when it presents; the host gets a copy of it, not the buffer it draws next into. */
	if(host_fd>=0&&!strcmp(method,"Present"))client_snapshot(window);
	if(!strcmp(method,"Restack")){
		(void)window_fake_arg_bool(args,"raise",&raise);
		window->z=raise?++z_top:--z_bottom;
	}
	/* The shell asks to receive keys while its own screen is up (desktop-shell mobile mode). */
	if(!strcmp(method,"SetKeyboardFocusable")){
		if(window_fake_arg_bool(args,"take",&take)&&take)set_focus(window);
		return 0;
	}
	return WINDOW_FAKE_UNHANDLED;
}

/* Windows from top to bottom. */
static size_t stacking(preview_window**order){
	size_t count=0;
	for(size_t index=0;index<PREVIEW_WINDOWS;index++)
		if(visible(&windows[index]))order[count++]=&windows[index];
	for(size_t i=1;i<count;i++)
		for(size_t j=i;j>0&&order[j]->z>order[j-1]->z;j--){
			preview_window*swap=order[j];order[j]=order[j-1];order[j-1]=swap;
		}
	return count;
}

static preview_window*window_at(long x,long y){
	preview_window*order[PREVIEW_WINDOWS];
	size_t count=stacking(order);
	for(size_t index=0;index<count;index++){
		const gui_window_info*info=&order[index]->fake.info;
		if(info->flags&WINDOW_CREATE_NO_INPUT)continue;
		if(x>=info->x&&y>=info->y&&x<info->x+(int64_t)info->width&&y<info->y+(int64_t)info->height)
			return order[index];
	}
	return NULL;
}

/* --------------------------------------------------------------- input */

static void push(preview_window*target,const struct window_event*event){
	if(!target)return;
	if(target->client>=0){
		preview_message message={.type=MSG_EVENT,.window=target->remote,.event=*event};
		(void)send_message(clients[target->client].fd,&message,-1);
		return;
	}
	if(queued<PREVIEW_QUEUE)queue[queued++]=(preview_event){target,*event};
}

static struct window_event make_input(preview_window*target,uint32_t type,long x,long y){
	return (struct window_event){
		.version=WINDOW_ABI_VERSION,
		.type=type,
		.window_id=target->fake.info.id,
		.input={
			.timestamp_ms=(uint64_t)time(NULL)*1000U,
			.sequence=++sequence,
			.local_x=x-target->fake.info.x,.local_y=y-target->fake.info.y,
			.global_x=x,.global_y=y,
		},
	};
}

static void set_focus(preview_window*target){
	struct window_event event;
	if(target==focus)return;
	if(focus&&focus->used){
		event=(struct window_event){.version=WINDOW_ABI_VERSION,
			.type=WINDOW_EVENT_KEYBOARD_FOCUS_OUT,.window_id=focus->fake.info.id};
		push(focus,&event);
	}
	focus=target;
	if(focus){
		event=(struct window_event){.version=WINDOW_ABI_VERSION,
			.type=WINDOW_EVENT_KEYBOARD_FOCUS_IN,.window_id=focus->fake.info.id};
		push(focus,&event);
	}
}

static void move_pointer(preview_window*target,long x,long y){
	struct window_event event;
	if(target!=hover){
		if(hover&&hover->used){event=make_input(hover,WINDOW_EVENT_POINTER_LEAVE,x,y);push(hover,&event);}
		hover=target;
		if(hover){event=make_input(hover,WINDOW_EVENT_POINTER_ENTER,x,y);push(hover,&event);}
	}
	if(target){event=make_input(target,WINDOW_EVENT_POINTER_MOTION,x,y);push(target,&event);}
}

static preview_window*keyboard_target(void){
	preview_window*order[PREVIEW_WINDOWS];
	size_t count;
	if(focus&&visible(focus))return focus;
	count=stacking(order);
	for(size_t index=0;index<count;index++)
		if(!(order[index]->fake.info.flags&WINDOW_CREATE_NO_KEYBOARD_FOCUS)){
			set_focus(order[index]);
			return focus;
		}
	return count?order[0]:NULL;
}

static void send_key(preview_window*target,long code,bool down){
	struct window_event event;
	if(!target)return;
	event=make_input(target,WINDOW_EVENT_KEYBOARD_KEY,0,0);
	event.input.input_type=EV_KEY;
	event.input.input_code=(uint16_t)code;
	event.input.input_value=down;
	push(target,&event);
}

static void on_input(const char*type,long x,long y,long code,long value){
	preview_window*target;
	struct window_event event;
	switch(type[0]){
	case 'm':
		move_pointer(pressed&&pressed->used?pressed:window_at(x,y),x,y);
		return;
	case 'd':
		if(!(target=window_at(x,y)))return;
		move_pointer(target,x,y);
		if(!(target->fake.info.flags&WINDOW_CREATE_NO_KEYBOARD_FOCUS))set_focus(target);
		pressed=target;
		event=make_input(target,WINDOW_EVENT_POINTER_BUTTON,x,y);
		event.input.input_type=EV_KEY,event.input.input_code=BTN_LEFT,event.input.input_value=1;
		push(target,&event);
		return;
	case 'u':
		if(!(target=pressed)||!target->used){pressed=NULL;return;}
		pressed=NULL;
		event=make_input(target,WINDOW_EVENT_POINTER_BUTTON,x,y);
		event.input.input_type=EV_KEY,event.input.input_code=BTN_LEFT,event.input.input_value=0;
		push(target,&event);
		move_pointer(window_at(x,y),x,y);
		return;
	case 'w':
		if(!(target=window_at(x,y)))return;
		event=make_input(target,WINDOW_EVENT_POINTER_AXIS,x,y);
		event.input.input_type=EV_REL,event.input.input_code=REL_WHEEL,event.input.input_value=(int32_t)value;
		push(target,&event);
		return;
	case 'k':case 'K':
		send_key(keyboard_target(),code,type[0]=='k');
		return;
	}
}

/* ---------------------------------------------------------- placement */

static bool mobile_layout(void){
	shell_prefs_form_factor kind;
	switch(form_factor){
	case WINDOW_FORM_FACTOR_DESKTOP:kind=SHELL_FORM_FACTOR_DESKTOP;break;
	case WINDOW_FORM_FACTOR_HANDHELD:kind=SHELL_FORM_FACTOR_HANDHELD;break;
	case WINDOW_FORM_FACTOR_TABLET:kind=SHELL_FORM_FACTOR_TABLET;break;
	default:
		kind=shell_prefs_form_factor_from_output(output_width,output_height,
			output.caps.width_mm,output.caps.height_mm);
	}
	return shell_prefs_output_is_mobile(kind,output_width,output_height,
		output.caps.width_mm,output.caps.height_mm,shell_mode);
}

/*
 * As user/window-manager/manager.c lays out a phone: an app window fills the
 * width, between the status bar and the navigation bar. On a desktop a window
 * is kept inside the work area the shell published (below the panel, above
 * the dock), as the manager's reflow does.
 */
static uint32_t workarea_top,workarea_bottom;
static void client_configure(preview_window*window,const preview_message*message);

/* A client's window is told over its socket; one of the host's own is configured in place. */
static void configure_window(preview_window*window,const preview_message*message){
	if(window->client>=0)(void)send_message(clients[window->client].fd,message,-1);
	else client_configure(window,message);
}

static void place_client_window(preview_window*window){
	preview_message message={.type=MSG_CONFIGURE,.window=window->remote};
	const gui_window_info*info=&window->fake.info;
	uint32_t status,nav,space;
	int64_t y=info->y;
	uint32_t height=info->height;
	window->placed=true;
	if(mobile_layout()){
		/*
		 * Nobody publishes a safe area to the manager, so it takes the bars from
		 * its saved preferences (manager.c wm_recompute_layout); here those hold
		 * the --cutout given to the preview.
		 */
		shell_prefs prefs;
		shell_prefs_init(&prefs);
		prefs.dpi=output_dpi;
		if(safe_area.cutout_count){
			prefs.cutout_x=(int32_t)safe_area.cutouts[0].x,prefs.cutout_y=(int32_t)safe_area.cutouts[0].y;
			prefs.cutout_w=safe_area.cutouts[0].width,prefs.cutout_h=safe_area.cutouts[0].height;
		}
		shell_prefs_safe_area(&prefs,output_width,output_height,0,&status,&nav);
		if(output_height<=status+nav)return;
		message.x=0,message.y=status;
		message.width=output_width,message.height=output_height-status-nav;
		configure_window(window,&message);
		return;
	}
	if(output_height<=workarea_top+workarea_bottom)return;
	space=output_height-workarea_top-workarea_bottom;
	if(height>space)height=space;
	if(y+(int64_t)height>(int64_t)(output_height-workarea_bottom))y=(int64_t)(output_height-workarea_bottom)-height;
	if(y<(int64_t)workarea_top)y=workarea_top;
	if(y==info->y&&height==info->height)return;
	message.x=info->x,message.y=y,message.width=info->width,message.height=height;
	configure_window(window,&message);
}

static void activate(preview_window*window){
	window->minimized=false;
	window->z=++z_top;
	set_focus(window);
}

/* ----------------------------------------------------------- the host */

static void drop_window(preview_window*window){
	if(window==hover)hover=NULL;
	if(window==pressed)pressed=NULL;
	if(window==focus)focus=NULL;
	if(window->client>=0){
		/* A client's window: its pixels are the mapped front buffers. */
		for(int index=0;index<2;index++)
			if(window->host_map[index])(void)munmap(window->host_map[index],window->host_map_size[index]);
	}else if(window->fake.pixels)(void)munmap(window->fake.pixels,window->fake.pixels_size);
	memset(window,0,sizeof(*window));
	window->client=-1;
}

static preview_window*client_window(int client,uint32_t remote,bool create){
	preview_window*free_slot=NULL;
	for(size_t index=0;index<PREVIEW_WINDOWS;index++){
		preview_window*window=&windows[index];
		if(window->used&&window->client==client&&window->remote==remote)return window;
		if(!window->used&&!free_slot)free_slot=window;
	}
	if(!create||!free_slot){
		if(create)fprintf(stderr,"preview: all %u window slots in use, dropping a window\n",PREVIEW_WINDOWS);
		return NULL;
	}
	memset(free_slot,0,sizeof(*free_slot));
	free_slot->used=true;
	free_slot->client=client;
	free_slot->remote=remote;
	free_slot->birth=++births;
	free_slot->z=++z_top;
	free_slot->fake.buffer_fd=-1;
	return free_slot;
}

static void client_gone(int client){
	for(size_t index=0;index<PREVIEW_WINDOWS;index++)
		if(windows[index].used&&windows[index].client==client)drop_window(&windows[index]);
	close(clients[client].fd);
	clients[client]=(preview_client){.fd=-1};
}

static void client_message(int client,const preview_message*message,int fd){
	preview_window*window;
	switch(message->type){
	case MSG_HELLO:
		clients[client].pid=message->pid;
		break;
	case MSG_WINDOW:
		if(!(window=client_window(client,message->window,true))){if(fd>=0)close(fd);return;}
		if(message->buffer>1){if(fd>=0)close(fd);return;}
		if(fd>=0){
			uint32_t buffer=message->buffer;
			void*pixels=mmap(NULL,(size_t)message->map_size,PROT_READ,MAP_SHARED,fd,0);
			close(fd);
			if(pixels==MAP_FAILED)return;
			if(window->host_map[buffer])(void)munmap(window->host_map[buffer],window->host_map_size[buffer]);
			window->host_map[buffer]=pixels;
			window->host_map_size[buffer]=(size_t)message->map_size;
		}
		/* Show the front buffer that holds this frame; the client fills the other one next. */
		window->fake.pixels=window->host_map[message->buffer];
		window->fake.pixels_size=window->fake.pixels?window->host_map_size[message->buffer]:0;
		{
			bool was_visible=visible(window);
			gui_window_info*info=&window->fake.info;
			window->fake.created=true;
			info->id=message->event.window_id;
			info->x=message->x,info->y=message->y;
			info->width=message->width,info->height=message->height;
			info->stride=message->stride;
			info->flags=message->flags,info->opacity=message->opacity;
			window->fake.presents=message->presents;
			window->fake.calls=message->stamp;
			memcpy(window->fake.title,message->title,sizeof(window->fake.title));
			memcpy(window->application,message->application,sizeof(window->application));
			if((size_t)info->stride*info->height>window->fake.pixels_size)window->fake.presents=0;
			if(!window->placed&&(info->flags&WINDOW_CREATE_VISIBLE))place_client_window(window);
			/* A window coming into view comes on top with the keyboard, as a new app does. */
			if(!was_visible&&visible(window)&&!(info->flags&WINDOW_CREATE_NO_KEYBOARD_FOCUS))
				activate(window);
		}
		break;
	case MSG_GONE:
		if((window=client_window(client,message->window,false)))drop_window(window);
		break;
	case MSG_WM:
		if(!(window=client_window(client,message->window,false)))break;
		if(message->flags==WM_REQUEST_MINIMIZE){
			window->minimized=true;
			if(window==focus)set_focus(NULL);
		}else if(message->flags==WM_REQUEST_ACTIVATE)activate(window);
		break;
	default:
		if(fd>=0)close(fd);
	}
}

static void accept_clients(void){
	int fd;
	while((fd=accept4(listen_fd,NULL,NULL,SOCK_CLOEXEC|SOCK_NONBLOCK))>=0){
		size_t index=0;
		while(index<PREVIEW_CLIENTS&&clients[index].fd>=0)index++;
		if(index==PREVIEW_CLIENTS){
			fprintf(stderr,"preview: %u apps already connected, refusing another (close some)\n",PREVIEW_CLIENTS);
			close(fd);
			continue;
		}
		clients[index]=(preview_client){.fd=fd};
		preview_bus_watch(fd);
	}
}

static void serve_clients(void){
	preview_message message;
	int fd,r;
	accept_clients();
	for(int client=0;client<(int)PREVIEW_CLIENTS;client++){
		if(clients[client].fd<0)continue;
		while((r=receive_message(clients[client].fd,&message,&fd))>0)client_message(client,&message,fd);
		if(r<0)client_gone(client);
	}
}

static int host_start_socket(void){
	struct sockaddr_un address={.sun_family=AF_UNIX};
	socklen_t length;
	snprintf(socket_name,sizeof(socket_name),"ui-preview-%d",(int)getpid());
	memcpy(address.sun_path+1,socket_name,strlen(socket_name));
	length=(socklen_t)(offsetof(struct sockaddr_un,sun_path)+1+strlen(socket_name));
	if((listen_fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0))<0)return -1;
	if(bind(listen_fd,(struct sockaddr*)&address,length)<0||listen(listen_fd,8)<0)return -1;
	for(size_t index=0;index<PREVIEW_CLIENTS;index++)clients[index].fd=-1;
	preview_bus_watch(listen_fd);
	return 0;
}

/* --------------------------------------------------------- the client */

static uint64_t window_stamp(const window_fake*fake);

static uint64_t client_stamp(const preview_window*window){
	/* Sent when the host would show something new, not on every call. */
	return window_stamp(&window->fake);
}

static void front_free(preview_window*window){
	for(int index=0;index<2;index++){
		if(window->front[index])(void)munmap(window->front[index],window->front_size);
		if(window->front_fd[index]>=0)close(window->front_fd[index]);
		window->front[index]=NULL,window->front_fd[index]=-1,window->front_sent[index]=false;
	}
	window->front_size=0,window->front_last=-1;
}

/* A frame was presented: copy it whole into the front buffer the host is not showing. */
static void client_snapshot(preview_window*window){
	window_fake*fake=&window->fake;
	int next;
	if(!fake->pixels||!fake->pixels_size)return;
	if(window->front_size!=fake->pixels_size){
		front_free(window);
		for(int index=0;index<2;index++){
			int fd=memfd_create("ui-preview-front",MFD_CLOEXEC);
			void*map;
			if(fd<0||ftruncate(fd,(off_t)fake->pixels_size)<0||
				(map=mmap(NULL,fake->pixels_size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0))==MAP_FAILED){
				if(fd>=0)close(fd);
				front_free(window);
				return;
			}
			window->front_fd[index]=fd,window->front[index]=map;
		}
		window->front_size=fake->pixels_size;
	}
	next=window->front_last==0?1:0;
	memcpy(window->front[next],fake->pixels,fake->pixels_size);
	window->front_last=next;
}

static void client_publish(void){
	for(size_t index=0;index<PREVIEW_WINDOWS;index++){
		preview_window*window=&windows[index];
		window_fake*fake=&window->fake;
		preview_message message;
		int pass=-1,buffer;
		if(!window->used)continue;
		if(!fake->created){
			if(window->sent_stamp){
				message=(preview_message){.type=MSG_GONE,.window=(uint32_t)index};
				(void)send_message(host_fd,&message,-1);
				window->sent_stamp=0;
				front_free(window);
			}
			continue;
		}
		/* Nothing to show until a frame of the current size was presented and copied. */
		if(window->front_last<0||window->front_size!=fake->pixels_size||
			client_stamp(window)==window->sent_stamp)continue;
		buffer=window->front_last;
		if(!window->front_sent[buffer])pass=window->front_fd[buffer];
		message=(preview_message){
			.type=MSG_WINDOW,.window=(uint32_t)index,.pid=getpid(),
			.flags=fake->info.flags,.opacity=fake->info.opacity,
			.width=fake->info.width,.height=fake->info.height,.stride=(uint32_t)fake->info.stride,
			.x=fake->info.x,.y=fake->info.y,
			.presents=fake->presents,.map_size=window->front_size,.stamp=client_stamp(window),
			.buffer=(uint32_t)buffer,
			.event={.window_id=fake->info.id},
		};
		memcpy(message.title,fake->title,sizeof(message.title));
		memcpy(message.application,window->application,sizeof(message.application));
		if(send_message(host_fd,&message,pass)==0){
			window->sent_stamp=message.stamp;
			window->front_sent[buffer]=true;
		}
	}
}

static void client_configure(preview_window*window,const preview_message*message){
	window_fake*fake=&window->fake;
	struct window_event event={
		.version=WINDOW_ABI_VERSION,.type=WINDOW_EVENT_CONFIGURE,
		.flags=WINDOW_EVENT_CONFIGURE_BUFFER_CHANGED,.window_id=fake->info.id,
		.x=message->x,.y=message->y,.width=message->width,.height=message->height,
	};
	fake->info.x=message->x,fake->info.y=message->y;
	window_fake_set_size(fake,message->width,message->height);
	event.serial=fake->info.generation;
	window_fake_events(fake,&event,1);
}

static int client_receive(int timeout_ms){
	struct pollfd ready={.fd=host_fd,.events=POLLIN};
	preview_message message;
	int fd,r,delivered=0;
	if(poll(&ready,1,timeout_ms)<0&&errno!=EINTR)return 0;
	while((r=receive_message(host_fd,&message,&fd))>0){
		preview_window*window=message.window<PREVIEW_WINDOWS?&windows[message.window]:NULL;
		if(fd>=0)close(fd);
		if(!window||!window->used)continue;
		if(message.type==MSG_EVENT){window_fake_events(&window->fake,&message.event,1);delivered++;}
		else if(message.type==MSG_CONFIGURE){client_configure(window,&message);delivered++;}
		else if(message.type==MSG_CLOSE)(void)kill(getpid(),SIGTERM);
	}
	if(r<0){
		/* The host went away: so does the app. */
		_exit(0);
	}
	return delivered;
}

/* Every window's event wait comes here. */
static int pump(window_fake*owner,int timeout_ms){
	size_t count;
	(void)owner;
	if(timeout_ms<0||timeout_ms>16)timeout_ms=16;
	if(host_fd>=0){
		client_publish();
		return client_receive(timeout_ms)?1:0;
	}
	preview_server_poll(timeout_ms);
	serve_clients();
	if(present_wake>=0){eventfd_t value;(void)eventfd_read(present_wake,&value);}
	preview_server_flush();
	/*
	 * Run alone, an app's own windows get the manager's placement too, as they
	 * would under the shell; a full-output window (a test pattern) keeps its size.
	 */
	if(strcmp(PREVIEW_APP_NAME,"desktop-shell"))
		for(size_t index=0;index<PREVIEW_WINDOWS;index++){
			preview_window*window=&windows[index];
			const gui_window_info*info=&window->fake.info;
			if(!window->used||window->placed||window->client>=0||!window->fake.created||
				!window->fake.presents||!(info->flags&WINDOW_CREATE_VISIBLE))continue;
			if(!info->x&&!info->y&&info->width==output_width&&info->height==output_height){
				window->placed=true;
				continue;
			}
			place_client_window(window);
		}
	count=queued;
	queued=0;
	for(size_t index=0;index<count;index++)
		if(queue[index].target->used)
			window_fake_events(&queue[index].target->fake,&queue[index].event,1);
	return count?1:0;
}

/* ------------------------------------------------------------ windows */

struct aux_lv_window*preview_window_create(const struct aux_lv_window_create*options){
	struct aux_lv_window_create copy=*options;
	preview_window*window=NULL;
	struct aux_lv_window*result;
	if(options->ops&&!(options->ops==&window_fake_ops&&!options->ops_opaque))
		return aux_lv_window_create(options);
	for(size_t index=0;index<PREVIEW_WINDOWS&&!window;index++)
		if(!windows[index].used)window=&windows[index];
	if(!window){errno=ENOMEM;return NULL;}
	memset(window,0,sizeof(*window));
	window_fake_init(&window->fake,output_width,output_height);
	preview_caps(&window->fake);
	window->fake.create_id=wm_id(window);
	window->fake.wait_hook=pump;
	window->fake.hook=restack_hook;
	window->z=++z_top;
	window->birth=++births;
	window->client=-1;
	window->front_fd[0]=window->front_fd[1]=-1;
	window->front_last=-1;
	window->used=true;
	if(options->application)
		strncpy(window->application,options->application,sizeof(window->application)-1);
	copy.ops=&window_fake_ops;
	copy.ops_opaque=&window->fake;
	/* Activity is the manager's lifecycle protocol; a fake transport has none, as aux_lv_app_run knows. */
	copy.activity=false;
	if(!(result=aux_lv_window_create(&copy))){
		window_fake_fini(&window->fake);
		window->used=false;
	}
	return result;
}

/* ------------------------------------------------- the window manager */
/* Answered by the host from its window table; a client has no manager. */

#define WM_HOST_ONLY() do{if(host_fd>=0||listen_fd<0){errno=ENOENT;return -1;}}while(0)

/* A client asks about its own windows, whose ids are its slots plus one. */
static int client_wm_request(uint32_t id,uint32_t request){
	preview_message message={.type=MSG_WM,.window=id-1U,.flags=request};
	if(!id||id>PREVIEW_WINDOWS||!windows[id-1U].used){errno=ENOENT;return -1;}
	return send_message(host_fd,&message,-1);
}

/*
 * No preferences are saved here, so every load (the shell reloads on its prefs
 * watch) would come back without the panel's cutout and drop a shell --cutout.
 * Fill it from --cutout, as a device's saved cutout would be, so the shell's
 * bars match where place() puts windows.
 */
extern int __real_shell_prefs_load(shell_prefs*prefs,const char*path);
int __wrap_shell_prefs_load(shell_prefs*prefs,const char*path){
	int r=__real_shell_prefs_load(prefs,path);
	if(r==0&&prefs&&safe_area.cutout_count&&!prefs->cutout_w&&!prefs->cutout_h){
		prefs->cutout_x=(int32_t)safe_area.cutouts[0].x,prefs->cutout_y=(int32_t)safe_area.cutouts[0].y;
		prefs->cutout_w=safe_area.cutouts[0].width,prefs->cutout_h=safe_area.cutouts[0].height;
	}
	return r;
}

int __wrap_gui_wm_client_scene_tasks(
	const char*path,struct wm_window_info*list,size_t capacity,size_t*count
){
	size_t found=0;
	(void)path;
	WM_HOST_ONLY();
	for(size_t index=0;index<PREVIEW_WINDOWS&&found<capacity;index++){
		preview_window*window=&windows[index];
		const gui_window_info*info=&window->fake.info;
		/* The scene's tasks are the apps' windows; the shell's own surfaces are not among them. */
		if(!window->used||!window->fake.created||is_shell_surface(window))continue;
		list[found]=(struct wm_window_info){
			.id=wm_id(window),.birth=window->birth,
			.flags=(visible(window)?WINDOW_STATE_VISIBLE:0)|(window==focus?WINDOW_STATE_FOCUSED:0),
			.owner_pid=window->client>=0?clients[window->client].pid:getpid(),
			.x=info->x,.y=info->y,.width=info->width,.height=info->height,
			.revision=window->fake.calls,.frame=window->fake.presents,
		};
		memcpy(list[found].title,window->fake.title,sizeof(list[found].title));
		memcpy(list[found].application,window->application,sizeof(list[found].application));
		found++;
	}
	*count=found;
	return 0;
}

static preview_window*wm_window(uint32_t id,uint64_t birth){
	preview_window*window=by_wm_id(id);
	if(!window||(birth&&window->birth!=birth)){errno=ENOENT;return NULL;}
	return window;
}

int __wrap_gui_wm_client_activate(const char*path,uint32_t id,uint64_t birth){
	preview_window*window;
	(void)path;
	if(host_fd>=0)return client_wm_request(id,WM_REQUEST_ACTIVATE);
	WM_HOST_ONLY();
	if(!(window=wm_window(id,birth)))return -1;
	activate(window);
	return 0;
}

int __wrap_gui_wm_client_minimize(const char*path,uint32_t id,uint64_t birth){
	preview_window*window;
	(void)path;
	if(host_fd>=0)return client_wm_request(id,WM_REQUEST_MINIMIZE);
	WM_HOST_ONLY();
	if(!(window=wm_window(id,birth)))return -1;
	window->minimized=true;
	if(window==focus)set_focus(NULL);
	return 0;
}

int __wrap_gui_wm_client_restore_or_minimize(const char*path,uint32_t id,uint64_t birth){
	preview_window*window;
	(void)path;
	WM_HOST_ONLY();
	if(!(window=wm_window(id,birth)))return -1;
	if(window->minimized||window!=focus)activate(window);
	else{window->minimized=true;set_focus(NULL);}
	return 0;
}

int __wrap_gui_wm_client_close(const char*path,uint32_t id,uint64_t birth){
	preview_window*window;
	preview_message message={.type=MSG_CLOSE};
	(void)path;
	WM_HOST_ONLY();
	if(!(window=wm_window(id,birth)))return -1;
	if(window->client<0){errno=EPERM;return -1;}
	message.window=window->remote;
	return send_message(clients[window->client].fd,&message,-1);
}

int __wrap_gui_wm_client_show_desktop(const char*path){
	(void)path;
	WM_HOST_ONLY();
	for(size_t index=0;index<PREVIEW_WINDOWS;index++)
		if(windows[index].used&&!is_shell_surface(&windows[index]))windows[index].minimized=true;
	if(focus&&!is_shell_surface(focus))set_focus(NULL);
	return 0;
}

int __wrap_gui_wm_client_send_key(
	const char*path,uint32_t id,uint64_t birth,uint32_t keycode,bool pressed_key
){
	preview_window*window;
	(void)path;
	WM_HOST_ONLY();
	if(!(window=wm_window(id,birth)))return -1;
	send_key(window,keycode,pressed_key);
	return 0;
}

int __wrap_gui_wm_client_inject_key(const char*path,uint32_t keycode,bool pressed_key){
	(void)path;
	WM_HOST_ONLY();
	send_key(keyboard_target(),keycode,pressed_key);
	return 0;
}

/* No change notifications: without a subscription the shell polls the task list. */
int __wrap_gui_wm_client_watch(const char*path,ipcbus_event_cb callback,void*userdata){
	(void)path,(void)callback,(void)userdata;
	errno=ENOENT;
	return -1;
}

int __wrap_gui_wm_client_set_workarea(const char*path,uint32_t id,uint32_t top,uint32_t bottom){
	(void)path,(void)id;
	WM_HOST_ONLY();
	workarea_top=top,workarea_bottom=bottom;
	return 0;
}

/* The shell may start apps once the manager took it as the shell. */
int __wrap_gui_wm_client_attach_shell(const char*path,uint32_t id,uint64_t birth){
	(void)path,(void)id,(void)birth;
	WM_HOST_ONLY();
	return 0;
}

/* Restart and power off from the session menu must not reach the host. */
int __wrap_reboot(int how){
	fprintf(stderr,"preview: reboot(0x%x) ignored\n",how);
	errno=EPERM;
	return -1;
}

/* ------------------------------------------------------------ launching */

extern int __real_execv(const char*path,char*const argv[]);

/* An app the shell starts runs as this tool's preview of it, attached to the host. */
int __wrap_execv(const char*path,char*const argv[]){
	char self[PATH_MAX],target[PATH_MAX+64];
	const char*name=strrchr(path,'/');
	char**args;
	size_t count=0;
	ssize_t length=readlink("/proc/self/exe",self,sizeof(self)-1);
	char*slash;
	name=name?name+1:path;
	if(length<=0||!socket_name[0])return __real_execv(path,argv);
	self[length]=0;
	if((slash=strrchr(self,'/')))*slash=0;
	snprintf(target,sizeof(target),"%s/preview-%s",self,name);
	if(access(target,X_OK)<0){
		fprintf(stderr,"preview: %s has no preview build (add it to APPS in utils/ui-preview/Makefile)\n",name);
		errno=ENOENT;
		return -1;
	}
	while(argv&&argv[count])count++;
	if(!(args=calloc(count+3,sizeof(*args))))return -1;
	args[0]=target;
	args[1]="--";
	for(size_t index=1;index<count;index++)args[index+1]=argv[index];
	{
		char value[160];
		snprintf(value,sizeof(value),"%s",socket_name);
		setenv("PREVIEW_SOCKET",value,1);
		snprintf(value,sizeof(value),"%u %u %u %u %d",output_width,output_height,output_dpi,
			form_factor,(int)shell_mode);
		setenv("PREVIEW_OUTPUT",value,1);
		if(cutouts_text)setenv("PREVIEW_CUTOUTS",cutouts_text,1);
		if(corners_text)setenv("PREVIEW_CORNERS",corners_text,1);
	}
	(void)prctl(PR_SET_PDEATHSIG,SIGTERM);
	return __real_execv(target,args);
}

/*
 * An unprivileged shell asks desktop-session to start an app by its id. There
 * is no session here: start the entry's program the way a root shell does, and
 * execv above turns it into its preview.
 */
int __wrap_gui_session_launch_app(const char*display,const char*app){
	char path[PATH_MAX];
	gui_desktop_entry*entry;
	pid_t child;
	if(!display||!app||strchr(app,'/')){errno=EINVAL;return -1;}
	snprintf(path,sizeof(path),"%s/usr/share/auxiliaryos/apps/%s.desktop",PREVIEW_ROOT,app);
	if(!(entry=calloc(1,sizeof(*entry))))return -1;
	if(gui_desktop_entry_load(entry,path)<0||!entry->program[0]){
		free(entry);
		errno=ENOENT;
		return -1;
	}
	child=fork();
	if(child<0){free(entry);return -1;}
	if(child==0){
		char*arguments[]={entry->program,"--display",(char*)display,NULL};
		(void)setpgid(0,0);
		(void)setenv("AUXILIARYOS_APPLICATION_ID",app,1);
		execv(entry->program,arguments);
		_exit(127);
	}
	free(entry);
	return 0;
}

static int client_connect(const char*name){
	struct sockaddr_un address={.sun_family=AF_UNIX};
	socklen_t length=(socklen_t)(offsetof(struct sockaddr_un,sun_path)+1+strlen(name));
	preview_message hello={.type=MSG_HELLO,.pid=getpid()};
	const char*spec=getenv("PREVIEW_OUTPUT");
	int mode=0;
	if(spec)(void)sscanf(spec,"%u %u %u %u %d",&output_width,&output_height,&output_dpi,&form_factor,&mode);
	shell_mode=(shell_prefs_mode)mode;
	if((cutouts_text=getenv("PREVIEW_CUTOUTS")))(void)parse_cutouts(cutouts_text);
	if((corners_text=getenv("PREVIEW_CORNERS")))(void)parse_corners(corners_text);
	memcpy(address.sun_path+1,name,strlen(name));
	if((host_fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0))<0)return -1;
	if(connect(host_fd,(struct sockaddr*)&address,length)<0)return -1;
	preview_bus_watch(host_fd);
	return send_message(host_fd,&hello,-1);
}

/* ------------------------------------------------------------ output */

static const char*current_title(void){
	preview_window*order[PREVIEW_WINDOWS];
	size_t count=stacking(order);
	for(size_t index=0;index<count;index++)
		if(order[index]->fake.title[0]&&!is_shell_surface(order[index]))
			return order[index]->fake.title;
	for(size_t index=0;index<count;index++)
		if(order[index]->fake.title[0])return order[index]->fake.title;
	return "";
}

/* back blended under front at alpha (0..255), both 0xAARRGGBB; the result is opaque. */
static inline uint32_t blend_pixel(uint32_t front,uint32_t back,uint32_t alpha){
	uint32_t inverse=255U-alpha;
	/* Red and blue in one word, green in another; x/255 as (x+(x>>8)+128)>>8. */
	uint32_t rb=(front&0xff00ffU)*alpha+(back&0xff00ffU)*inverse;
	uint32_t g=(front&0x00ff00U)*alpha+(back&0x00ff00U)*inverse;
	rb=((rb+((rb>>8)&0xff00ffU)+0x800080U)>>8)&0xff00ffU;
	g=((g+((g>>8)&0x00ff00U)+0x008000U)>>8)&0x00ff00U;
	return 0xff000000U|rb|g;
}

/* The output rows [top, bottom) of one window, its opacity folded into alphas[]. */
static void blit_rows(const window_fake*fake,const uint8_t alphas[256],uint32_t top,uint32_t bottom){
	const gui_window_info*info=&fake->info;
	int64_t first=info->x<0?-info->x:0,last=(int64_t)info->width;
	int64_t from=info->y>(int64_t)top?info->y:(int64_t)top;
	int64_t to=info->y+(int64_t)info->height<(int64_t)bottom?info->y+(int64_t)info->height:(int64_t)bottom;
	if(info->x+last>(int64_t)output_width)last=(int64_t)output_width-info->x;
	if(first>=last)return;
	for(int64_t y=from;y<to;y++){
		const uint32_t*source=(const uint32_t*)(fake->pixels+(size_t)(y-info->y)*info->stride)+first;
		uint32_t*target=&composite[(size_t)y*output_width+(size_t)(info->x+first)];
		for(int64_t column=first;column<last;column++,source++,target++){
			uint32_t pixel=*source,alpha=alphas[pixel>>24];
			if(alpha==255U)*target=pixel|0xff000000U;
			else if(alpha)*target=blend_pixel(pixel,*target,alpha);
		}
	}
}

typedef struct composite_band{
	preview_window**order;
	size_t count;
	const uint8_t(*alphas)[256];
	uint32_t top,bottom;
}composite_band;

static void*composite_rows(void*opaque){
	const composite_band*band=opaque;
	for(uint32_t y=band->top;y<band->bottom;y++){
		uint32_t*row=&composite[(size_t)y*output_width];
		for(uint32_t x=0;x<output_width;x++)row[x]=PREVIEW_BACKGROUND;
	}
	for(size_t index=band->count;index-->0;)
		if(band->order[index]->fake.info.opacity)
			blit_rows(&band->order[index]->fake,band->alphas[index],band->top,band->bottom);
	return NULL;
}

/* Every visible window, bottom first, over the background; in bands of rows on several threads. */
#define COMPOSITE_THREADS 4
static void composite_all(preview_window**order,size_t count){
	static uint8_t alphas[PREVIEW_WINDOWS][256];
	composite_band bands[COMPOSITE_THREADS];
	pthread_t threads[COMPOSITE_THREADS];
	bool started[COMPOSITE_THREADS]={false};
	uint32_t step=(output_height+COMPOSITE_THREADS-1)/COMPOSITE_THREADS;
	for(size_t index=0;index<count;index++){
		uint32_t opacity=order[index]->fake.info.opacity>255U?255U:order[index]->fake.info.opacity;
		for(uint32_t alpha=0;alpha<256;alpha++)alphas[index][alpha]=(uint8_t)((alpha*opacity+127U)/255U);
	}
	for(size_t band=0;band<COMPOSITE_THREADS;band++){
		uint32_t top=(uint32_t)band*step,bottom=top+step>output_height?output_height:top+step;
		bands[band]=(composite_band){order,count,(const uint8_t(*)[256])alphas,top<output_height?top:output_height,bottom};
		/* The last band runs here; the others on threads, or here if none starts. */
		if(band+1<COMPOSITE_THREADS&&pthread_create(&threads[band],NULL,composite_rows,&bands[band])==0)
			started[band]=true;
		else composite_rows(&bands[band]);
	}
	for(size_t band=0;band<COMPOSITE_THREADS;band++)
		if(started[band])pthread_join(threads[band],NULL);
}

/*
 * What the output shows of the windows: their presented frames, where they are
 * and how they stack. Not every call a window takes (an app makes several per
 * frame), so a frame is composited once, after it is presented.
 */
static uint64_t window_stamp(const window_fake*fake){
	const gui_window_info*info=&fake->info;
	uint64_t stamp=fake->presents;
	stamp=stamp*1000003U+(uint64_t)(uint32_t)info->x*31U+(uint32_t)info->y;
	stamp=stamp*1000003U+(uint64_t)info->width*31U+info->height;
	stamp=stamp*1000003U+(uint64_t)info->flags*31U+info->opacity+info->generation;
	return stamp*1000003U+(uintptr_t)fake->pixels;
}

static uint64_t output_stamp(void){
	uint64_t stamp=0;
	for(size_t index=0;index<PREVIEW_WINDOWS;index++){
		const window_fake*fake=&windows[index].fake;
		if(!windows[index].used)continue;
		stamp=stamp*1000003U+window_stamp(fake)+(uint64_t)windows[index].z*7U+
			(uint64_t)visible(&windows[index]);
	}
	return stamp;
}

static bool current_frame(preview_frame*frame){
	preview_window*order[PREVIEW_WINDOWS];
	uint64_t stamp=output_stamp();
	size_t count;
	if(!composite&&!(composite=malloc((size_t)output_width*output_height*4U)))return false;
	if(stamp!=composite_stamp){
		count=stacking(order);
		if(!count)return false;
		composite_all(order,count);
		if(have_safe_area)mask_panel();
		composite_stamp=stamp;
		composite_sequence++;
	}
	*frame=(preview_frame){
		.pixels=(const uint8_t*)composite,.width=output_width,.height=output_height,
		.stride=output_width*4U,.sequence=composite_sequence,
	};
	return true;
}

/* ------------------------------------------------------------- entry */

int preview_app_run(const struct aux_lv_app_host*host){
	struct aux_lv_app_host copy=*host;
	/* Ops with no opaque: preview_window_create gives the window its own fake. */
	copy.window_ops=&window_fake_ops;
	copy.window_ops_opaque=NULL;
	return aux_lv_app_run(&copy);
}

static void usage(const char*name){
	fprintf(stderr,
		"Usage: %s [--port N] [--size WxH] [--dpi N] [--form-factor desktop|tablet|handheld]\n"
		"          [--cutout X,Y,W,H[;X,Y,W,H]] [--corner-radius R|TL,TR,BR,BL]\n"
		"          [-- application options...]\n"
		"  --port N           HTTP port, default 8765\n"
		"  --size WxH         simulated output, default 1280x800\n"
		"  --dpi N            output density, default 160\n"
		"  --cutout ...       panel cutouts in output pixels, reported in the output's safe area\n"
		"  --corner-radius R  rounded panel corners, reported likewise; both are masked black\n",
		name);
}

static uint32_t parse_form_factor(const char*text){
	if(!strcmp(text,"desktop"))return WINDOW_FORM_FACTOR_DESKTOP;
	if(!strcmp(text,"tablet"))return WINDOW_FORM_FACTOR_TABLET;
	if(!strcmp(text,"handheld"))return WINDOW_FORM_FACTOR_HANDHELD;
	return WINDOW_FORM_FACTOR_UNKNOWN;
}

int main(int argc,char**argv){
	enum{OPT_PORT=256,OPT_SIZE,OPT_DPI,OPT_FORM,OPT_CUTOUT,OPT_CORNERS};
	static const struct option options[]={
		{"port",required_argument,NULL,OPT_PORT},
		{"size",required_argument,NULL,OPT_SIZE},
		{"dpi",required_argument,NULL,OPT_DPI},
		{"form-factor",required_argument,NULL,OPT_FORM},
		{"cutout",required_argument,NULL,OPT_CUTOUT},
		{"corner-radius",required_argument,NULL,OPT_CORNERS},
		{"help",no_argument,NULL,'h'},
		{NULL,0,NULL,0},
	};
	const char*connect_to=getenv("PREVIEW_SOCKET");
	int port=8765,opt,app_argc;
	char**app_argv;
	preview_server_ops ops;
	for(size_t index=0;index<PREVIEW_WINDOWS;index++)windows[index].client=-1;
	while((opt=getopt_long(argc,argv,"+h",options,NULL))!=-1)switch(opt){
	case OPT_PORT:port=atoi(optarg);break;
	case OPT_SIZE:
		if(sscanf(optarg,"%ux%u",&output_width,&output_height)!=2||!output_width||!output_height){
			usage(argv[0]);return 2;
		}
		break;
	case OPT_DPI:output_dpi=(uint32_t)atoi(optarg);if(!output_dpi)output_dpi=160;break;
	case OPT_FORM:form_factor=parse_form_factor(optarg);break;
	case OPT_CUTOUT:
		if(parse_cutouts(optarg)<0){usage(argv[0]);return 2;}
		cutouts_text=optarg;
		break;
	case OPT_CORNERS:
		if(parse_corners(optarg)<0){usage(argv[0]);return 2;}
		corners_text=optarg;
		break;
	default:usage(argv[0]);return opt=='h'?0:2;
	}
	app_argc=argc-optind+1;
	app_argv=calloc((size_t)app_argc+3,sizeof(*app_argv));
	app_argv[0]=(char*)PREVIEW_APP_NAME;
	for(int index=optind;index<argc;index++){
		app_argv[index-optind+1]=argv[index];
		/* The manager lays out a phone by the shell's mode, as it reads it from the same preferences. */
		if(!strcmp(argv[index],"--mode")&&index+1<argc)(void)shell_prefs_parse_mode(argv[index+1],&shell_mode);
	}
	/*
	 * desktop-session starts the shell with its own pid; the shell then attaches
	 * to the manager and may launch apps. Given its own pid, logout stays off.
	 */
	if(!strcmp(PREVIEW_APP_NAME,"desktop-shell")&&!getenv("PREVIEW_SOCKET")){
		static char pid_text[16];
		snprintf(pid_text,sizeof(pid_text),"%d",(int)getpid());
		app_argv[app_argc++]="--session-pid";
		app_argv[app_argc++]=pid_text;
	}
	unsetenv("PREVIEW_SOCKET");
	if(connect_to){
		if(client_connect(connect_to)<0){
			fprintf(stderr,"preview: %s: host %s: %s\n",PREVIEW_APP_NAME,connect_to,strerror(errno));
			return 1;
		}
	}
	/* Calls on the output itself, as for its caps, answer from this fake. */
	window_fake_init(&output,output_width,output_height);
	preview_caps(&output);
	output.created=true;
	output.wait_hook=pump;
	(void)gui_window_output_set_transport(&window_fake_ops,&output);
	if(!connect_to){
		ops=(preview_server_ops){
			.boot_id=(long)time(NULL)*1000L+(long)getpid()%1000L,
			.app=PREVIEW_APP_NAME,
			.output_width=output_width,.output_height=output_height,.dpi=output_dpi,
			.title=current_title,.frame=current_frame,.input=on_input,
		};
		if(host_start_socket()<0){
			fprintf(stderr,"preview: client socket: %s\n",strerror(errno));
			return 1;
		}
		if(preview_server_start(&ops,port)<0){
			fprintf(stderr,"preview: port %d: %s\n",port,strerror(errno));
			return 1;
		}
		preview_bus_watch(preview_server_fd());
		if((present_wake=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC))>=0)preview_bus_watch(present_wake);
		fprintf(stderr,"preview: %s on http://%s:%d/ (%ux%u @ %u dpi)\n",
			PREVIEW_APP_NAME,preview_server_bind_all()?"0.0.0.0":"127.0.0.1",port,
			output_width,output_height,output_dpi);
	}
	/* The application parses its own options from the start: 0 makes glibc reinitialise. */
	optind=0;
	return app_main(app_argc,app_argv);
}
