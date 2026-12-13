/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_UEFI_BOOT_MEDIA_H
#define KERNEL_UEFI_BOOT_MEDIA_H

static inline int efi_media_snapshot(efi_domain*domain,blk_disk_record*records,size_t capacity,size_t*written,size_t*total){
	if(!domain->vm_boot_disk&&domain->handoff!=EFI_HANDOFF_VM)return blk_registry_snapshot(records,capacity,written,total);
	return blk_disk_tree_snapshot(domain->vm_boot_disk,domain->vm_boot_generation,records,capacity,written,total);
}

static inline bool efi_vm_media_current(efi_domain*domain,gendisk*disk,const blk_disk_record*record){
	if(!domain->vm_boot_disk&&domain->handoff!=EFI_HANDOFF_VM)return true;
	gendisk*root=disk->parent?:disk;
	return root->registry_id==domain->vm_boot_disk&&blk_disk_media_generation(root)==domain->vm_boot_generation&&
		record->media_present&&record->read_only;
}

#endif
