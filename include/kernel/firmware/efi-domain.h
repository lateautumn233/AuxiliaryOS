/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef KERNEL_FIRMWARE_EFI_DOMAIN_H
#define KERNEL_FIRMWARE_EFI_DOMAIN_H

#include<stdint.h>
#include<stddef.h>
#include<efi/efi_types.h>
#include<efi/efi_status.h>

typedef struct efi_domain efi_domain;
struct mm_struct;

typedef enum efi_execution_level{
	EFI_EXECUTION_AUTO,
	EFI_EXECUTION_EL0,
	/* A virtual CPU under the kernel's own EL2. */
	EFI_EXECUTION_EL1,
	/* The firmware runs natively at EL1 on CPU0, sharing the kernel's
	 * exception level: it owns that CPU's MMU and vectors, and enters the
	 * kernel through its firmware context's exceptions. Trusted code only. */
	EFI_EXECUTION_NATIVE,
}efi_execution_level;

/* Both run firmware at EL1 with its own system registers and stubs that
 * leave through an exception instead of an EL0 trap. */
static inline bool efi_execution_el1(efi_execution_level level){
	return level==EFI_EXECUTION_EL1||level==EFI_EXECUTION_NATIVE;
}

typedef enum efi_domain_state{
	EFI_DOMAIN_LIVE,
	EFI_DOMAIN_DYING,
	EFI_DOMAIN_DEAD,
}efi_domain_state;

typedef enum efi_handoff_mode{
	EFI_HANDOFF_KEXEC,
	EFI_HANDOFF_VM,
}efi_handoff_mode;

/* ExitBootServices is serialized across callers in one execution domain.
 * A later failure before commit restores BOOT_SERVICES and its Runtime.
 */
typedef enum efi_domain_runtime_phase{
	EFI_DOMAIN_BOOT_SERVICES,
	EFI_DOMAIN_EXITING,
	EFI_DOMAIN_RUNTIME,
}efi_domain_runtime_phase;

typedef struct efi_domain_info{
	uint64_t id;
	uint64_t generation;
	efi_domain_state state;
	efi_execution_level execution;
	efi_handoff_mode handoff;
	/* Primary arena base; pages/free_pages count all allocation arenas. */
	uintn_t physical_start;
	size_t pages;
	size_t free_pages;
	uint64_t memory_generation;
	efi_domain_runtime_phase runtime_phase;
}efi_domain_info;

/* Conventional capacity remains reserved until Runtime teardown; active
 * allocations, rather than capacity growth, determine outstanding ownership. */
static inline size_t efi_domain_info_used_pages(const efi_domain_info*info){
	return info->pages-info->free_pages;
}

extern efi_domain*efi_domain_create(unsigned reserve_order,efi_execution_level execution);
extern efi_domain*efi_domain_create_handoff(
	unsigned reserve_order,efi_execution_level execution,efi_handoff_mode handoff,uint64_t timeout_ms
);
extern efi_domain*efi_domain_create_media(unsigned reserve_order,efi_execution_level execution,efi_handoff_mode handoff,uint64_t timeout_ms,const char*boot_disk);
extern efi_domain*efi_domain_default_get(void);
extern efi_domain*efi_domain_find_get(uint64_t id);
extern efi_domain*efi_domain_ref(efi_domain*domain);
extern void efi_domain_unref(efi_domain*domain);
extern int efi_domain_destroy(efi_domain*domain);
extern int efi_domain_terminate(efi_domain*domain);
extern int efi_domain_query(efi_domain*domain,efi_domain_info*info);
extern bool efi_domain_runtime_phase_enter(
	efi_domain*domain,efi_domain_runtime_phase expected,efi_domain_runtime_phase next
);
extern void efi_domain_runtime_phase_restore(efi_domain*domain,efi_domain_runtime_phase previous);
extern size_t efi_domain_list_get(efi_domain**domains,size_t capacity,uint64_t cursor,uint64_t*next);
extern struct mm_struct*efi_domain_mm_get(efi_domain*domain);
extern efi_status efi_domain_allocate_pages(efi_domain*domain,efi_allocate_type allocation,efi_memory_type type,size_t pages,uintn_t*address);
extern efi_status efi_domain_free_pages(efi_domain*domain,uintn_t address,size_t pages);
extern efi_status efi_domain_allocate_pool(efi_domain*domain,efi_memory_type type,size_t size,uintn_t*address);
extern efi_status efi_domain_free_pool(efi_domain*domain,uintn_t address);
/* Validates the original AllocatePool base and returns its complete owned extent. */
extern efi_status efi_domain_pool_extent(efi_domain*domain,uintn_t address,size_t*size);
extern efi_status efi_domain_allocate_owned(efi_domain*domain,efi_memory_type type,size_t pages,uint32_t prot,uintn_t*address);
/* PE images retain one explicit Code allocation in GetMemoryMap; per-section
 * PTE permissions remain independent and do not split its allocation type. */
