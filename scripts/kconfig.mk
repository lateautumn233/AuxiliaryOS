# SPDX-License-Identifier: LGPL-3.0-or-later
kconfig-dir := $(TOPDIR)/scripts/kconfig
kconfig-out := $(O)/scripts/kconfig
kconfig-inputs := $(shell find $(TOPDIR)/kernel -name Kconfig) $(TOPDIR)/Kconfig \
	$(TOPDIR)/user/script/Kconfig
kconfig-common := confdata expr menu preprocess symbol util
kconfig-objects := $(addprefix $(kconfig-out)/,$(addsuffix .o,$(kconfig-common))) \
	$(kconfig-out)/lexer.lex.o $(kconfig-out)/parser.tab.o
kconfig-flags = -std=gnu11 -D_GNU_SOURCE -I$(TOPDIR)/scripts/include \
	-I$(kconfig-dir) -I$(kconfig-out)
export srctree := $(TOPDIR)
export KCONFIG_CONFIG := $(O)/.config
export KCONFIG_AUTOCONFIG := $(O)/include/config/auto.conf
export KCONFIG_AUTOHEADER := $(O)/include/generated/autoconf.h
export KCONFIG_RUSTCCFG := $(O)/include/generated/rustc_cfg

config-goals := defconfig full_defconfig qemu_defconfig x86_64_defconfig minimal_defconfig modules_defconfig \
	module-selftest_defconfig sdm660_defconfig sdm845_defconfig sm8550_defconfig sm8750_defconfig warsaw_windows_defconfig \
	sm8850_defconfig sc8280xp_defconfig msm8916_defconfig qcs8750_defconfig riscv64_defconfig \
	riscv32_defconfig menuconfig olddefconfig oldconfig savedefconfig allnoconfig allyesconfig clean \
	toolchain-versions toolchain-check compiler-policy
ifneq ($(filter $(config-goals),$(MAKECMDGOALS)),)
ifneq ($(filter-out $(config-goals),$(MAKECMDGOALS)),)
$(error configuration goals must be run in a separate make invocation)
endif
endif

$(kconfig-out)/parser.tab.c $(kconfig-out)/parser.tab.h &: $(kconfig-dir)/parser.y
	@mkdir -p $(kconfig-out)
	bison -t --defines=$(kconfig-out)/parser.tab.h -o $(kconfig-out)/parser.tab.c $<

$(kconfig-out)/lexer.lex.c: $(kconfig-dir)/lexer.l $(kconfig-out)/parser.tab.h
	flex -o $@ $<

$(kconfig-out)/%.o: $(kconfig-dir)/%.c $(wildcard $(kconfig-dir)/*.h) \
	$(wildcard $(TOPDIR)/scripts/include/*.h)
	@mkdir -p $(@D)
	$(HOSTCC) $(kconfig-flags) -c $< -o $@

$(kconfig-out)/%.o: $(kconfig-out)/%.c
	$(HOSTCC) $(kconfig-flags) -c $< -o $@

$(kconfig-out)/conf: $(kconfig-out)/conf.o $(kconfig-objects)
	$(HOSTCC) $^ -o $@

$(kconfig-out)/mconf-cflags $(kconfig-out)/mconf-libs &: $(kconfig-dir)/mconf-cfg.sh
	@mkdir -p $(kconfig-out)
	HOSTCC='$(HOSTCC)' HOSTPKG_CONFIG=pkg-config sh $< \
		$(kconfig-out)/mconf-cflags $(kconfig-out)/mconf-libs

kconfig-dialog := checklist inputbox menubox textbox util yesno
kconfig-menu := $(kconfig-out)/mconf.o $(kconfig-out)/mnconf-common.o \
	$(addprefix $(kconfig-out)/lxdialog/,$(addsuffix .o,$(kconfig-dialog)))
$(kconfig-menu): $(kconfig-out)/mconf-cflags
$(kconfig-out)/mconf.o $(addprefix $(kconfig-out)/lxdialog/,$(addsuffix .o,$(kconfig-dialog))): private kconfig-flags += $(shell cat $(kconfig-out)/mconf-cflags)
$(kconfig-out)/mconf: $(kconfig-menu) $(kconfig-objects) $(kconfig-out)/mconf-libs
	$(HOSTCC) $(filter %.o,$^) $$(cat $(kconfig-out)/mconf-libs) -o $@

.PHONY: defconfig full_defconfig qemu_defconfig minimal_defconfig modules_defconfig \
	module-selftest_defconfig sdm660_defconfig sdm845_defconfig sm8550_defconfig sm8750_defconfig warsaw_windows_defconfig \
	sm8850_defconfig sc8280xp_defconfig msm8916_defconfig qcs8750_defconfig riscv64_defconfig \
	riscv32_defconfig menuconfig toolchain-versions toolchain-check compiler-policy \
	olddefconfig oldconfig savedefconfig allnoconfig allyesconfig
defconfig full_defconfig: $(kconfig-out)/conf
	$< --defconfig=$(TOPDIR)/configs/full_defconfig $(TOPDIR)/Kconfig

qemu_defconfig x86_64_defconfig minimal_defconfig modules_defconfig module-selftest_defconfig \
sdm660_defconfig sdm845_defconfig sm8550_defconfig sm8750_defconfig warsaw_windows_defconfig sm8850_defconfig \
sc8280xp_defconfig msm8916_defconfig qcs8750_defconfig riscv64_defconfig riscv32_defconfig: $(kconfig-out)/conf
	$< --defconfig=$(TOPDIR)/configs/$@ $(TOPDIR)/Kconfig

olddefconfig oldconfig allnoconfig allyesconfig: $(kconfig-out)/conf
	$< --$@ $(TOPDIR)/Kconfig

savedefconfig: $(kconfig-out)/conf
	$< --savedefconfig=$(O)/defconfig $(TOPDIR)/Kconfig

menuconfig: $(kconfig-out)/mconf
	$< $(TOPDIR)/Kconfig

$(O)/.config: | $(kconfig-out)/conf
	$(kconfig-out)/conf --defconfig=$(TOPDIR)/configs/full_defconfig $(TOPDIR)/Kconfig

$(KCONFIG_AUTOCONFIG): $(O)/.config $(kconfig-inputs) $(kconfig-out)/conf
	$(kconfig-out)/conf --olddefconfig $(TOPDIR)/Kconfig
	$(kconfig-out)/conf --syncconfig $(TOPDIR)/Kconfig

$(KCONFIG_AUTOHEADER): $(KCONFIG_AUTOCONFIG)
	@test -f $@ || $(kconfig-out)/conf --syncconfig $(TOPDIR)/Kconfig

ifeq ($(filter-out $(config-goals),$(MAKECMDGOALS)),)
ifneq ($(MAKECMDGOALS),)
skip-config := y
endif
endif
ifneq ($(skip-config),y)
autoconfig := $(KCONFIG_AUTOCONFIG)
include $(KCONFIG_AUTOCONFIG)
-include $(KCONFIG_AUTOCONFIG).cmd
endif

.PHONY: FORCE
FORCE:
