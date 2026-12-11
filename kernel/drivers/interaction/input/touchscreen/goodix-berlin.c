/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Goodix Berlin-D (GT9916) SPI touchscreen.
 *
 * Follows Linux goodix_berlin_core/goodix_berlin_spi. Also binds the
 * vendor "xiaomi,touch-spi" node, whose chip runs the same firmware but
 * is described with goodix,* GPIO properties and an avdd/vdd supply pair.
 * There the firmware reports coordinates in panel pixels while Android
 * scales them by goodix,support-super-resolution.
 */

#define TAG "goodix-berlin"
#include<defines.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/driver.h>
#include<kernel/core/fdt.h>
#include<kernel/core/initdata.h>
#include<kernel/core/irq.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/core/of.h>
#include<kernel/core/of-match.h>
#include<kernel/connections/gpio.h>
#include<kernel/connections/pinctrl.h>
#include<kernel/connections/spi.h>
#include<kernel/interaction/input/input.h>
#include<kernel/power/regulator.h>
#include<kernel/task/sync.h>
#include<kernel/task/task.h>
#include<kernel/time/timer.h>

#define BRL_MAX_TOUCH             10U
#define BRL_SPI_WRITE_FLAG        0xf0U
#define BRL_SPI_READ_FLAG         0xf1U
#define BRL_SPI_WRITE_PREFIX      5U
/* Berlin-D: flag, 4 address bytes and 3 dummy bytes. */
#define BRL_SPI_READ_PREFIX       8U
#define BRL_XFER_MAX              1024U
#define BRL_FW_VERSION_ADDR       0x10014U
#define BRL_IC_INFO_ADDR          0x10070U
#define BRL_BOOTOPTION_ADDR       0x10000U
#define BRL_DEV_CONFIRM_VAL       0xaaU
#define BRL_IC_INFO_MAX_LEN       1024U
#define BRL_RESET_DELAY_MS        100U
#define BRL_TOUCH_EVENT           BIT(7)
#define BRL_REQUEST_EVENT         BIT(6)
#define BRL_REQUEST_CODE_RESET    3U
#define BRL_POINT_TYPE_STYLUS_HOVER 1U
#define BRL_POINT_TYPE_STYLUS     3U
#define BRL_HEADER_SIZE           8U
#define BRL_TOUCH_SIZE            8U
#define BRL_CHECKSUM_SIZE         2U
#define BRL_EVENT_SIZE            (BRL_HEADER_SIZE+BRL_TOUCH_SIZE*BRL_MAX_TOUCH+BRL_CHECKSUM_SIZE)
/* Vendor commands: switch the raw-frame (host computing) stream and the coordinate report. */
#define BRL_CMD_LEN               16U
#define BRL_CMD_ACK_OK            0x80U
#define BRL_CMD_RAW_DATA          0x90U
#define BRL_CMD_COORD             0x91U

typedef struct brl_ts{
	spi_device*spi;
	device dev;
	input_dev input;
	touchscreen_properties prop;
	regulator*vddio;
	regulator*avdd;
	gpio_desc*reset_gpio;
	gpio_desc*irq_gpio;
	/* Reset line level that lets the chip run: raw high on the vendor binding. */
	bool reset_run;
	bool downstream;
	bool vddio_on;
	bool avdd_on;
	bool input_registered;
	bool irq_registered;
	bool worker_started;
	bool running;
	bool irq_pending;
	bool stopping;
	uint32_t touch_data_addr;
	uint32_t cmd_addr;
	unsigned irq;
	unsigned irq_events;
	mutex lock;
	completion irq_event;
	task*irq_worker;
	uint8_t*buf;
	uint8_t event[BRL_EVENT_SIZE];
}brl_ts;

static uint16_t brl_le16(const uint8_t*p){
	return (uint16_t)(p[0]|((uint16_t)p[1]<<8));
}

static uint32_t brl_le32(const uint8_t*p){
	return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}

