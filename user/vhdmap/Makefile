# vhdmap: map a VHDX on an f2fs volume to a device mapper disk (kexec-win).
# The f2fs/VHDX reader is ~/winf2fs core/ + boot/bootdisk.c, compiled in unchanged.
WINF2FS ?= $(HOME)/winf2fs
target-flags-user-vhdmap += -I$(WINF2FS)/core -I$(WINF2FS)/boot -Wno-unused-parameter -Wno-sign-compare
target-user-vhdmap += $(O)/user/vhdmap/main.c.o
target-user-vhdmap += $(O)/user/vhdmap/f2fs-core.c.o
target-user-vhdmap += $(O)/user/vhdmap/f2fs-crypt.c.o
target-user-vhdmap += $(O)/user/vhdmap/bootdisk.c.o

$(O)/user/vhdmap.elf: $(target-user-vhdmap)
