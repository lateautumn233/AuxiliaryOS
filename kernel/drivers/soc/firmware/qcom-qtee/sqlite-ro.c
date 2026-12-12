/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "sqlite-ro"
#include"sqlite-ro.h"
#include<kernel/crypt/crypto.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>

#define SQLITE_RO_MAGIC "SQLite format 3"
#define SQLITE_RO_MAX_COLS 16U
#define SQLITE_RO_MAX_ROW_PAYLOAD 65536U
#define SQLITE_RO_BTREE_MAX_DEPTH 32U

typedef struct sqlite_ro_frame{
	uint32_t pgno;
	uint16_t idx;
}sqlite_ro_frame;

typedef struct sqlite_ro_col{
	uint64_t serial_type;
	int64_t intval;
	const uint8_t*data;
	size_t size;
	bool is_null,is_int,is_bytes,is_text;
}sqlite_ro_col;

typedef int(*sqlite_ro_row_cb)(
	void*ctx,int64_t rowid,const sqlite_ro_col*cols,size_t ncols,bool*stop
);

static uint16_t be16(const uint8_t*p){
	return ((uint16_t)p[0]<<8)|p[1];
}

static uint32_t be32(const uint8_t*p){
	return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3];
}

static int read_varint(const uint8_t*buf,size_t len,size_t*pos,uint64_t*val){
	uint64_t v=0;
	size_t p=*pos;
	for(unsigned i=0;i<8U;i++){
		if(p>=len)return EPROTO;
		uint8_t b=buf[p++];
		v=(v<<7)|(b&0x7fU);
		if(!(b&0x80U)){
			*pos=p;
			*val=v;
			return 0;
		}
	}
	if(p>=len)return EPROTO;
	v=(v<<8)|buf[p++];
	*pos=p;
	*val=v;
	return 0;
}

static int read_page(const sqlite_ro_db*db,uint32_t pgno,uint8_t*buf){
	uint64_t off;
	if(!pgno||pgno>db->page_count)return EPROTO;
	off=(uint64_t)(pgno-1U)*db->page_size;
	if(off>db->file_size||db->file_size-off<db->page_size)return EPROTO;
	return db->read_at(db->ctx,off,buf,db->page_size);
}

static int read_cell_payload(
	const sqlite_ro_db*db,const uint8_t*page_buf,size_t p,size_t total_len,
	uint8_t*ov_buf,uint8_t*out
){
	uint32_t u=db->usable_size,x,m,local,ov;
	size_t copied,hops=0;
	if(!total_len||total_len>SQLITE_RO_MAX_ROW_PAYLOAD||u<480U||p>u)return EPROTO;
	x=u-35U;
	if(total_len<=x){
		local=(uint32_t)total_len;
	}else{
		uint32_t k;
		m=((u-12U)*32U/255U)-23U;
		k=m+(uint32_t)((total_len-m)%(u-4U));
		local=k<=x?k:m;
	}
	if(local>u-p)return EPROTO;
	memcpy(out,page_buf+p,local);
	copied=local;
	if(local==total_len)return 0;
	if(u-(p+local)<4U)return EPROTO;
	ov=be32(page_buf+p+local);
	while(copied<total_len){
		int r;
		uint32_t next_ov;
		size_t take;
		if(!ov||++hops>db->page_count)return EPROTO;
		r=read_page(db,ov,ov_buf);
		if(r)return r;
		next_ov=be32(ov_buf);
		take=MIN((size_t)(u-4U),total_len-copied);
		memcpy(out+copied,ov_buf+4U,take);
		copied+=take;
		ov=next_ov;
	}
	return ov?EPROTO:0;
}