static int brl_read(brl_ts*ts,uint32_t addr,void*data,size_t count){
	spi_transfer transfer;
	size_t length=BRL_SPI_READ_PREFIX+count;
	int r;
	if(unlikely(!count||length>BRL_XFER_MAX))return EINVAL;
	memset(ts->buf,0xff,BRL_SPI_READ_PREFIX);
	ts->buf[0]=BRL_SPI_READ_FLAG;
	ts->buf[1]=(uint8_t)(addr>>24);
	ts->buf[2]=(uint8_t)(addr>>16);
	ts->buf[3]=(uint8_t)(addr>>8);
	ts->buf[4]=(uint8_t)addr;
	memzero(ts->buf+BRL_SPI_READ_PREFIX,count);
	transfer=(spi_transfer){.tx_buf=ts->buf,.rx_buf=ts->buf,.len=length};
	if((r=spi_sync_transfer(ts->spi,&transfer,1))!=0)return r;
	memcpy(data,ts->buf+BRL_SPI_READ_PREFIX,count);
	return 0;
}

static int brl_write(brl_ts*ts,uint32_t addr,const void*data,size_t count){
	spi_transfer transfer;
	size_t length=BRL_SPI_WRITE_PREFIX+count;
	if(unlikely(!count||length>BRL_XFER_MAX))return EINVAL;
	ts->buf[0]=BRL_SPI_WRITE_FLAG;
	ts->buf[1]=(uint8_t)(addr>>24);
	ts->buf[2]=(uint8_t)(addr>>16);
	ts->buf[3]=(uint8_t)(addr>>8);
	ts->buf[4]=(uint8_t)addr;
	memcpy(ts->buf+BRL_SPI_WRITE_PREFIX,data,count);
	transfer=(spi_transfer){.tx_buf=ts->buf,.len=length};
	return spi_sync_transfer(ts->spi,&transfer,1);
}

/* A 16-bit byte sum over everything but the trailing little-endian checksum. */
static bool brl_checksum_valid(const uint8_t*data,size_t size){
	uint16_t sum=0;
	if(size<BRL_CHECKSUM_SIZE)return false;
	for(size_t i=0;i<size-BRL_CHECKSUM_SIZE;i++)sum=(uint16_t)(sum+data[i]);
	return sum==brl_le16(data+size-BRL_CHECKSUM_SIZE);
}

/* A missing or silent chip leaves the bus idle level, all 0x00 or all 0xff. */
static bool brl_is_dummy(const uint8_t*data,size_t size){
	for(size_t i=0;i<size;i++)if(data[i]>0&&data[i]<0xff)return false;
	return true;
}

static void brl_set_reset(brl_ts*ts,bool run){
	if(ts->reset_gpio)gpiod_set_value(ts->reset_gpio,run?ts->reset_run:!ts->reset_run);
}

static int brl_dev_confirm(brl_ts*ts){
	uint8_t tx[8],rx[8];
	int r;
	memset(tx,BRL_DEV_CONFIRM_VAL,sizeof(tx));
	for(unsigned i=0;i<3U;i++){
		if((r=brl_write(ts,BRL_BOOTOPTION_ADDR,tx,sizeof(tx)))!=0)return r;
		if((r=brl_read(ts,BRL_BOOTOPTION_ADDR,rx,sizeof(rx)))!=0)return r;
		if(!memcmp(tx,rx,sizeof(tx)))return 0;
		usleep(5000);
	}
	dev_err(&ts->dev,"device confirm failed: %02x %02x %02x %02x %02x %02x %02x %02x",
		rx[0],rx[1],rx[2],rx[3],rx[4],rx[5],rx[6],rx[7]);
	return ENODEV;
}

static void brl_power_off(brl_ts*ts){
	brl_set_reset(ts,false);
	if(ts->avdd_on&&!regulator_disable(ts->avdd))ts->avdd_on=false;
	if(ts->vddio_on&&!regulator_disable(ts->vddio))ts->vddio_on=false;
}

/*
 * Vendor sequence: hold reset, VDDIO then 5 ms, AVDD then 15 ms, release
 * reset. The firmware answers the boot option handshake within a few ms and
 * needs about 100 ms more to scan.
 */
