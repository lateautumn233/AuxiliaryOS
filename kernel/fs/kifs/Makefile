TEST_FIXTURES ?=
kifs-programs := adb-shell-guard esysmgr auxfs auxinstall busmgr confd logd pkgd apphost bootd ktools nettools desktopd \
	calculator calendar log-viewer file-manager text-editor image-viewer \
	terminal mount-manager settings confmgr bootmenu \
	abootimg acpi boot-linux uefi-dxe-load bootctrl clipboard pointer-test emulated-input \
	system-monitor regedit registry-editor boot-config toolbox partmgr \
	ldso scriptd confctl mediactl vmmgrd vhdmap
USERDATA_RESIZE ?=
ifeq ($(USERDATA_RESIZE),1)
kifs-programs += userdata-resize
target-flags-kernel-fs-kifs += -DKIFS_USERDATA_RESIZE
endif
kifs-libraries := libc libcoro libconf libcompress libimage libauxmedia libauxmedia-gst liblvgl libgui libmxml libmime libtsm libyaml libcjson \
	libnotification libhivex libbcdedit libinstall libgpt libbootctrl libpartmgr libscript libguiscript
kifs-units := confd auxinstall sshd logd syslog getty bootmgrd pkgd portald desktop-tasks wallpaperd live-wallpaperd bluetoothd desktop-session netd ntpd dropbox dropbox-storage-ready \
	dhcpd dnsd dnsd-socket modemd app-registry httpd vmmgrd bootctrl vhdmap
kifs-units += emulated-input
kifs-test-units := role-probe test-role-service test-role-admin test-role-userns \
	test-role-admin-drop test-role-untrusted test-role-pending-admin-drop \
	test-role-accessibility test-role-accessibility-other \
	test-role-missing-user \
	apphost-input-test \
	test-client-death-two test-client-death \
	emulated-input-test \
	ktest-run desktop-session-test handheld-shell-smoke-wm handheld-shell-smoke-desktop \
	handheld-shell-smoke-mobile handheld-shell-smoke-handheld \
	test-role-app-events test-role-no-app-events test-role-app-events-hold
kifs-test-programs := role-probe role-probe-other ktests
kifs-test-programs += emulated-input-selftest
ifeq ($(TEST_PROVIDERS),1)
kifs-programs += test-provider
kifs-units += test-provider-display test-provider-topology test-provider-policy test-provider-input
kifs-units += test-reservation-conflict
target-flags-kernel-fs-kifs += -DKIFS_TEST_PROVIDERS
endif
kifs-desktop-files := $(foreach program,$(kifs-programs),\
	$(wildcard $(TOPDIR)/user/$(program)/$(program).desktop))