static int parse_record(
	const uint8_t*rec,size_t rec_len,
	sqlite_ro_col cols[SQLITE_RO_MAX_COLS],size_t*ncols_out
){
	uint64_t hdr_len_u64=0;
	size_t hpos=0,dpos,ncols=0,hdr_len;
	int r=read_varint(rec,rec_len,&hpos,&hdr_len_u64);
	if(r||hdr_len_u64<hpos||hdr_len_u64>rec_len)return EPROTO;
	hdr_len=(size_t)hdr_len_u64;
	dpos=hdr_len;
	while(hpos<hdr_len){
		uint64_t st=0;
		sqlite_ro_col col={0};
		r=read_varint(rec,hdr_len,&hpos,&st);
		if(r)return r;
		col.serial_type=st;
		if(st==0U){
			col.is_null=true;
		}else if(st<=6U){
			static const uint8_t widths[]={0,1,2,3,4,6,8};
			size_t len=widths[st];
			uint64_t u;
			if(len>rec_len-dpos)return EPROTO;
			u=(rec[dpos]&0x80U)?UINT64_MAX:0ULL;
			for(size_t i=0;i<len;i++)u=(u<<8)|rec[dpos+i];
			col.intval=(int64_t)u;
			col.is_int=true;
			dpos+=len;
		}else if(st==7U){
			if(8U>rec_len-dpos)return EPROTO;
			dpos+=8U;
		}else if(st==8U||st==9U){
			col.intval=(int64_t)(st-8U);
			col.is_int=true;
		}else if(st==10U||st==11U){
			return EPROTO;
		}else{
			uint64_t sz=(st-12U)/2U;
			if(sz>rec_len-dpos)return EPROTO;
			col.data=rec+dpos;
			col.size=(size_t)sz;
			if(st&1U)col.is_text=true;
			else col.is_bytes=true;
			dpos+=col.size;
		}
		if(ncols<SQLITE_RO_MAX_COLS)cols[ncols++]=col;
	}
	if(dpos>rec_len)return EPROTO;
	*ncols_out=ncols;
	return 0;
}

static int scan_table(const sqlite_ro_db*db,uint32_t root_pg,sqlite_ro_row_cb cb,void*ctx){
	sqlite_ro_frame frames[SQLITE_RO_BTREE_MAX_DEPTH];
	size_t depth=0,visited=0;
	uint32_t cached_pgno=0;
	uint8_t*page=NULL,*ov_page=NULL,*row=NULL;
	bool stop=false;
	int r=0;
	if(!db||!db->read_at||!root_pg||root_pg>db->page_count)return EINVAL;
	page=malloc(db->page_size);
	ov_page=malloc(db->page_size);
	row=malloc(SQLITE_RO_MAX_ROW_PAYLOAD);
	if(!page||!ov_page||!row){
		r=ENOMEM;
		goto out;
	}
	frames[depth++]=(sqlite_ro_frame){.pgno=root_pg,.idx=0};
	visited=1U;
	while(depth&&!stop){
		sqlite_ro_frame*f=&frames[depth-1U];
		size_t hdr,ncells,ptrs_off;
		uint8_t ptype;
		if(cached_pgno!=f->pgno){
			if((r=read_page(db,f->pgno,page)))break;
			cached_pgno=f->pgno;
		}
		hdr=f->pgno==1U?100U:0U;
		if(hdr+12U>db->usable_size){r=EPROTO;break;}
		ptype=page[hdr];
		ncells=be16(page+hdr+3U);
		if(ptype==0x05U){
			uint32_t right=be32(page+hdr+8U),child;
			ptrs_off=hdr+12U;
			if(!right||right>db->page_count||ptrs_off+ncells*2U>db->usable_size){r=EPROTO;break;}
			if(f->idx<ncells){
				uint16_t coff=be16(page+ptrs_off+(size_t)f->idx*2U);
				if(coff<hdr||coff+4U>db->usable_size){r=EPROTO;break;}
				child=be32(page+coff);
				if(!child||child>db->page_count||depth>=SQLITE_RO_BTREE_MAX_DEPTH||++visited>db->page_count){
					r=EPROTO;
					break;
				}
				f->idx++;
				frames[depth++]=(sqlite_ro_frame){.pgno=child,.idx=0};
			}else{
				if(++visited>db->page_count){r=EPROTO;break;}
				*f=(sqlite_ro_frame){.pgno=right,.idx=0};
			}
		}else if(ptype==0x0dU){
			ptrs_off=hdr+8U;
			if(ptrs_off+ncells*2U>db->usable_size){r=EPROTO;break;}
			for(size_t i=0;i<ncells&&!stop;i++){
				uint16_t coff=be16(page+ptrs_off+i*2U);
				size_t p=coff;
				uint64_t plen=0,rowid_u=0;
				sqlite_ro_col cols[SQLITE_RO_MAX_COLS];
				size_t ncols=0;
				if(coff<hdr||coff>=db->usable_size){r=EPROTO;break;}
				r=read_varint(page,db->usable_size,&p,&plen);
				if(!r)r=read_varint(page,db->usable_size,&p,&rowid_u);
				if(!r&&(!plen||plen>SQLITE_RO_MAX_ROW_PAYLOAD))r=EPROTO;
				if(!r)r=read_cell_payload(db,page,p,(size_t)plen,ov_page,row);
				if(!r)r=parse_record(row,(size_t)plen,cols,&ncols);
				if(!r)r=cb(ctx,(int64_t)rowid_u,cols,ncols,&stop);
				crypto_memzero(row,MIN((size_t)plen,SQLITE_RO_MAX_ROW_PAYLOAD));
				if(r)break;
			}
			if(r)break;
			depth--;
		}else{
			r=EPROTO;
			break;
		}
	}
out:
	if(page){crypto_memzero(page,db->page_size);free(page);}
	if(ov_page){crypto_memzero(ov_page,db->page_size);free(ov_page);}
	if(row){crypto_memzero(row,SQLITE_RO_MAX_ROW_PAYLOAD);free(row);}
	return r;
}

