/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Init memory management and MMU
 *
 */

#define TAG "mm"
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<stdint.h>
#include<stdbool.h>
#include<limits.h>
#include<kernel/core/log.h>
#include<kernel/mm/memory.h>

/* kexec hand-over reclaim (arm64 fmreclaim.c); nothing elsewhere. */
weak_func void mm_fmreclaim_early(void){}
weak_func void mm_fmreclaim_hold(void){}

void mm_init(void){
	mm_phy_init();
	mm_mem_init();
	mm_fmreclaim_hold();
}

weak_func bool mm_arch_exec_implies_read(void)
{
	return false;
}

weak_func void mm_mmu_init(void){
	log_warn("mmu not implemented, skip configure mmu");
}

weak_func int mm_mmu_prepare_boot(size_t ram_size){
	(void)ram_size;
	return 0;
}

weak_func void mm_mmu_update(memory_map*item){
	(void)item;
	log_warn("mmu update not implemented, skip update mmu");
}

weak_func uintn_t mm_map_kernel_phy_block(uintn_t phys,size_t len,mem_type type,memory_map_flags flags){
	(void)len;
	(void)type;
	(void)flags;
	log_warn("mmu map memory does not implemented, return address directly");
	return phys;
}

uintn_t mm_map_kernel_phy_mem(uintn_t phys,size_t len,mem_type type,memory_map_flags flags){
	uintn_t virt_base=round_down(phys,PAGE_SIZE);
	uintn_t virt_off=phys-virt_base;
	size_t span,virt_len;
	if(unlikely(!len)){
		SETERR(EINVAL);
		return 0;
	}
	if(unlikely(len>SIZE_MAX-virt_off)){
		SETERR(ERANGE);
		return 0;
	}
	span=len+virt_off;
	if(unlikely(span>SIZE_MAX-(PAGE_SIZE-1))){
		SETERR(ERANGE);
		return 0;
	}
	virt_len=round_up(span,PAGE_SIZE);
	/* Early device resources precede the physical map scan. */
	bool nomap=mm_phy_is_initialized()?mm_phy_range_nomap(virt_base,virt_len):
		mm_fdt_range_nomap(virt_base,virt_len);
	if(nomap){
		void*alias=vmap_phys(virt_base,virt_len,type,flags);
		return alias?(uintn_t)alias+virt_off:0;
	}
	/*
	 * The first physical page is deliberately inaccessible in the linear
	 * window as a null-address guard. A real MMIO device may still live there
	 * (QEMU's first CFI bank does), so give that range an unrelated virtual
	 * alias instead of weakening the guard mapping.
	 */
	if(unlikely(virt_base==0&&mm_phy_is_initialized())){
		void*alias=vmap_phys_zero(virt_len,type,flags);
		return alias?(uintn_t)alias+virt_off:0;
	}
	uintn_t virt=mm_map_kernel_phy_block(virt_base,virt_len,type,flags);
	/*
	 * mm_map_kernel_phy_block() reports failure as 0, not UINTN_MAX.
	 * Checking the wrong sentinel used to turn a failed mapping into the
	 * small bogus pointer virt_off, which callers then used for MMIO.
	 */
	if(unlikely(virt==0))return 0;
	return virt_off+virt;
}

weak_func bool mm_virt_is_normal(const void*address,size_t size){
	(void)address;
	(void)size;
	return true;
}