static int brl_power_on(brl_ts*ts){
	int r;
	brl_set_reset(ts,false);
	usleep(2000);
	if(!ts->vddio_on){
		if((r=regulator_enable(ts->vddio))!=0)return r;
		ts->vddio_on=true;
	}
	usleep(5000);
	if(!ts->avdd_on){
		if((r=regulator_enable(ts->avdd))!=0)goto fail;
		ts->avdd_on=true;
	}
	usleep(15000);
	brl_set_reset(ts,true);
	usleep(4000);
	if((r=brl_dev_confirm(ts))!=0)goto fail;
	msleep(BRL_RESET_DELAY_MS);
	return 0;
fail:
	brl_power_off(ts);
	return r;
}

static int brl_read_version(brl_ts*ts){
	/* rom_pid[6] rom_vid[4] patch_pid[8] patch_vid[5] sensor_id reserved[2] checksum */
	uint8_t v[28];
	char pid[9];
	int r;
	if((r=brl_read(ts,BRL_FW_VERSION_ADDR,v,sizeof(v)))!=0)return r;
	if(!brl_checksum_valid(v,sizeof(v))){
		dev_err(&ts->dev,"firmware version checksum error");
		return EINVAL;
	}
	memcpy(pid,v+10,8);
	pid[8]=0;
	dev_info(&ts->dev,"firmware %s patch %02x%02x%02x%02x sensor %u",
		pid,v[18],v[19],v[20],v[21],v[23]);
	return 0;
}

static int brl_parse_ic_info(brl_ts*ts,const uint8_t*data,size_t length){
	/* length, version (16 bytes), features (10 bytes), drv/sen/button/force counts */
	size_t offset=2U+16U+10U+4U;
	if(offset>=length)goto invalid;
	/* active scan rate, mutual, self tx, self rx and stylus frequency tables */
	for(unsigned i=0;i<5U;i++){
		offset+=1U+(size_t)data[offset]*2U;
		if(offset>=length)goto invalid;
	}
	/* misc: cmd_addr at 0, touch_data_addr at 44 */
	if(offset+48U>length)goto invalid;
	ts->cmd_addr=brl_le32(data+offset);
	ts->touch_data_addr=brl_le32(data+offset+44U);
	return 0;
invalid:
	dev_err(&ts->dev,"IC info too short (offset %zu length %zu)",offset,length);
	return EINVAL;
}

static int brl_get_ic_info(brl_ts*ts){
	uint8_t*data;
	uint16_t length;
	int r;
	if((r=brl_read(ts,BRL_IC_INFO_ADDR,&length,sizeof(length)))!=0)return r;
	length=brl_le16((uint8_t*)&length);
	if(length<BRL_CHECKSUM_SIZE||length>=BRL_IC_INFO_MAX_LEN){
		dev_err(&ts->dev,"invalid IC info length %u",(unsigned)length);
		return EINVAL;
	}
	if(!(data=malloc(length)))return ENOMEM;
	r=brl_read(ts,BRL_IC_INFO_ADDR,data,length);
	if(!r&&brl_is_dummy(data,length)){
		dev_err(&ts->dev,"IC info reads back bus idle data");
		r=ENODEV;
	}else if(!r&&!brl_checksum_valid(data,length)){
		dev_err(&ts->dev,"IC info checksum error");
		r=EINVAL;
	}
	if(!r)r=brl_parse_ic_info(ts,data,length);
	free(data);
	if(!r&&!ts->touch_data_addr){
		dev_err(&ts->dev,"IC info has no touch data address");
		r=EINVAL;
	}
	if(!r)dev_info(&ts->dev,"touch data at %#x, commands at %#x",ts->touch_data_addr,ts->cmd_addr);
	return r;
}

/* Byte 0 status, 1 ack, 2 length, 3 command, then data and a 16-bit sum from the length byte on. */
static int brl_send_cmd(brl_ts*ts,uint8_t cmd,const uint8_t*data,uint8_t count){
	uint8_t tx[BRL_CMD_LEN]={0},rx[BRL_CMD_LEN];
	uint8_t length=(uint8_t)(4U+count);
	uint16_t sum=0;
	int r;
	if(!ts->cmd_addr||count>BRL_CMD_LEN-6U)return EINVAL;
	tx[2]=length;
	tx[3]=cmd;
	if(count)memcpy(tx+4,data,count);
	for(unsigned i=2;i<length;i++)sum=(uint16_t)(sum+tx[i]);
	tx[length]=(uint8_t)sum;
	tx[length+1U]=(uint8_t)(sum>>8);
	for(unsigned attempt=0;attempt<6U;attempt++){
		if((r=brl_write(ts,ts->cmd_addr,tx,sizeof(tx)))!=0)return r;
		for(unsigned poll=0;poll<6U;poll++){
			if((r=brl_read(ts,ts->cmd_addr,rx,sizeof(rx)))!=0)return r;
			if(rx[1]==BRL_CMD_ACK_OK){
				usleep(4000);
				return 0;
			}
			if(rx[1]&0xfdU){
				if(rx[1]==3U)usleep(10000);
				break;
			}
			usleep(1000);
		}
		usleep(1000);
	}
	return ETIMEDOUT;
}

