user-exec-deps := $(O)/user/libc.so $(O)/user/start.c.o
USERDATA_RESIZE ?=
ifeq ($(USERDATA_RESIZE),1)
include $(TOPDIR)/user/userdata-resize/Makefile
endif
include $(TOPDIR)/user/libc/Makefile
include $(TOPDIR)/user/adb-shell-guard/Makefile
include $(TOPDIR)/user/libcoro/Makefile
include $(TOPDIR)/user/libconf/Makefile
include $(TOPDIR)/user/libhttp/Makefile
include $(TOPDIR)/user/libfuse/Makefile
include $(TOPDIR)/user/auxfs/Makefile
include $(TOPDIR)/user/libcompress/Makefile
include $(TOPDIR)/user/libimage/Makefile
include $(TOPDIR)/user/libauxmedia/Makefile
include $(TOPDIR)/user/libauxmedia-gst/Makefile
include $(TOPDIR)/user/libmath/Makefile
include $(TOPDIR)/user/libboot-fdt/Makefile
include $(TOPDIR)/user/libpartmgr/Makefile
include $(TOPDIR)/user/partmgr/Makefile
include $(TOPDIR)/user/libauxinstall/Makefile
include $(TOPDIR)/user/auxinstall/Makefile
include $(TOPDIR)/user/libauxslot/Makefile
include $(TOPDIR)/user/libbcdedit/Makefile
include $(TOPDIR)/user/libinstall/Makefile
include $(TOPDIR)/user/libgpt/Makefile
include $(TOPDIR)/user/bootctrl/Makefile
include $(TOPDIR)/user/confd/Makefile
include $(TOPDIR)/user/sshd/Makefile
include $(TOPDIR)/user/ldso/Makefile
include $(TOPDIR)/user/libmime/Makefile
include $(TOPDIR)/user/gui/Makefile
include $(TOPDIR)/user/app-launcher/Makefile
include $(TOPDIR)/user/calculator/Makefile
include $(TOPDIR)/user/console-scrollback-input/Makefile
include $(TOPDIR)/user/calendar/Makefile
include $(TOPDIR)/user/log-viewer/Makefile
include $(TOPDIR)/user/touch-test/Makefile
include $(TOPDIR)/user/screen-test/Makefile
include $(TOPDIR)/user/gfx2d-scene/Makefile
include $(TOPDIR)/user/display-refresh-test/Makefile
include $(TOPDIR)/user/test-provider/Makefile
include $(TOPDIR)/user/terminal/Makefile
include $(TOPDIR)/user/settings/Makefile
include $(TOPDIR)/user/confmgr/Makefile
include $(TOPDIR)/user/bootmenu/Makefile
include $(TOPDIR)/user/boot-linux/Makefile
include $(TOPDIR)/user/bootmgrd/Makefile
include $(TOPDIR)/user/bluetoothd/Makefile
include $(TOPDIR)/user/system-monitor/Makefile
include $(TOPDIR)/user/file-manager/Makefile
include $(TOPDIR)/user/text-editor/Makefile
include $(TOPDIR)/user/image-viewer/Makefile
include $(TOPDIR)/user/mount-manager/Makefile
include $(TOPDIR)/user/abootimg/Makefile
include $(TOPDIR)/user/acpi/Makefile
include $(TOPDIR)/user/uefi-dxe-load/Makefile
include $(TOPDIR)/user/clipboard/Makefile
include $(TOPDIR)/user/pointer-test/Makefile
include $(TOPDIR)/user/emulated-input/Makefile
include $(TOPDIR)/user/lvgl-benchmark/Makefile
include $(TOPDIR)/user/desktop-shell/Makefile
include $(TOPDIR)/user/window-manager/Makefile
include $(TOPDIR)/user/desktop-session/Makefile
include $(TOPDIR)/user/notification/Makefile
include $(TOPDIR)/user/portal/Makefile
include $(TOPDIR)/user/imaged/Makefile
include $(TOPDIR)/user/wallpaperd/Makefile
include $(TOPDIR)/user/assistive/Makefile
include $(TOPDIR)/user/esysmgr/Makefile
include $(TOPDIR)/user/logd/Makefile
include $(TOPDIR)/user/busctl/Makefile
include $(TOPDIR)/user/devctl/Makefile
include $(TOPDIR)/user/busmgr/Makefile
include $(TOPDIR)/user/script/Makefile
include $(TOPDIR)/user/pkgd/Makefile
include $(TOPDIR)/user/apphost/Makefile
include $(TOPDIR)/user/xml-demo/Makefile
include $(TOPDIR)/user/wifi-test/Makefile
include $(TOPDIR)/user/fastrpc-hw-test/Makefile
include $(TOPDIR)/user/smbiosctl/Makefile
include $(TOPDIR)/user/ktest/Makefile
include $(TOPDIR)/user/ktools/Makefile
include $(TOPDIR)/user/mediactl/Makefile
include $(TOPDIR)/user/kexec-test/Makefile
include $(TOPDIR)/user/kvm-test/Makefile
include $(TOPDIR)/user/kvm-linux-test/Makefile
include $(TOPDIR)/user/vmmgrd/Makefile
include $(TOPDIR)/user/virt-vmm/Makefile
include $(TOPDIR)/user/vm-host/Makefile
include $(TOPDIR)/user/efi/Makefile
include $(TOPDIR)/user/perf/Makefile
include $(TOPDIR)/user/iperf3/Makefile
include $(TOPDIR)/user/tcp-mass-stress/Makefile
include $(TOPDIR)/user/nettools/Makefile
ifeq ($(CONFIG_SELFTEST),y)
include $(TOPDIR)/user/nettools/tests/Makefile
endif
include $(TOPDIR)/user/ipcbus-bench/Makefile
include $(TOPDIR)/user/fsbench/Makefile
include $(TOPDIR)/user/ipcbus-stress/Makefile
include $(TOPDIR)/user/sh/Makefile
include $(TOPDIR)/user/toolbox/Makefile
ifeq ($(CONFIG_SELFTEST),y)
include $(TOPDIR)/user/role-probe/Makefile
endif
include $(TOPDIR)/user/bcdedit/Makefile
include $(TOPDIR)/user/regedit/Makefile
include $(TOPDIR)/user/vhdmap/Makefile
include $(TOPDIR)/user/registry-editor/Makefile
include $(TOPDIR)/user/boot-config/Makefile
include $(TOPDIR)/user/livewallpaperd/Makefile
include $(TOPDIR)/user/desktopd/Makefile
include $(TOPDIR)/user/bootd/Makefile
target-user += $(O)/user/start.c.o