extern efi_status efi_domain_allocate_image(efi_domain*domain,efi_memory_type type,size_t pages,uintn_t*address);
extern efi_status efi_domain_free_owned(efi_domain*domain,uintn_t address,size_t pages);
extern efi_status efi_domain_protect_owned(efi_domain*domain,uintn_t address,size_t pages,efi_memory_type type,uint32_t prot);
/* Ordered allocation-arena overlay; GetMemoryMap reports the whole machine. */
extern efi_status efi_domain_memory_snapshot(efi_domain*domain,efi_memory_descriptor*map,size_t*count,uint64_t*generation);
extern efi_status efi_domain_runtime_memory_snapshot_locked(
	efi_domain*domain,efi_memory_descriptor*map,size_t*count,uint64_t*generation
);
typedef int(*efi_memory_map_emit)(const efi_memory_descriptor*descriptor,size_t index,void*data);
/*
 * What a loader's GetMemoryMap shows of a descriptor. Like EDK2, which clears
 * the access bits of every descriptor, it never reports RO/RP/XP: the map
 * describes memory, not page permissions, and free and allocated memory look
 * alike. The current protection is in the Memory Attributes Table and in
 * EFI_MEMORY_ATTRIBUTE_PROTOCOL.GetMemoryAttributes. Handoff and kexec
 * consumers of efi_domain_walk_memory_map keep the real protection.
 */
extern void efi_memory_descriptor_loader_view(efi_memory_descriptor*descriptor);
extern efi_status efi_domain_walk_memory_map(efi_domain*domain,efi_memory_map_emit emit,void*data,size_t*count,uintn_t*key);
/* True while a MapKey from the walk above still describes the memory map. */
extern bool efi_domain_map_key_current(efi_domain*domain,uintn_t key);
extern efi_status efi_domain_get_memory_map(efi_domain*domain,efi_memory_descriptor*map,size_t*count,uintn_t*key);
/*
 * Device registers a native loader may drive itself, such as a debug port
 * the host has handed over: [base,base+size), rounded out to pages, is mapped
 * identity as Device memory in the Runtime's firmware translation, after any
 * running firmware has stopped. Mapping a window already present succeeds;
 * EINVAL past the translation's physical range, EPERM over RAM, kernel,
 * firmware or reserved memory, EBUSY if it partly overlaps another window,
 * ENOSPC when no window is free, ENODEV before the Runtime can run firmware,
 * ENOTSUP where no firmware translation exists. Unmapping takes the exact
 * range that was mapped (ENOENT otherwise).
 */
extern int efi_domain_map_device(efi_domain*domain,uint64_t base,uint64_t size);
extern int efi_domain_unmap_device(efi_domain*domain,uint64_t base,uint64_t size);

/*
 * Brings the Runtime's firmware translation in line with its memory records
 * now, rather than at the next firmware entry: after it returns no CPU or
 * guest vCPU uses a mapping older than the call. Sleeps; call it without the
 * domain's locks. 0 where no firmware translation exists.
 */
extern int efi_domain_sync_translation(efi_domain*domain);
/* efi_domain_sync_translation() as the status an attribute service returns. */
extern efi_status efi_domain_apply_translation(efi_domain*domain);

#endif
