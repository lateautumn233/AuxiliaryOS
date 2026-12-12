/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KERNEL_QCOM_QTEE_SQLITE_RO_H
#define KERNEL_QCOM_QTEE_SQLITE_RO_H

#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>

typedef int(*sqlite_ro_read_fn)(void*ctx,uint64_t off,void*buf,size_t len);

typedef struct sqlite_ro_db{
	sqlite_ro_read_fn read_at;
	void*ctx;
	uint64_t file_size;
	uint32_t page_size,usable_size,page_count;
}sqlite_ro_db;

extern int sqlite_ro_init(sqlite_ro_db*db,sqlite_ro_read_fn read_at,void*ctx,uint64_t file_size);
extern int sqlite_ro_find_table_root(const sqlite_ro_db*db,const char*table_name,uint32_t*root_page);
extern int sqlite_ro_find_locksetting(
	const sqlite_ro_db*db,int64_t user_id,const char*name,
	char*value_out,size_t value_cap
);
extern int sqlite_ro_find_keystore_blob(
	const sqlite_ro_db*db,int64_t domain,int64_t namespace_id,const char*alias,
	uint8_t*blob_out,size_t blob_cap,size_t*blob_len
);

#endif