/*
 * Android switches the firmware to host computing (raw frames for its HAL)
 * and that survives in the chip until a full power cycle. Ask for the
 * on-chip coordinate report, as the vendor driver does when it leaves that mode.
 */
static void brl_select_coordinates(brl_ts*ts){
	static const uint8_t raw_off[]={2,0};
	static const uint8_t coord_on[]={1};
	int r;
	if((r=brl_send_cmd(ts,BRL_CMD_RAW_DATA,raw_off,sizeof(raw_off)))!=0)
		dev_warn(&ts->dev,"raw frame disable failed: %s",strerror(r));
	if((r=brl_send_cmd(ts,BRL_CMD_COORD,coord_on,sizeof(coord_on)))!=0)
		dev_warn(&ts->dev,"coordinate report enable failed: %s",strerror(r));
}

static void brl_report(brl_ts*ts,unsigned count){
	const uint8_t*touch=ts->event+BRL_HEADER_SIZE;
	for(unsigned i=0;i<count;i++,touch+=BRL_TOUCH_SIZE){
		unsigned type=touch[0]&0xfU,id=touch[0]>>4;
		if(type==BRL_POINT_TYPE_STYLUS||type==BRL_POINT_TYPE_STYLUS_HOVER)continue;
		if(id>=BRL_MAX_TOUCH)continue;
		input_mt_slot(&ts->input,id);
		input_mt_report_slot_state(&ts->input,MT_TOOL_FINGER,true);
		touchscreen_report_pos(&ts->input,&ts->prop,
			MIN((uint32_t)brl_le16(touch+2),ts->prop.max_x),
			MIN((uint32_t)brl_le16(touch+4),ts->prop.max_y),true);
		input_report_abs(&ts->input,ABS_MT_TOUCH_MAJOR,MIN(brl_le16(touch+6),255));
	}
	input_mt_sync_frame(&ts->input);
	input_sync(&ts->input);
}

static void brl_touch(brl_ts*ts){
	unsigned count=ts->event[2]&0xfU;
	size_t length;
	if(count>BRL_MAX_TOUCH){
		dev_warn(&ts->dev,"invalid touch count %u",count);
		return;
	}
	/* The first read held two contacts; fetch the rest with the checksum. */
	if(count>2U){
		size_t offset=BRL_HEADER_SIZE+2U*BRL_TOUCH_SIZE+BRL_CHECKSUM_SIZE;
		if(brl_read(ts,ts->touch_data_addr+(uint32_t)offset,ts->event+offset,(count-2U)*BRL_TOUCH_SIZE))return;
	}
	length=count*BRL_TOUCH_SIZE+BRL_CHECKSUM_SIZE;
	if(count&&!brl_checksum_valid(ts->event+BRL_HEADER_SIZE,length)){
		dev_warn(&ts->dev,"touch data checksum error");
		return;
	}
	brl_report(ts,count);
}

