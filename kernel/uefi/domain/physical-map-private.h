/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef KERNEL_UEFI_PHYSICAL_MAP_PRIVATE_H
#define KERNEL_UEFI_PHYSICAL_MAP_PRIVATE_H

#include<defines.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<kernel/task/sync.h>
#include<kernel/mm/inventory.h>
#include<kernel/mm/inventory-capture.h>
#include<kernel/mm/memory.h>
#include<kernel/firmware/efi-domain.h>

/*
 * After a kexec handover the map is cut down to what a boot library takes
 * before its heap exists. Windows' boot manager and OS loader (10.0.28000)
 * keep 1024 static descriptors (BlInitializeLibrary sets
 * MmGlobalMemoryDescriptorCount; KB4020050's 512 is Windows 10's). On Warsaw
 * a map of up to 960 sent Windows to automatic repair twice; up to 700
 * boots, with 13.7 GiB visible where 464 gave 11.4. The target leaves room
 * for the descriptors the loaders' first allocations split off.
 */
#define EFI_MAP_LOADER_LIMIT 768U
#define EFI_MAP_TARGET 700U

typedef struct efi_map_page_snapshot{
	efi_memory_type type;
	mm_physical_use use;
	uint32_t prot;
	bool overlaid;
	bool kernel_executable;
}efi_map_page_snapshot;

/* A chunk is one page: there may be no two free ones side by side. */
#define EFI_MAP_CAPTURE_CHUNK_PAGES ((4096U-sizeof(void*))/sizeof(efi_map_page_snapshot))

typedef struct efi_map_capture_chunk{
	struct efi_map_capture_chunk*next;
	efi_map_page_snapshot pages[EFI_MAP_CAPTURE_CHUNK_PAGES];
}efi_map_capture_chunk;
static_assert(sizeof(efi_map_capture_chunk)<=4096U,"a chunk of the page map is one page");

typedef struct efi_map_capture_cursor{
	efi_map_capture_chunk*chunk;
	size_t offset;
}efi_map_capture_cursor;

extern mutex efi_map_snapshot_lock;
extern memory_map efi_map_snapshot_ranges[MEM_MAP_MAX];
extern efi_map_capture_chunk*efi_map_snapshot_chunks;
/* Domain creation and RAM registration prepare storage, never GetMemoryMap. */
extern int efi_map_capture_prepare(void);
/* Caller holds snapshot_lock and every registered inventory classification lock. */
extern int efi_map_capture(efi_domain*viewer,size_t*ranges);
extern efi_map_page_snapshot*efi_map_capture_next(efi_map_capture_cursor*cursor,size_t remaining,size_t*count);
extern void efi_inventory_capture_range(efi_domain*viewer,const memory_map*range,efi_map_capture_cursor cursor);
/* Permanently reserved image pages use linker section permissions, not the
 * host's broader direct-map alias. This does not grant EL0 access or ownership. */
extern bool efi_kernel_image_page(uintn_t physical,efi_memory_type*type,uint32_t*prot);
extern bool efi_kernel_image_intersects(uintn_t first,size_t size);

#endif
