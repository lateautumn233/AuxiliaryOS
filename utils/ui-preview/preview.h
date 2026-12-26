/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef AUXILIARYOS_UI_PREVIEW_H
#define AUXILIARYOS_UI_PREVIEW_H

#include<gui/lvgl-app-host.h>
#include<stdbool.h>
#include<stdint.h>

typedef struct preview_frame{
	const uint8_t*pixels;
	uint32_t width,height,stride;
	uint64_t sequence;
}preview_frame;

typedef struct preview_server_ops{
	long boot_id;
	const char*app;
	uint32_t output_width,output_height,dpi;
	const char*(*title)(void);
	/* False until the window has presented once. */
	bool(*frame)(preview_frame*frame);
	/* type: m move, d down, u up, w wheel, k key down, K key up. */
	void(*input)(const char*type,long x,long y,long code,long value);
}preview_server_ops;

extern int preview_server_start(const preview_server_ops*ops,int port);
extern void preview_server_poll(int timeout_ms);
/* Answers frame requests left waiting once a newer frame is there, or their time is up. */
extern void preview_server_flush(void);
extern int preview_server_fd(void);
extern bool preview_server_bind_all(void);
/* Adds fd to what wakes a wait on the stub GUI bus (stubs.c). */
extern void preview_bus_watch(int fd);

/* The application's own main, renamed at build time. */
extern int app_main(int argc,char**argv);
/* Stands in for aux_lv_app_run inside the application's main. */
extern int preview_app_run(const struct aux_lv_app_host*host);
/* Stands in for aux_lv_window_create everywhere but lvgl-window.c itself. */
extern struct aux_lv_window*preview_window_create(const struct aux_lv_window_create*options);

#endif