static int brl_process_event(brl_ts*ts){
	static const uint8_t clear=0;
	int r;
	CHKRET(mutex_lock(&ts->lock));
	if(!__atomic_load_n(&ts->running,__ATOMIC_ACQUIRE)){
		mutex_unlock(&ts->lock);
		return 0;
	}
	r=brl_read(ts,ts->touch_data_addr,ts->event,BRL_HEADER_SIZE+2U*BRL_TOUCH_SIZE+BRL_CHECKSUM_SIZE);
	if(r||!ts->event[0])goto out;
	if(!brl_checksum_valid(ts->event,BRL_HEADER_SIZE)){
		dev_warn(&ts->dev,"event header checksum error");
		goto clear;
	}
	if(ts->event[0]&BRL_TOUCH_EVENT)brl_touch(ts);
	if(ts->event[0]&BRL_REQUEST_EVENT){
		if(ts->event[2]==BRL_REQUEST_CODE_RESET&&ts->reset_gpio){
			dev_info(&ts->dev,"firmware requested a reset");
			brl_set_reset(ts,false);
			usleep(2000);
			brl_set_reset(ts,true);
			msleep(BRL_RESET_DELAY_MS);
		}else dev_dbg(&ts->dev,"unsupported request %#x",ts->event[2]);
	}
clear:
	r=brl_write(ts,ts->touch_data_addr,&clear,1);
out:
	mutex_unlock(&ts->lock);
	return r;
}

static bool brl_irq_handler(unsigned irq,void*argument){
	brl_ts*ts=argument;
	(void)irq;
	if(!ts||__atomic_load_n(&ts->stopping,__ATOMIC_ACQUIRE)||!__atomic_load_n(&ts->running,__ATOMIC_ACQUIRE))return false;
	if(__atomic_add_fetch(&ts->irq_events,1U,__ATOMIC_RELAXED)==1U)
		dev_info(&ts->dev,"first interrupt on IRQ %u",ts->irq);
	irq_disable(ts->irq);
	if(!__atomic_exchange_n(&ts->irq_pending,true,__ATOMIC_ACQ_REL))complete(&ts->irq_event);
	return true;
}

static int brl_irq_worker(void*argument){
	brl_ts*ts=argument;
	for(;;){
		int r;
		do{
			r=wait_for_completion_handoff(&ts->irq_event);
		}while(r==EINTR);
		if(__atomic_load_n(&ts->stopping,__ATOMIC_ACQUIRE))break;
		if(r)continue;
		if(!__atomic_exchange_n(&ts->irq_pending,false,__ATOMIC_ACQ_REL))continue;
		if((r=brl_process_event(ts))!=0)dev_warn(&ts->dev,"event read failed: %s",strerror(r));
		if(__atomic_load_n(&ts->running,__ATOMIC_ACQUIRE)&&!__atomic_load_n(&ts->stopping,__ATOMIC_ACQUIRE))
			irq_enable(ts->irq);
	}
	return 0;
}

static int brl_start(brl_ts*ts){
	int r;
	CHKRET(mutex_lock(&ts->lock));
	r=brl_power_on(ts);
	if(!r)r=brl_read_version(ts);
	if(!r)r=brl_get_ic_info(ts);
	if(!r&&ts->downstream)brl_select_coordinates(ts);
	if(!r)__atomic_store_n(&ts->running,true,__ATOMIC_RELEASE);
	mutex_unlock(&ts->lock);
	return r;
}

/* The vendor node gives the panel size scaled by its super-resolution factor. */
static int brl_downstream_properties(brl_ts*ts){
	uint32_t max_x=0,max_y=0,factor=1;
	int r;
	if((r=of_read_u32(&ts->dev.of,"goodix,panel-max-x",&max_x))!=0)return r;
	if((r=of_read_u32(&ts->dev.of,"goodix,panel-max-y",&max_y))!=0)return r;
	if(of_read_u32(&ts->dev.of,"goodix,support-super-resolution",&factor)||!factor)factor=1;
	ts->prop=(touchscreen_properties){
		.max_x=(max_x+1U)/factor-1U,
		.max_y=(max_y+1U)/factor-1U,
		.invert_x=of_count_u8(&ts->dev.of,"touchscreen-inverted-x")>=0,
		.invert_y=of_count_u8(&ts->dev.of,"touchscreen-inverted-y")>=0,
		.swap_x_y=of_count_u8(&ts->dev.of,"touchscreen-swapped-x-y")>=0,
	};
	if(!ts->prop.max_x||!ts->prop.max_y||ts->prop.max_x>INT_MAX||ts->prop.max_y>INT_MAX)return ERANGE;
	if((r=input_set_abs_params(&ts->input,ABS_MT_POSITION_X,0,(int)ts->prop.max_x,0,0,0))!=0)return r;
	return input_set_abs_params(&ts->input,ABS_MT_POSITION_Y,0,(int)ts->prop.max_y,0,0,0);
}

