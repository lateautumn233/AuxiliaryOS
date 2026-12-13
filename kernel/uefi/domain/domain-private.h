/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef KERNEL_UEFI_DOMAIN_PRIVATE_H
#define KERNEL_UEFI_DOMAIN_PRIVATE_H

#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<list.h>
#include<kernel/core/spinlock.h>
#include<kernel/task/sync.h>
#include<kernel/mm/vma.h>
#include<kernel/mm/pinned.h>
#include<kernel/firmware/efi-domain.h>
#include<kernel/virt/engine.h>
#include<efi/efi_types.h>
#include<efi/boot_services.h>
#include<kernel/mm/inventory.h>
#include<kernel/storage/block-registry.h>
#include"notification-call.h"
#include"attachment.h"

#define EFI_EVENT_LIMIT 128U
#define EFI_PROTOCOL_BUCKETS 64U
#define EFI_DOMAIN_RESET_DATA_MAX 256U

extern efi_status efi_domain_guest_map_locked(efi_domain*domain,efi_memory_descriptor*map,size_t*count,uint64_t*generation);

typedef enum efi_allocation_source{
	EFI_ALLOCATION_FREE,
	EFI_ALLOCATION_PAGES,
	EFI_ALLOCATION_POOL,
	EFI_ALLOCATION_OWNED,
	EFI_ALLOCATION_IMAGE,
}efi_allocation_source;

/* A page's memory type; zero, the default, is write-back. */
typedef enum efi_page_cache{
	EFI_PAGE_CACHE_WB,
	EFI_PAGE_CACHE_UC,
	EFI_PAGE_CACHE_WC,
	EFI_PAGE_CACHE_WT,
}efi_page_cache;

typedef struct efi_page_record{
	efi_allocation_source source;
	efi_memory_type type;
	uint32_t prot;
	/* efi_page_cache; reset with the record when the page is freed or reallocated. */
	uint8_t cache;
	size_t first;
	size_t length;
}efi_page_record;

/* Memory-map attributes are capabilities: RAM can be mapped as any of these
 * (efi_domain_set_memory_cache); loaders that need uncached DMA buffers
 * allocate only from descriptors that advertise it. */
#define EFI_RAM_CACHE_CAPABILITIES (EFI_MEMORY_UC|EFI_MEMORY_WC|EFI_MEMORY_WT|EFI_MEMORY_WB)

/* Ranges that may hold pages of another memory type than write-back: a
 * translation rebuild looks up page records only where these overlap. */
#define EFI_DOMAIN_CACHE_HINTS 32U

typedef struct efi_cache_hint{
	uintn_t base;
	uintn_t end;
}efi_cache_hint;

typedef struct efi_domain_variable{
	list node;
	efi_variable_item item;
	bool read_only;
}efi_domain_variable;

typedef struct efi_variable_store{
	file*root;
	file*directory;
	struct{
		file*file;
		size_t size;
		uint32_t checksum;
		uint64_t generation;
		bool valid;
	}slots[2];
	char*directory_path;
	char*base;
	unsigned active;
	uint64_t generation;
}efi_variable_store;

typedef bool(*efi_event_readiness)(void*context);

typedef struct efi_domain_event{
	list node;
	list notify_node;
	uintn_t handle;
	uintn_t backing;
	uint32_t type;
	efi_tpl tpl;
	uintn_t notify;
	uintn_t context;
	efi_notification_abi abi;
	efi_notification_call call;
	bool call_completed;
	bool persistent_call;
	uintn_t argument;
	size_t argument_size;
	uintn_t cancellation_cookie;
	efi_event_readiness readiness;
	void*readiness_context;
	uintn_t creator;
	uintn_t image;
	struct efi_image_record*image_record;
	efi_guid group;
	unsigned refs;
	bool grouped;
	bool queued;
	bool running;
	bool closed;
	bool one_shot;
	uint64_t completed;
	bool signaled;
	bool timer_active;
	uint64_t deadline;
	uint64_t period;
}efi_domain_event;