kifs-icon-files := $(filter-out $(TOPDIR)/data/icons/touch-test.svg \
	$(TOPDIR)/data/icons/screen-test.svg $(TOPDIR)/data/icons/lvgl-benchmark.svg,\
	$(wildcard $(TOPDIR)/data/icons/*.svg))
kifs-options-stamp := $(O)/.kifs-options
kifs-manifest := $(O)/kifs.manifest
$(kifs-options-stamp): .FORCE
	@mkdir -p $(@D)
	@printf '%s\n' 'ADB_KEYS=$(ADB_KEYS)' 'TEST_FIXTURES=$(TEST_FIXTURES)' \
		'TEST_PROVIDERS=$(TEST_PROVIDERS)' > $@.new
	@printf '%s\n' 'MAC_POLICY_PUBLIC_KEY=$(MAC_POLICY_PUBLIC_KEY)' >> $@.new
	@printf '%s\n' 'MAC_POLICY_TEST_KEY=$(MAC_POLICY_TEST_KEY)' >> $@.new
	@if [ -f $@ ]&&cmp -s $@.new $@;then rm -f $@.new;else mv -f $@.new $@;fi
ifneq ($(strip $(ADB_KEYS)),)
kifs-adb-keys := $(O)/kifs-adb-keys
$(kifs-adb-keys): $(ADB_KEYS) $(TOPDIR)/utils/validate-adb-keys.py $(kifs-options-stamp)
	@python3 $(TOPDIR)/utils/validate-adb-keys.py "$(ADB_KEYS)"
	@install -m 0600 "$(ADB_KEYS)" "$@"
target-flags-kernel-fs-kifs += -DKIFS_ADB_KEYS
endif
$(O)/kernel/fs/kifs/kifs.c.o $(O)/kernel/fs/kifs/builtin.S.o \
	$(O)/kernel/fs/kifs/kifs-source-builtin.c.o \
	$(O)/kernel/fs/kifs/kifs-source-cpio.c.o: $(kifs-options-stamp)
ifeq ($(CONFIG_FUSE_FS),y)
kifs-libraries += libfuse3
endif
ifeq ($(CONFIG_MODULES),y)
kifs-units += modules
endif
kifs-user-files := \
	$(TOPDIR)/data/security/system-packages $(TOPDIR)/data/security/permissions \
	$(TOPDIR)/data/security/permission-groups $(TOPDIR)/data/security/privapp-permissions \
	$(O)/security/policy.bin \
	$(kifs-adb-keys) \
	$(kifs-desktop-files) $(kifs-icon-files) \
	$(addprefix $(O)/user/,$(addsuffix .stripped.elf,$(kifs-programs))) \
	$(addprefix $(O)/user/,$(addsuffix .stripped.so,$(kifs-libraries))) \
	$(addprefix $(TOPDIR)/user/esysmgr/units/,$(addsuffix .yaml,$(kifs-units))) \
	$(TOPDIR)/libs/mbedtls/cacert.pem \
	$(TOPDIR)/user/confd/defaults/desktop.conf \
	$(TOPDIR)/user/confd/defaults/network.conf \
	$(TOPDIR)/user/confd/defaults/httpd.yaml $(TOPDIR)/user/sshd/sshd.conf
ifeq ($(TEST_FIXTURES),1)
kifs-user-files += $(addprefix $(TOPDIR)/user/esysmgr/units/,$(addsuffix .yaml,$(kifs-test-units)))
kifs-user-files += $(addprefix $(O)/user/,$(addsuffix .stripped.elf,$(kifs-test-programs)))
kifs-user-files += $(O)/user/ktests.stripped.elf
kifs-user-files += $(TOPDIR)/tests/extpkg/fixtures/hello-world-permissions.zip
kifs-user-files += $(TOPDIR)/tests/extpkg/fixtures/permission-signer.pem
kifs-user-files += $(TOPDIR)/tests/extpkg/fixtures/telegram-bot.zip
kifs-user-files += $(TOPDIR)/tests/extpkg/fixtures/telegram-bot-noperm.zip
kifs-user-files += $(TOPDIR)/tests/extpkg/fixtures/telegram-bot-nogrant.zip
kifs-user-files += $(TOPDIR)/tests/extpkg/fixtures/telegram-bot.pem
kifs-user-files += $(TOPDIR)/tests/extpkg/fixtures/telegram-mock-tls.pem
endif
$(O)/kernel/fs/kifs/builtin.S.o: $(TOPDIR)/kernel/fs/kifs/Makefile \
	$(if $(filter y,$(CONFIG_KIFS_BUILTIN)),$(kifs-user-files))
target-flags-kernel-fs-kifs += -DOUTDIR=$(O) -DUNITDIR=$(TOPDIR)/user/esysmgr/units -DSRCDIR=$(TOPDIR)
ifeq ($(TEST_FIXTURES),1)
target-flags-kernel-fs-kifs += -DKIFS_TEST_CONTENTS
target-flags-kernel-fs-kifs += -DKIFS_PKG_FIXTURES
endif
target-kernel-fs-kifs += $(O)/kernel/fs/kifs/builtin.S.o
target-kernel-fs-kifs += $(O)/kernel/fs/kifs/kifs.c.o
target-kernel-fs-kifs += $(O)/kernel/fs/kifs/kifs-source-builtin.c.o
target-kernel-fs-kifs += $(O)/kernel/fs/kifs/kifs-source-cpio.c.o
$(O)/kernel/fs/kifs/builtin.a: $(target-kernel-fs-kifs)
target-kernel-fs += $(O)/kernel/fs/kifs/builtin.a

kifs-manifest-flags := -DKIFS_MANIFEST -DOUTDIR=$(O) \
	-DUNITDIR=$(TOPDIR)/user/esysmgr/units -DSRCDIR=$(TOPDIR)
ifneq ($(strip $(MAC_POLICY_PUBLIC_KEY)),)
$(O)/security/policy.pub: $(MAC_POLICY_PUBLIC_KEY)
	@mkdir -p $(@D)
	@test "$$(stat -c %s "$<")" = 32
	@install -m 0644 "$<" "$@"
kifs-user-files += $(O)/security/policy.pub
$(O)/kernel/fs/kifs/builtin.S.o: $(O)/security/policy.pub
target-flags-kernel-fs-kifs += -DKIFS_MAC_KEY
kifs-manifest-flags += -DKIFS_MAC_KEY
endif
ifneq ($(filter userdata-resize,$(kifs-programs)),)
kifs-manifest-flags += -DKIFS_USERDATA_RESIZE
endif
ifeq ($(TEST_PROVIDERS),1)
kifs-manifest-flags += -DKIFS_TEST_PROVIDERS
endif
ifeq ($(TEST_FIXTURES),1)
kifs-manifest-flags += -DKIFS_TEST_CONTENTS
kifs-manifest-flags += -DKIFS_PKG_FIXTURES
endif
ifneq ($(strip $(ADB_KEYS)),)
kifs-manifest-flags += -DKIFS_ADB_KEYS
endif
$(kifs-manifest): $(TOPDIR)/kernel/fs/kifs/contents.h \
		$(TOPDIR)/kernel/fs/kifs/contents-test.h \
		$(TOPDIR)/kernel/fs/kifs/kifs-manifest.h $(kifs-options-stamp)
	@mkdir -p $(@D)
	@echo "  CPP     $$(realpath --relative-to=$(O) $@)"
	@$(CPP) -P $(default-incs) $(default-ccflags) $(kifs-manifest-flags) \
		-x c -include $(TOPDIR)/kernel/fs/kifs/kifs-manifest.h \
		/dev/null -o $@

.PHONY: check-kifs-production
check-kifs-production: $(kifs-manifest)
	@python3 -B $(TOPDIR)/utils/check-kifs-production.py $(kifs-manifest)

ifeq ($(filter 1,$(TEST_FIXTURES) $(TEST_PROVIDERS)),)
$(O)/.kifs-production-check: $(kifs-manifest) $(TOPDIR)/utils/check-kifs-production.py
	@python3 -B $(TOPDIR)/utils/check-kifs-production.py $(kifs-manifest)
	@touch $@
$(O)/kernel/fs/kifs/builtin.S.o: $(O)/.kifs-production-check
endif

ifeq ($(CONFIG_KIFS_BUILTIN),y)
kifs-userspace-deps :=
else
kifs-userspace-deps := $(kifs-manifest) $(kifs-user-files)
endif