static int brl_get_resources(brl_ts*ts,irq_type*type){
	int r;
	errno=0;
	if(!(ts->avdd=regulator_get(&ts->dev,"avdd")))return errno?:EPROBE_DEFER;
	errno=0;
	if(!(ts->vddio=regulator_get(&ts->dev,ts->downstream?"vdd":"vddio")))return errno?:EPROBE_DEFER;
	errno=0;
	ts->reset_gpio=gpiod_get_optional(&ts->dev,ts->downstream?"goodix,reset":"reset",0);
	if(!ts->reset_gpio&&errno)return errno;
	/* Linux reset-gpios are active low (deasserted at 0); the vendor line is raw, high to run. */
	ts->reset_run=ts->downstream;
	if(ts->reset_gpio){
		if((r=gpiod_request(ts->reset_gpio,"goodix-berlin-reset"))!=0)return r;
		if((r=gpiod_direction_output(ts->reset_gpio,!ts->reset_run))!=0)return r;
	}
	if(!ts->downstream)return of_irq_get(&ts->spi->of_node,0,&ts->irq,type);
	/* As goodix,irq-flags = 2: the vendor driver takes the falling edge. */
	errno=0;
	if(!(ts->irq_gpio=gpiod_get(&ts->dev,"goodix,irq",0)))return errno?:EPROBE_DEFER;
	if((r=gpiod_request(ts->irq_gpio,"goodix-berlin-irq"))!=0){
		gpiod_put(ts->irq_gpio);
		ts->irq_gpio=NULL;
		return r;
	}
	if((r=gpiod_direction_input(ts->irq_gpio))!=0)return r;
	if((r=gpiod_to_irq(ts->irq_gpio,&ts->irq))!=0)return r;
	*type=IRQ_TYPE_EDGE_FALLING;
	return 0;
}

static int brl_cleanup(brl_ts*ts){
	int r;
	if(ts->irq_registered){
		irq_disable(ts->irq);
		r=irq_unregister_handler(ts->irq,brl_irq_handler,ts);
		if(r&&r!=ENOENT)return r;
		ts->irq_registered=false;
	}
	__atomic_store_n(&ts->running,false,__ATOMIC_RELEASE);
	if(ts->irq_worker){
		if(ts->worker_started){
			__atomic_store_n(&ts->stopping,true,__ATOMIC_RELEASE);
			complete_all(&ts->irq_event);
			do r=task_join(ts->irq_worker,NULL);while(r==EINTR);
			if(r)return r;
		}else task_free(ts->irq_worker);
		ts->irq_worker=NULL;
		ts->worker_started=false;
	}
	if(ts->input_registered){
		if((r=input_unregister_device(&ts->input))!=0)return r;
		ts->input_registered=false;
	}
	brl_power_off(ts);
	if(ts->avdd){
		regulator_put(ts->avdd);
		ts->avdd=NULL;
	}
	if(ts->vddio){
		regulator_put(ts->vddio);
		ts->vddio=NULL;
	}
	if(ts->irq_gpio){
		gpiod_put(ts->irq_gpio);
		ts->irq_gpio=NULL;
	}
	if(ts->reset_gpio){
		gpiod_put(ts->reset_gpio);
		ts->reset_gpio=NULL;
	}
	free(ts->buf);
	ts->buf=NULL;
	return 0;
}