typedef struct efi_protocol_notify_entry{
	list node;
	efi_guid guid;
	uintn_t event;
	uintn_t registration;
	uintn_t backing;
	uint64_t cursor;
}efi_protocol_notify_entry;

struct efi_domain{
	list registry;
	list inventory;
	unsigned refs;
	uint64_t id;
	uint64_t generation;
	efi_domain_state state;
	efi_execution_level execution;
	efi_handoff_mode handoff;
	bool warsaw_debug_yield;
	uint64_t vm_boot_disk;
	uint64_t vm_boot_generation;
	uint64_t vm_timeout_ms;
#ifdef CONFIG_SELFTEST
	unsigned vm_test_refresh_failures;
	unsigned vm_test_refresh_attempts;
	bool vm_test_prepare_failure;
	bool vm_test_activation_failure;
#endif
	virt_engine_kind engine;
	unsigned abi_pointer_bytes;
	mutex lifecycle_lock;
	mutex lock;
	mutex protocol_lock;
	mutex provider_lock;
	list*providers;
	size_t provider_calls;
	size_t provider_background_calls;
	mutex discovery_lifecycle_lock;
	spinlock discovery_lock;
	wait_queue discovery_wait;
	list discovery_node;
	task*discovery_task;
	bool discovery_present;
	bool discovery_registered;
	bool discovery_stopping;
	bool discovery_pending;
	bool discovery_running;
	uint64_t discovery_retry_ms;
	mutex variable_lock;
	efi_variable_store*variable_store;
	spinlock event_lock;
	spinlock controller_lock;
	list*controller_transactions;
	list*controller_waiters;
	wait_queue controller_wait;
	list*protocols;
	/* The same entries by handle: loaders open and close per handle. */
	list*protocol_buckets[EFI_PROTOCOL_BUCKETS];
	list*variables;
	list*events;
	list*event_notifications;
	list*protocol_notifications;
	wait_queue event_wait;
	mutex dispatcher_lock;
	wait_queue dispatcher_wait;
	struct efi_execution*dispatcher;
	task*dispatcher_task;
	uintn_t dispatcher_actor;
	size_t foreground;
	size_t dispatchers;
	bool dispatcher_present;
	bool dispatcher_stopping;
	size_t variable_bytes;
	uint64_t variable_generation;
	bool variables_read_only;
	bool variables_frozen;
	bool reset_requested;
	uint32_t reset_type;
	uint64_t reset_status;
	uint32_t reset_data_size;
	uint8_t reset_data[EFI_DOMAIN_RESET_DATA_MAX];
	size_t event_count;
	size_t callback_active;
	uintn_t callback_owner;
	uintn_t boot_exit_owner;
	uint64_t event_memory_generation;
	size_t tpl_count[TPL_HIGH_LEVEL+1];
	uint32_t monotonic_count;
	size_t protocol_count;
	size_t protocol_open_count;
	size_t protocol_path_bytes;
	size_t protocol_notification_count;
	uint64_t protocol_sequence;
	mm_struct*mm;
	/* Ownership authority, separate from firmware execution permissions. */
	mm_struct*physical_mm;
	mm_pinned_region*memory;
	list*arenas;
	uint64_t arena_generation;
	list*regions;
	list*attachments;
	size_t attachment_pins;
	efi_page_record*records;
	size_t pages;
	size_t free_pages;
	uint64_t memory_generation;
	/* Bumped when page memory types change; the MapKey does not move. */
	uint64_t cache_generation;
	efi_cache_hint cache_hints[EFI_DOMAIN_CACHE_HINTS];
	unsigned cache_hint_count;
	uintn_t last_memory_map_key;
	efi_domain_runtime_phase runtime_phase;
	list*images;
	list*loaded_images;
	size_t image_count;
	size_t active;
	size_t aps;
	bool registered;
	bool inventoried;
	/*
	 * The last map under efi_map_snapshot_lock, valid while its externally
	 * visible key and the host inventory it captured are both current.
	 */
	efi_memory_descriptor*map_cache;
	size_t map_cache_count;
	uint64_t map_cache_key;
	uint64_t map_cache_inventory_version;
	bool ready_to_boot;
	uintn_t tables;
	uintn_t stubs;
	uintn_t debug_image_table;
	uintn_t debug_image_entries;
	uintn_t debug_image_records;
	size_t debug_image_capacity;
	uintn_t memory_attributes_table;
	size_t memory_attributes_pages;
	uint64_t memory_attributes_generation;
	size_t configuration_count;
	efi_guid configuration_guids[16];
	uintn_t configuration_addresses[16];
};