# Each program translates its text in its own gettext domain, named after its
# directory: user/DOMAIN/po/LANG.po becomes $(O)/locale/LANG/LC_MESSAGES/DOMAIN.mo.
user-po-files := $(sort $(wildcard $(TOPDIR)/user/*/po/*.po))
user-po-domain = $(notdir $(patsubst %/po/,%,$(dir $(1))))
user-mo-files := $(foreach po,$(user-po-files),$(O)/locale/$(basename $(notdir $(po)))/LC_MESSAGES/$(call user-po-domain,$(po)).mo)
define user-po-rule
$(O)/locale/$(2)/LC_MESSAGES/$(1).mo: $(TOPDIR)/user/$(1)/po/$(2).po
	@mkdir -p $$(dir $$@)
	@echo "  MSGFMT  $$(realpath --relative-to=$(O) $$@)"
	@msgfmt --check -o $$@ $$<
endef
$(foreach po,$(user-po-files),$(eval $(call user-po-rule,$(call user-po-domain,$(po)),$(basename $(notdir $(po))))))
target-user += $(user-mo-files)

# Takes every marked string from a domain's sources into its po files, keeping their translations.
po-update:
	@for po in $(user-po-files);do \
		dir=$$(dirname $$(dirname $$po));domain=$$(basename $$dir); \
		(cd $(TOPDIR) && xgettext --language=C --from-code=UTF-8 --keyword=_ --keyword=N_ \
			--add-comments=TRANSLATORS: --add-location=file --sort-by-file --no-wrap \
			--package-name=$$domain -o $(O)/$$domain.pot $$(ls user/$$domain/*.c)) && \
		msgmerge --quiet --update --backup=none --no-wrap --no-fuzzy-matching $$po $(O)/$$domain.pot && \
		echo "  MSGMERGE $$(realpath --relative-to=$(TOPDIR) $$po)"; \
	done
.PHONY: po-update
target-flags-user += -DUSER -fPIC
# Keep GCC PIC codegen; x86_64 already has the flag in its default flags.
ifneq ($(ARCH),x86_64)
target-flags-user += $(call gcc-only,-fno-plt)
endif
user: $(target-user)
.PHONY: user

# Dynamic PIE apps need CRT + libc.so. ld.so is a separate static image.
user-dynamic-deps := $(O)/user/start.c.o $(O)/user/libc.so

user-dyn-ldflags := \
	-Wl,--no-undefined \
	-Wl,--allow-shlib-undefined \
	-Wl,-rpath-link,$(O)/user \
	-pie \
	-Wl,-dynamic-linker,/lib/ld.so \
	-Wl,--hash-style=sysv \
	$(user-exec-ldflags)
ifneq ($(filter riscv64 riscv32,$(ARCH)),)
user-dyn-ldflags += -rdynamic
endif

# Bind functions locally while keeping data preemptible for copy relocations.
user-so-ldflags := \
	-shared -fPIC \
	-Wl,-shared \
	-Wl,-Bdynamic \
	-Wl,--hash-style=sysv \
	-Wl,-Bsymbolic-functions \
	-Wl,--no-undefined
ifneq ($(filter riscv64 riscv32,$(ARCH)),)
user-so-ldflags += $(call clang-only,-fno-lto)
endif

ifeq ($(ARCH),arm)
ifneq ($(filter riscv64 riscv32,$(ARCH)),)
user-exec-ldflags += -Wl,--image-base=0x10000
else
user-exec-ldflags += -Wl,-Ttext-segment=0x10000
endif
endif
ifneq ($(filter riscv64 riscv32,$(ARCH)),)
ifeq ($(cc-family),clang)
user-exec-ldflags += -Wl,--image-base=0x10000
else
user-exec-ldflags += -Wl,-Ttext-segment=0x10000
endif
endif

# Shared library link (libc.so, liblvgl.so, libgui.so).
$(O)/user/%.so:
	@mkdir -p $$(dirname $@)
	@echo "  CCLD    $$(realpath --relative-to=$(O) $@)"
	@FLAGS="$(foreach var,$(shell $(O)/utils/print-folder $@),$(target-flags-$(var)))";\
	$(CCLD) \
		$(default-ccflags) \
		$(default-cflags) \
		$(user-so-ldflags) \
		-Wl,-Bdynamic \
		$${FLAGS} \
		-Wl,--whole-archive \
		$(sort $(filter-out $(O)/user/libc.so,$(filter-out %.so,$^))) \
		-Wl,--no-whole-archive \
		$(foreach so,$(filter-out $(O)/user/libc.so,$(filter %.so,$^)),-L$(dir $(so)) $(patsubst lib%.so,-l%,$(notdir $(so)))) \
		$(if $(filter $(O)/user/libc.so,$^),$(O)/user/libc.so) \
		$(default-libs) \
		-o $@

# Dynamic executable (not used for ldso.elf — that has an explicit static rule).
$(O)/user/%.elf: $(user-dynamic-deps)
	@mkdir -p $$(dirname $@)
	@echo "  CCLD    $$(realpath --relative-to=$(O) $@)"
	@FLAGS="$(foreach var,$(shell $(O)/utils/print-folder $@),$(target-flags-$(var)))";\
	$(CCLD) \
		$(default-ccflags) \
		$(default-cflags) \
		$(user-dyn-ldflags) \
		-Wl,-Bdynamic \
		$${FLAGS} \
		-Wl,-e,user_start \
		$(sort $(filter-out %.a,$(filter-out $(O)/user/libc.so,$(filter-out %.so,$^)))) \
	-Wl,--start-group \
	$(sort $(filter %.a,$^)) \
	-Wl,--end-group \
		-L$(O)/user -Wl,--rpath-link,$(O)/user \
		$(foreach so,$(filter-out $(O)/user/libc.so,$(filter $(O)/user/lib%.so,$^)),$(patsubst $(O)/user/lib%.so,-l%,$(so))) \
		$(if $(filter $(O)/user/libc.so,$^),$(O)/user/libc.so) \
		$(default-libs) \
		-o $@

$(O)/user/%.stripped.elf: $(O)/user/%.elf
	@echo "  STRIP   $$(realpath --relative-to=$(O) $@)"
	@$(STRIP) -o $@ $<

$(O)/user/%.stripped.so: $(O)/user/%.so
	@echo "  STRIP   $$(realpath --relative-to=$(O) $@)"
	@$(STRIP) -o $@ $<
include $(TOPDIR)/user/crypto-test/Makefile
include $(TOPDIR)/user/compress-test/Makefile
