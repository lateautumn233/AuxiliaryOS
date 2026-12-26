# Host (Linux, glibc) build of the AuxiliaryOS LVGL front ends for browser preview.
#
#   make -C utils/ui-preview                       build every preview
#   make -C utils/ui-preview run APP=settings      build and serve one
#   make -C utils/ui-preview run APP=desktop-shell ARGS='--size 1920x1080 -- --mode mobile'
#
# Objects go to $(OUT), outside the source tree; the kernel build is untouched.

TOP    := $(abspath $(CURDIR)/../..)
OUT    ?= $(abspath $(TOP)/../out/ui-preview)
CC     ?= gcc
APP    ?= settings
ARGS   ?=
# Every app with a desktop entry, built the same way: its directory's sources, main() in main.c.
# Not yet: calculator needs its own Lua and JavaScript glue.
UNSUPPORTED_APPS := settings \
	calculator
GENERIC_APPS := $(filter-out $(UNSUPPORTED_APPS),$(notdir $(patsubst %/,%,$(dir $(wildcard $(TOP)/user/*/*.desktop)))))
APPS   := settings desktop-shell $(GENERIC_APPS)
.DEFAULT_GOAL := all

CFLAGS := -std=gnu2x -g -O1 -w -fno-strict-aliasing -fno-common \
	'-DPREVIEW_FONT_DIR="$(TOP)/user/gui/fonts"' \
	'-DPREVIEW_WEB_DEFAULT="$(TOP)/utils/ui-preview/web"' \
	-D_GNU_SOURCE -DUSER -DUI_PREVIEW \
	-DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE \
	-DFT2_BUILD_LIBRARY \
	'-DFT_CONFIG_OPTIONS_H="lvgl/src/libs/freetype/ftoption.h"' \
	'-DFT_CONFIG_MODULES_H="lvgl/src/libs/freetype/ftmodule.h"' \
	-include $(TOP)/include/generated/autoconf.h \
	-include $(TOP)/utils/ui-preview/shim.h \
	-I$(TOP)/utils/ui-preview \
	-I$(TOP)/libs/lvgl -I$(TOP)/libs/lvgl/src \
	-I$(TOP)/libs/freetype2/upstream/include -I$(TOP)/libs/freetype2/upstream/src \
	-I$(TOP)/libs/mxml -I$(TOP)/libs/nanosvg/upstream/src -I$(TOP)/libs/stb/upstream \
	-I$(TOP)/libs/libtsm/src/tsm -I$(TOP)/libs/libtsm/src/shared -I$(TOP)/libs/libtsm/external \
	-I$(TOP)/libs/cjson/upstream -I$(TOP)/user/busctl -I$(TOP)/user/libbcdedit \
	-I$(TOP)/libs/lvgl/src/libs/lodepng -I$(TOP)/libs/lvgl/src/libs/tjpgd \
	-I$(TOP)/libs/mbedtls/upstream/include \
	-I$(TOP)/include -I$(TOP)/user -I$(TOP)/libs \
	-idirafter $(TOP)/include/stdc -idirafter $(TOP)/include/arch \
	-idirafter $(TOP)/include/arch/arm64
# Every window an application makes goes through the preview's window manager.
REDIRECT := -Daux_lv_window_create=preview_window_create \
	-include $(TOP)/utils/ui-preview/redirect.h
LDLIBS := -lm -lpthread -lz

lvgl-src := $(TOP)/libs/lvgl/src
lvgl-sources := $(shell find $(lvgl-src) -name '*.c' \
	! -path '$(lvgl-src)/drivers/*' ! -path '$(lvgl-src)/libs/*' \
	! -name 'lv_freertos.c' ! -name 'lv_rtthread.c' ! -name 'lv_windows.c' \
	! -name 'lv_cmsis_rtos2.c' ! -name 'lv_mqx.c' | sort) \
	$(wildcard $(lvgl-src)/libs/bin_decoder/*.c) \
	$(wildcard $(lvgl-src)/libs/freetype/*.c) \
	$(wildcard $(lvgl-src)/libs/fsdrv/lv_fs_memfs.c) \
	$(wildcard $(lvgl-src)/libs/lodepng/*.c) \
	$(wildcard $(lvgl-src)/libs/tjpgd/*.c)

ft-root := $(TOP)/libs/freetype2/upstream/src
ft-sources := $(ft-root)/base/ftbase.c $(ft-root)/base/ftbitmap.c \
	$(ft-root)/base/ftdebug.c $(ft-root)/base/ftglyph.c $(ft-root)/base/ftinit.c \
	$(ft-root)/base/ftmm.c $(ft-root)/sfnt/sfnt.c $(ft-root)/smooth/smooth.c \
	$(ft-root)/truetype/truetype.c

gui-sources := $(filter-out $(TOP)/user/gui/lvgl-script-ui.c $(TOP)/user/gui/app-principal.c,\
	$(wildcard $(TOP)/user/gui/*.c))
misc-sources := $(wildcard $(TOP)/libs/mxml/mxml-*.c) $(TOP)/libs/nanosvg/nanosvg.c \
	$(wildcard $(TOP)/user/libconf/*.c) $(TOP)/libc/extend/ipcbus-value.c \
	$(TOP)/user/libmime/mime.c \
	$(TOP)/user/app-launcher/association.c $(TOP)/user/app-launcher/posix-backend.c \
	$(TOP)/user/app-launcher/registry.c \
	$(TOP)/user/gui/fonts/liberation_sans_lat_ttf.S \
	$(TOP)/user/gui/fonts/liberation_mono_lat_ttf.S \
	$(TOP)/user/notification/client.c $(TOP)/user/notification/protocol.c \
	$(TOP)/user/app-title.c $(TOP)/user/atomic-write.c \
	$(wildcard $(TOP)/libs/libtsm/src/tsm/*.c) $(TOP)/libs/libtsm/src/shared/shl-htable.c \
	$(TOP)/libs/libtsm/external/wcwidth/wcwidth.c \
	$(TOP)/libs/cjson/upstream/cJSON.c $(TOP)/user/busctl/value.c
preview-sources := $(TOP)/utils/ui-preview/server.c $(TOP)/utils/ui-preview/stubs.c \
	$(TOP)/utils/ui-preview/fonts.c $(TOP)/utils/ui-preview/remap.c \
	$(TOP)/utils/ui-preview/imaged.c \
	$(TOP)/user/gui/tests/window-fake.c

# What the image installs under /usr/share, staged for remap.c as initramfs/Makefile does.
ROOT := $(OUT)/root
desktop-entries := $(wildcard $(TOP)/user/*/*.desktop)
# Every theme icon: initramfs/Makefile leaves out lvgl-benchmark.svg only because kifs carries it.
theme-icons := $(wildcard $(TOP)/data/icons/*.svg)
$(OUT)/root.stamp: $(desktop-entries) $(theme-icons)
	@mkdir -p $(ROOT)/usr/share/auxiliaryos/apps $(ROOT)/usr/share/icons/auxiliaryos
	@cp $(desktop-entries) $(ROOT)/usr/share/auxiliaryos/apps/
	@cp $(theme-icons) $(ROOT)/usr/share/icons/auxiliaryos/
	@touch $@
CFLAGS += '-DPREVIEW_ROOT="$(ROOT)"'
LDFLAGS += -Wl,--wrap=open -Wl,--wrap=openat -Wl,--wrap=fopen -Wl,--wrap=stat -Wl,--wrap=access \
	-Wl,--wrap=gui_image_client_attach -Wl,--wrap=gui_image_client_detach -Wl,--wrap=execv \
	-Wl,--wrap=reboot -Wl,--wrap=shell_prefs_load -Wl,--wrap=gui_session_launch_app \
	$(foreach f,scene_tasks activate minimize restore_or_minimize close show_desktop send_key \
		inject_key watch set_workarea attach_shell,-Wl,--wrap=gui_wm_client_$(f))

obj = $(patsubst $(TOP)/%.S,$(OUT)/%.S.o,$(patsubst $(TOP)/%.c,$(OUT)/%.o,$(1)))
common-objs := $(call obj,$(lvgl-sources) $(ft-sources) $(gui-sources) $(misc-sources) $(preview-sources))

# Per application: its sources, the one holding main().
app-settings-sources := $(filter-out %/main.c,$(wildcard $(TOP)/user/settings/*.c))
app-settings-main := $(TOP)/user/settings/main.c
app-settings-entry := main
app-desktop-shell-sources := $(filter-out %/lvgl-main.c %/app-principal.c,\
	$(wildcard $(TOP)/user/desktop-shell/*.c)) $(TOP)/user/desktop-shell/icons.S
app-desktop-shell-main := $(TOP)/user/desktop-shell/lvgl-main.c
app-desktop-shell-entry := desktop_shell_main
$(foreach app,$(GENERIC_APPS),\
	$(eval app-$(app)-sources := $(filter-out %/main.c,$(wildcard $(TOP)/user/$(app)/*.c)))\
	$(eval app-$(app)-main := $(TOP)/user/$(app)/main.c)\
	$(eval app-$(app)-entry := main))
# Sources an app takes from elsewhere, as its own Makefile lists them.
app-mount-manager-sources += $(TOP)/user/toolbox/mount_table.c
app-file-manager-sources += $(TOP)/user/file-tree.c
app-abootimg-sources += $(TOP)/libs/mbedtls/upstream/library/sha256.c \
	$(TOP)/libs/mbedtls/upstream/library/platform_util.c

# hivex (as libs/hivex/Makefile builds it, with the host's iconv for its adapter) and the BCD model over it.
hivex-sources := $(sort $(wildcard $(TOP)/libs/hivex/lib/*.c) $(wildcard $(TOP)/libs/hivex/gnulib/lib/*.c))
bcdedit-sources := $(sort $(wildcard $(TOP)/user/libbcdedit/*.c))
$(call obj,$(hivex-sources)): CFLAGS += -I$(TOP)/libs/hivex -I$(TOP)/libs/hivex/include \
	-I$(TOP)/libs/hivex/lib -I$(TOP)/libs/hivex/gnulib/lib -include $(TOP)/libs/hivex/config.h
CFLAGS += -I$(TOP)/libs/hivex/include
app-boot-config-sources += $(hivex-sources) $(bcdedit-sources)
app-registry-editor-sources += $(hivex-sources) $(TOP)/user/regedit/core.c
# UEFI DXE Load embeds the terminal (its own Makefile lists the same files) and talks to efi.
app-uefi-dxe-load-sources += $(TOP)/user/efi/client.c \
	$(filter-out %/main.c,$(wildcard $(TOP)/user/terminal/*.c))
# The EFI types take char16 as wchar_t, 16 bits as on the device; no wide-char libc call is made with it.
$(OUT)/user/uefi-dxe-load/%.o $(OUT)/user/efi/client.o $(OUT)/apps/uefi-dxe-load/main.o: CFLAGS += -fshort-wchar

# The script engine for XML UI Demo: QuickJS and Lua built for the host as they ship (the
# device build's math and libc stand-ins are not needed here), the backend's JavaScript and
# Lua front ends, and the GUI bridge. No native C, WebAssembly or Python backends.
quickjs-sources := $(addprefix $(TOP)/libs/quickjs/upstream/,$(addsuffix .c,quickjs cutils libregexp libunicode xsum))
lua-sources := $(addprefix $(TOP)/libs/lua/upstream/,$(addsuffix .c,lapi lauxlib lbaselib lcode \
	lcorolib lctype ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes lparser lstate \
	lstring lstrlib ltable ltablib ltm lundump lutf8lib lvm lzio))
script-sources := $(addprefix $(TOP)/user/script/,backend.c value.c javascript.c lua.c) \
	$(TOP)/user/gui/lvgl-script-ui.c
$(OUT)/libs/quickjs/%.o: $(TOP)/libs/quickjs/%.c
	@mkdir -p $(@D)
	@echo "  CC  $*"
	@$(CC) -std=gnu11 -g -O2 -w -fno-strict-aliasing -D_GNU_SOURCE -DNDEBUG -MMD -c $< -o $@
$(OUT)/libs/lua/%.o: $(TOP)/libs/lua/%.c
	@mkdir -p $(@D)
	@echo "  CC  $*"
	@$(CC) -std=gnu11 -g -O2 -w -DLUA_USE_POSIX -MMD -c $< -o $@
$(call obj,$(script-sources)): CFLAGS += -I$(TOP)/libs/lua/upstream -I$(TOP)/libs/quickjs/upstream
app-xml-demo-sources += $(quickjs-sources) $(lua-sources) $(script-sources) $(TOP)/user/xml-demo/assets.S
# LVGL Benchmark draws the LVGL demo's cogwheels; its own lv_conf.h (the shared one plus three
# Montserrat sizes) must come before the shared one for its files and those images.
lvgl-benchmark-images := $(addprefix $(TOP)/libs/lvgl/demos/benchmark/assets/img_benchmark_cogwheel_,\
	$(addsuffix .c,alpha256 argb indexed16 rgb))
app-lvgl-benchmark-sources += $(lvgl-benchmark-images)
$(OUT)/user/lvgl-benchmark/%.o $(OUT)/apps/lvgl-benchmark/main.o $(call obj,$(lvgl-benchmark-images)): \
	CFLAGS := -I$(TOP)/user/lvgl-benchmark $(CFLAGS)

# Sources whose windows go through the preview; lvgl-window.c defines the real call.
redirected = $(filter-out $(OUT)/libs/% $(OUT)/user/gui/lvgl-window.o $(OUT)/utils/%,$(1))

$(OUT)/%.o: $(TOP)/%.c
	@mkdir -p $(@D)
	@echo "  CC  $*"
	@$(CC) $(CFLAGS) $(if $(call redirected,$@),$(REDIRECT)) -MMD -c $< -o $@

# The compositor and the page server touch every output pixel per frame.
$(OUT)/utils/ui-preview/server.o: CFLAGS += -O2

# Embedded data (fonts, icons): .incbin paths are relative to the tree, as in the product build.
$(OUT)/%.S.o: $(TOP)/%.S
	@mkdir -p $(@D)
	@echo "  AS  $*"
	@$(CC) -Wa,-I$(TOP) -c $< -o $@
$(OUT)/user/gui/fonts/liberation_sans_lat_ttf.S.o: $(TOP)/user/gui/fonts/liberation_sans_lat.ttf
$(OUT)/user/gui/fonts/liberation_mono_lat_ttf.S.o: $(TOP)/user/gui/fonts/liberation_mono_lat.ttf
$(OUT)/user/desktop-shell/icons.S.o: $(wildcard $(TOP)/user/desktop-shell/icons/*.bin)

$(OUT)/libs/lvgl/src/libs/tjpgd/tjpgd.o: $(TOP)/libs/lvgl/src/libs/tjpgd/tjpgd.c
	@mkdir -p $(@D)
	@echo "  CC  tjpgd"
	@$(CC) $(CFLAGS) -DLV_USE_TJPGD=1 -MMD -c $< -o $@

define app-rules
$(OUT)/apps/$(1)/main.o: $$(app-$(1)-main)
	@mkdir -p $$(@D)
	@echo "  CC  $(1) (main)"
	@$$(CC) $$(CFLAGS) $$(REDIRECT) -D$$(app-$(1)-entry)=app_main -Daux_lv_app_run=preview_app_run -MMD -c $$< -o $$@

$(OUT)/apps/$(1)/preview.o: $(TOP)/utils/ui-preview/preview.c
	@mkdir -p $$(@D)
	@echo "  CC  preview ($(1))"
	@$$(CC) $$(CFLAGS) -O2 '-DPREVIEW_APP_NAME="$(1)"' -MMD -c $$< -o $$@

$(OUT)/preview-$(1): $(OUT)/apps/$(1)/preview.o $(OUT)/apps/$(1)/main.o \
		$$(call obj,$$(app-$(1)-sources)) $$(common-objs) | $(OUT)/root.stamp
	@echo "  LD  $$@"
	@$$(CC) $$(LDFLAGS) -o $$@ $$(filter %.o,$$^) $$(LDLIBS)
endef
$(foreach app,$(APPS),$(eval $(call app-rules,$(app))))

all: $(addprefix $(OUT)/preview-,$(APPS))

run: $(OUT)/preview-$(APP)
	$(OUT)/preview-$(APP) $(ARGS)

clean:
	rm -rf $(OUT)

.PHONY: all run clean
-include $(shell find $(OUT) -name '*.d' 2>/dev/null)