extern bool efi_allocation_type_valid(efi_memory_type type);
extern void efi_domain_memory_changed_locked(efi_domain*domain,efi_memory_change change);
extern void efi_domain_cache_changed_locked(efi_domain*domain);
/* Under domain->lock: whether [base,end) may hold a page that is not
 * write-back, and the memory type of one page (write-back if not owned). */
extern bool efi_domain_cache_hinted_locked(efi_domain*domain,uintn_t base,uintn_t end);
extern efi_page_cache efi_domain_page_cache_locked(efi_domain*domain,uintn_t address);
/* Pages handed out again; their old contents and any derived views are stale. */
extern void efi_domain_memory_reused_locked(efi_domain*domain,uintn_t physical,size_t pages);
/* Snapshots and releases only the matching AllocatePool result; never object-owned or another Runtime's backing. */
extern efi_status efi_domain_consume_pool(efi_domain*domain,uintn_t address,void*buffer,size_t size);
extern void efi_variables_clear(efi_domain*domain);
extern void efi_events_clear(efi_domain*domain);
extern void efi_domain_record_reset(efi_domain*domain,mm_struct*mm,const uint64_t*args);
extern bool efi_domain_reset_query(efi_domain*domain,uint32_t*type,uint64_t*status,void*data,size_t*size);
extern efi_status efi_event_create(efi_domain*domain,uint32_t type,efi_tpl tpl,uintn_t notify,uintn_t context,uintn_t*handle);
extern efi_status efi_event_set_timer(efi_domain*domain,uintn_t handle,efi_timer_delay type,uint64_t trigger);
extern efi_status efi_event_signal(efi_domain*domain,uintn_t handle);
extern efi_status efi_event_check(efi_domain*domain,uintn_t handle);
extern efi_status efi_event_close(efi_domain*domain,uintn_t handle);
extern efi_status efi_event_wait(efi_domain*domain,const uintn_t*handles,size_t count,size_t*index);
extern efi_status efi_event_validate(efi_domain*domain,uintn_t handle);
extern void efi_protocol_notifications_clear(efi_domain*domain);
extern void efi_protocol_remove_event(efi_domain*domain,uintn_t event);
extern void efi_domain_begin_abort(efi_domain*domain);
extern void efi_dispatcher_stop(efi_domain*domain);
extern int efi_dispatcher_ensure(efi_domain*domain);
extern void efi_images_clear(efi_domain*domain);
extern void efi_inventory_add(efi_domain*domain);
extern void efi_inventory_remove(efi_domain*domain);
extern void efi_inventory_lock(void);
extern void efi_inventory_unlock(void);
/* Changes with every page ownership change of any Runtime, never with host
 * allocations. */
extern uint64_t efi_inventory_generation(void);
extern uint32_t efi_allocation_prot(efi_memory_type type);
extern efi_status efi_allocate_locked(
	efi_domain*domain,efi_allocate_type allocation,efi_memory_type type,size_t pages,
	efi_allocation_source source,uint32_t prot,uintn_t*address
);
extern efi_status efi_release_owned_locked(efi_domain*domain,uintn_t address,size_t pages);

#endif