static int brl_probe(spi_device*spi,const spi_device_id*id){
	brl_ts*ts;
	irq_type type=IRQ_TYPE_NONE;
	int r,cleanup;
	(void)id;
	if(unlikely(!spi||spi->data||!spi->controller||!spi->controller->dev))return EINVAL;
	spi->mode=SPI_MODE_0;
	spi->bits_per_word=8;
	if((r=spi_setup(spi))!=0)return r;
	if(!(ts=zalloc(sizeof(*ts))))return ENOMEM;
	ts->spi=spi;
	ts->dev=(device){
		.id="goodix-berlin",
		.parent=spi->controller->dev,
		.of=spi->of_node,
		.status=DEVICE_STARTED,
	};
	ts->downstream=of_is_compatible(&spi->of_node,"xiaomi,touch-spi");
	mutex_init(&ts->lock,"goodix-berlin");
	completion_init(&ts->irq_event,"goodix-berlin-irq");
	if(!(ts->buf=malloc(BRL_XFER_MAX))){
		r=ENOMEM;
		goto fail;
	}
	/* The vendor binding muxes the touch pins from its own node. */
	if(ts->downstream&&(r=pinctrl_select_state(&ts->dev,"pmx_ts_active"))!=0&&r!=ENOENT)goto fail;
	if((r=brl_get_resources(ts,&type))!=0)goto fail;
	if((r=brl_start(ts))!=0){
		dev_err(&ts->dev,"controller start failed: %s",strerror(r));
		goto fail;
	}
	ts->input.name="Goodix Berlin Touchscreen";
	ts->input.phys="input/ts";
	ts->input.dev=&ts->dev;
	ts->input.id.bustype=BUS_SPI;
	ts->input.kind=INPUT_DEVICE_TOUCHSCREEN;
	if(ts->downstream)r=brl_downstream_properties(ts);
	else{
		if(!(r=input_set_abs_params(&ts->input,ABS_MT_POSITION_X,0,UINT16_MAX,0,0,10))&&
		   !(r=input_set_abs_params(&ts->input,ABS_MT_POSITION_Y,0,UINT16_MAX,0,0,10)))
			r=touchscreen_parse_properties(&ts->input,true,&ts->prop);
	}
	if(r)goto fail;
	if((r=input_set_abs_params(&ts->input,ABS_MT_TOUCH_MAJOR,0,255,0,0,0))!=0)goto fail;
	if((r=input_mt_init_slots(&ts->input,BRL_MAX_TOUCH,INPUT_MT_DIRECT|INPUT_MT_DROP_UNUSED))!=0)goto fail;
	if((r=input_register_device(&ts->input))!=0)goto fail;
	ts->input_registered=true;
	if(type!=IRQ_TYPE_NONE&&(r=irq_set_type(ts->irq,type))!=0&&r!=ENOTSUP)goto fail;
	ts->irq_worker=task_create_kernel_ex("goodix-berlin-irq",brl_irq_worker,ts,TASK_PRIORITY_DEFAULT,false);
	if(!ts->irq_worker){
		r=errno?:ENOMEM;
		goto fail;
	}
	if((r=irq_register(ts->irq,brl_irq_handler,ts,"goodix-berlin"))!=0)goto fail;
	ts->irq_registered=true;
	irq_disable(ts->irq);
	if((r=task_start(ts->irq_worker))!=0)goto fail;
	ts->worker_started=true;
	spi->data=ts;
	irq_enable(ts->irq);
	dev_info(&ts->dev,"SPI touchscreen registered, %ux%u, IRQ %u",
		ts->prop.max_x+1U,ts->prop.max_y+1U,ts->irq);
	return 0;
fail:
	spi->data=NULL;
	cleanup=brl_cleanup(ts);
	if(cleanup){
		spi->data=ts;
		dev_warn(&ts->dev,"probe failed (%s), retain binding for teardown retry: %s",
			strerror(r),strerror(cleanup));
		return 0;
	}
	free(ts);
	return r;
}

static int brl_remove(spi_device*spi){
	brl_ts*ts=spi?spi->data:NULL;
	int r;
	if(!ts)return 0;
	if((r=brl_cleanup(ts))!=0)return r;
	spi->data=NULL;
	free(ts);
	return 0;
}

static const spi_device_id brl_ids[]={{.name="gt9916"},{}};
static const of_match brl_matches[]={
	{.compatible="goodix,gt9916"},
	/* Xiaomi's binding names any Goodix SPI part; Berlin-D is the only one it describes on SM8750. */
	{.compatible="xiaomi,touch-spi"},
	{}
};

static spi_driver brl_driver={
	.name="goodix-berlin",
	.id_table=brl_ids,
	.of_match_table=brl_matches,
	.probe=brl_probe,
	.remove=brl_remove,
};

static void brl_init(void){
	int r=spi_register_driver(&brl_driver);
	if(r&&r!=EEXIST)log_warn("Goodix Berlin SPI driver registration failed: %s",strerror(r));
}

KERNEL_CONSTRUCTOR(brl_init);
INITDATA(brl_driver,INITDATA_SPI_DRIVER,&brl_driver);