int sqlite_ro_init(sqlite_ro_db*db,sqlite_ro_read_fn read_at,void*ctx,uint64_t file_size){
	uint8_t hdr[100];
	uint32_t page_size,reserved,usable;
	int r;
	if(!db||!read_at||file_size<512U)return EINVAL;
	memset(db,0,sizeof(*db));
	r=read_at(ctx,0,hdr,sizeof(hdr));
	if(r)return r;
	if(memcmp(hdr,SQLITE_RO_MAGIC,sizeof(SQLITE_RO_MAGIC)))return EPROTO;
	page_size=be16(hdr+16U);
	if(page_size==1U)page_size=65536U;
	if(page_size<512U||page_size>65536U||(page_size&(page_size-1U)))return EPROTO;
	reserved=hdr[20];
	if(reserved>=page_size||page_size-reserved<480U)return EPROTO;
	usable=page_size-reserved;
	if(file_size<page_size)return EPROTO;
	db->read_at=read_at;
	db->ctx=ctx;
	db->file_size=file_size;
	db->page_size=page_size;
	db->usable_size=usable;
	db->page_count=(uint32_t)MIN(file_size/page_size,(uint64_t)UINT32_MAX);
	crypto_memzero(hdr,sizeof(hdr));
	return 0;
}

static bool col_eq_str(const sqlite_ro_col*c,const char*s){
	size_t len=strlen(s);
	return (c->is_text||c->is_bytes)&&c->size==len&&!memcmp(c->data,s,len);
}

typedef struct master_find{
	const char*name;
	uint32_t root_page;
	bool found;
}master_find;

static int on_master_row(void*vctx,int64_t rowid,const sqlite_ro_col*cols,size_t ncols,bool*stop){
	master_find*f=vctx;
	(void)rowid;
	if(ncols<4U)return 0;
	if(!cols[0].is_text||!col_eq_str(&cols[0],"table"))return 0;
	if(!cols[1].is_text||!col_eq_str(&cols[1],f->name))return 0;
	if(!cols[3].is_int||cols[3].intval<=0||cols[3].intval>(int64_t)UINT32_MAX)return EPROTO;
	f->root_page=(uint32_t)cols[3].intval;
	f->found=true;
	*stop=true;
	return 0;
}

int sqlite_ro_find_table_root(const sqlite_ro_db*db,const char*table_name,uint32_t*root_page){
	master_find f={.name=table_name};
	int r;
	if(!db||!table_name||!table_name[0]||!root_page)return EINVAL;
	*root_page=0;
	r=scan_table(db,1U,on_master_row,&f);
	if(r)return r;
	if(!f.found)return ENOENT;
	*root_page=f.root_page;
	return 0;
}

typedef struct locksetting_find{
	int64_t user_id;
	const char*name;
	char*value_out;
	size_t value_cap;
	bool found;
}locksetting_find;

static int on_locksetting_row(void*vctx,int64_t rowid,const sqlite_ro_col*cols,size_t ncols,bool*stop){
	locksetting_find*f=vctx;
	(void)rowid;
	if(ncols<4U)return 0;
	if(!cols[1].is_text||!col_eq_str(&cols[1],f->name))return 0;
	if(!cols[2].is_int||cols[2].intval!=f->user_id)return 0;
	if(!cols[3].is_text)return EPROTO;
	if(cols[3].size>=f->value_cap)return EMSGSIZE;
	memcpy(f->value_out,cols[3].data,cols[3].size);
	f->value_out[cols[3].size]=0;
	f->found=true;
	*stop=true;
	return 0;
}

int sqlite_ro_find_locksetting(
	const sqlite_ro_db*db,int64_t user_id,const char*name,
	char*value_out,size_t value_cap
){
	locksetting_find f={
		.user_id=user_id,.name=name,
		.value_out=value_out,.value_cap=value_cap,
	};
	uint32_t root=0;
	int r;
	if(!db||!name||!name[0]||!value_out||!value_cap)return EINVAL;
	value_out[0]=0;
	r=sqlite_ro_find_table_root(db,"locksettings",&root);
	if(!r)r=scan_table(db,root,on_locksetting_row,&f);
	if(!r&&!f.found)r=ENOENT;
	return r;
}

typedef struct keystore_find{
	int64_t domain,namespace_id;
	const char*alias;
	int64_t keyentry_id,blobentry_id;
	uint8_t*blob_out;
	size_t blob_cap,*blob_len;
	bool found_key,found_blob;
}keystore_find;

static const uint8_t tee_km_uuid[16]={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};

static int on_keyentry_row(void*vctx,int64_t rowid,const sqlite_ro_col*cols,size_t ncols,bool*stop){
	keystore_find*f=vctx;
	(void)rowid;
	if(ncols<7U)return 0;
	if(!cols[0].is_int||!cols[2].is_int||!cols[3].is_int||!cols[5].is_int)return 0;
	if(cols[2].intval!=f->domain||cols[3].intval!=f->namespace_id||cols[5].intval!=1)return 0;
	if(!col_eq_str(&cols[4],f->alias))return 0;
	if(!cols[6].is_bytes||cols[6].size!=sizeof(tee_km_uuid)||
		memcmp(cols[6].data,tee_km_uuid,sizeof(tee_km_uuid)))return ENOTSUP;
	f->keyentry_id=cols[0].intval;
	f->found_key=true;
	*stop=true;
	return 0;
}

static int on_blobentry_row(void*vctx,int64_t rowid,const sqlite_ro_col*cols,size_t ncols,bool*stop){
	keystore_find*f=vctx;
	int64_t bid;
	if(ncols<5U)return 0;
	if(!cols[1].is_int||!cols[2].is_int||!cols[4].is_int)return 0;
	if(cols[2].intval!=f->keyentry_id||cols[1].intval!=0||cols[4].intval!=0)return 0;
	if(!cols[3].is_bytes||!cols[3].size)return EPROTO;
	if(cols[3].size>f->blob_cap)return EMSGSIZE;
	bid=cols[0].is_int?cols[0].intval:rowid;
	memcpy(f->blob_out,cols[3].data,cols[3].size);
	*f->blob_len=cols[3].size;
	f->blobentry_id=bid;
	f->found_blob=true;
	*stop=true;
	return 0;
}

static int on_blobmetadata_row(void*vctx,int64_t rowid,const sqlite_ro_col*cols,size_t ncols,bool*stop){
	keystore_find*f=vctx;
	(void)rowid;(void)stop;
	if(ncols<3U)return 0;
	if(!cols[1].is_int||cols[1].intval!=f->blobentry_id)return 0;
	if(!cols[2].is_int||cols[2].intval!=4)return ENOTSUP;
	return 0;
}

int sqlite_ro_find_keystore_blob(
	const sqlite_ro_db*db,int64_t domain,int64_t namespace_id,const char*alias,
	uint8_t*blob_out,size_t blob_cap,size_t*blob_len
){
	keystore_find f={
		.domain=domain,.namespace_id=namespace_id,.alias=alias,
		.blob_out=blob_out,.blob_cap=blob_cap,.blob_len=blob_len,
	};
	uint32_t r_key=0,r_blob=0,r_meta=0;
	int r;
	if(!db||!alias||!alias[0]||!blob_out||!blob_cap||!blob_len)return EINVAL;
	*blob_len=0;
	r=sqlite_ro_find_table_root(db,"keyentry",&r_key);
	if(!r)r=sqlite_ro_find_table_root(db,"blobentry",&r_blob);
	if(!r)r=sqlite_ro_find_table_root(db,"blobmetadata",&r_meta);
	if(!r)r=scan_table(db,r_key,on_keyentry_row,&f);
	if(!r&&!f.found_key)r=ENOENT;
	if(!r)r=scan_table(db,r_blob,on_blobentry_row,&f);
	if(!r&&!f.found_blob)r=ENOENT;
	if(!r)r=scan_table(db,r_meta,on_blobmetadata_row,&f);
	if(r){
		crypto_memzero(blob_out,blob_cap);
		*blob_len=0;
	}
	return r;
}
