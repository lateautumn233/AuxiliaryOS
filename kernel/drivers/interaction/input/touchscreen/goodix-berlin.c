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
#ifdef ACPI_DT_HOST
#include<kernel/firmware/acpi-dt.h>
#else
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

#include "goodix-berlin-wire.h"

#define BRL_SPI_READ_PREFIX 8U
#define BRL_SPI_WRITE_PREFIX 5U
#define BRL_RESET_DELAY_MS 100U
#define BRL_MODE_ATTEMPTS 3U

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
	bool irq_pending;
	bool stopping;
	bool active;
	brl_map map;
	unsigned irq;
	completion irq_event;
	task*irq_worker;
	uint8_t tx[BRL_IC_INFO_MAX_LEN+BRL_SPI_READ_PREFIX];
	uint8_t rx[BRL_IC_INFO_MAX_LEN+BRL_SPI_READ_PREFIX];
}brl_ts;

/* Probe owns the bus buffers until the single event worker starts. Keep
 * DMA receive storage separate from the transmit command and dummy bytes. */
static int brl_transfer(brl_ts*ts,uint32_t addr,const void*src,void*dst,size_t n){
	size_t prefix=dst?BRL_SPI_READ_PREFIX:BRL_SPI_WRITE_PREFIX;
	if(!n||n>BRL_IC_INFO_MAX_LEN)return EINVAL;
	ts->tx[0]=dst?0xf1:0xf0;
	for(unsigned i=0;i<4;i++)ts->tx[1+i]=(uint8_t)(addr>>(24-8*i));
	if(dst){
		memset(ts->tx+5,0xff,3);
		memzero(ts->tx+prefix,n);
	}else memcpy(ts->tx+prefix,src,n);
	spi_transfer xfer={.tx_buf=ts->tx,.rx_buf=dst?ts->rx:NULL,.len=prefix+n};
	int r=spi_sync_transfer(ts->spi,&xfer,1);
	if(!r&&dst)memcpy(dst,ts->rx+prefix,n);
	return r;
}

static int brl_read(brl_ts*ts,uint32_t addr,void*dst,size_t n){
	return brl_transfer(ts,addr,NULL,dst,n);
}

static int brl_write(brl_ts*ts,uint32_t addr,const void*src,size_t n){
	return brl_transfer(ts,addr,src,NULL,n);
}

static void brl_set_reset(brl_ts*ts,bool run){
	if(ts->reset_gpio)gpiod_set_value(ts->reset_gpio,run?ts->reset_run:!ts->reset_run);
}

static void brl_power_off(brl_ts*ts){
	brl_set_reset(ts,false);
	if(ts->avdd_on&&!regulator_disable(ts->avdd))ts->avdd_on=false;
	if(ts->vddio_on&&!regulator_disable(ts->vddio))ts->vddio_on=false;
}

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
	msleep(BRL_RESET_DELAY_MS);
	return 0;
fail:
	brl_power_off(ts);
	return r;
}

static int brl_identify(brl_ts*ts){
	uint8_t version[28],size[2];
	int r=brl_read(ts,BRL_FW_VERSION_ADDR,version,sizeof(version));
	if(r)return r;
	if(!brl_checksum_valid(version,sizeof(version))||memcmp(version+10,"9916",4))return ENODEV;
	if((r=brl_read(ts,BRL_IC_INFO_ADDR,size,sizeof(size))))return r;
	unsigned n=brl_le16(size);
	if(n<32||n>BRL_IC_INFO_MAX_LEN)return EINVAL;
	/* Use the otherwise idle TX buffer after the synchronous transfer. */
	if((r=brl_read(ts,BRL_IC_INFO_ADDR,ts->tx,n)))return r;
	if(!brl_parse_map(ts->tx,n,&ts->map))return EINVAL;
	dev_info(&ts->dev,"GT9916 patch %02x%02x%02x%02x events %#x commands %#x",
		version[18],version[19],version[20],version[21],ts->map.event,ts->map.command);
	return 0;
}

/* Byte 0 status, 1 ack, 2 length, 3 command, then data and a 16-bit sum from the length byte on. */
static int brl_send_cmd(brl_ts*ts,uint8_t cmd,const uint8_t*data,uint8_t count){
	uint8_t tx[BRL_CMD_LEN]={0},rx[BRL_CMD_LEN];
	uint8_t length=(uint8_t)(4U+count);
	uint16_t sum=0;
	int r;
	if(!ts->map.command||count>BRL_CMD_LEN-6U)return EINVAL;
	tx[2]=length;
	tx[3]=cmd;
	if(count)memcpy(tx+4,data,count);
	for(unsigned i=2;i<length;i++)sum=(uint16_t)(sum+tx[i]);
	tx[length]=(uint8_t)sum;
	tx[length+1U]=(uint8_t)(sum>>8);
	for(unsigned attempt=0;attempt<6U;attempt++){
		if((r=brl_write(ts,ts->map.command,tx,sizeof(tx)))!=0)return r;
		for(unsigned poll=0;poll<6U;poll++){
			if((r=brl_read(ts,ts->map.command,rx,sizeof(rx)))!=0)return r;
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
 * on-chip coordinate report, as the vendor driver does when it leaves that
 * mode. Nothing reads the mode back: only both commands acknowledged count.
 */
static int brl_configure(brl_ts*ts){
	static const uint8_t raw_off[]={2,0},coord_on[]={1};
	int r=ENODEV;
	for(unsigned i=0;i<4;i++){
		if(i)msleep(20);
		r=brl_identify(ts);
		if(!r||r==ESHUTDOWN)break;
	}
	if(r||!ts->downstream)return r;
	for(unsigned attempt=0;attempt<BRL_MODE_ATTEMPTS;attempt++){
		r=brl_send_cmd(ts,BRL_CMD_RAW_DATA,raw_off,sizeof(raw_off));
		if(!r)r=brl_send_cmd(ts,BRL_CMD_COORD,coord_on,sizeof(coord_on));
		if(!r)break;
	}
	if(r)ts->map=(brl_map){0};
	return r;
}

static void brl_report(brl_ts*ts,const brl_frame*frame){
	for(unsigned id=0;id<BRL_MAX_TOUCH;id++){
		if(!(frame->mask&BIT(id)))continue;
		input_mt_slot(&ts->input,id);
		input_mt_report_slot_state(&ts->input,MT_TOOL_FINGER,true);
		touchscreen_report_pos(&ts->input,&ts->prop,
			frame->finger[id].x,frame->finger[id].y,true);
		input_report_abs(&ts->input,ABS_MT_TOUCH_MAJOR,MIN(frame->finger[id].major,255));
	}
	input_mt_sync_frame(&ts->input);
	input_sync(&ts->input);
	ts->active=frame->mask!=0;
}

static void brl_release_all(brl_ts*ts){
	if(ts->active)brl_report(ts,&(brl_frame){0});
}

/* Snapshot all ten slots before ACK. Never publish a partial frame or
 * acknowledge a reset through an address from the previous boot. */
static int brl_process_event(brl_ts*ts){
	static const uint8_t clear=0;
	uint8_t data[BRL_EVENT_SIZE];
	brl_frame frame;
	if(!ts->map.event)return brl_configure(ts);
	int r=brl_read(ts,ts->map.event,data,sizeof(data));
	if(r)return r;
	brl_result result=brl_decode(data,sizeof(data),ts->prop.max_x,ts->prop.max_y,&frame);
	if(result==BRL_IDLE)return EAGAIN;
	if((r=brl_write(ts,ts->map.event,&clear,1)))return r;
	if(result==BRL_INVALID)return EINVAL;
	if(result==BRL_CONTACTS)brl_report(ts,&frame);
	if(result==BRL_RESET&&ts->reset_gpio){
		brl_release_all(ts);
		ts->map=(brl_map){0};
		brl_set_reset(ts,false);
		usleep(2000);
		brl_set_reset(ts,true);
		msleep(BRL_RESET_DELAY_MS);
		return brl_configure(ts);
	}
	return 0;
}

static bool brl_irq_handler(unsigned irq,void*argument){
	brl_ts*ts=argument;
	if(__atomic_load_n(&ts->stopping,__ATOMIC_ACQUIRE))return false;
	irq_disable(irq);
	if(!__atomic_exchange_n(&ts->irq_pending,true,__ATOMIC_ACQ_REL))complete(&ts->irq_event);
	return true;
}

static int brl_irq_worker(void*argument){
	brl_ts*ts=argument;
	unsigned errors=0;
	while(!__atomic_load_n(&ts->stopping,__ATOMIC_ACQUIRE)){
		/* Recover a missed falling edge even when the controller keeps
		 * INT asserted. Check more often during a gesture. */
		int r=wait_for_completion_handoff_timeout(&ts->irq_event,ts->active?16:100);
		if(__atomic_load_n(&ts->stopping,__ATOMIC_ACQUIRE))break;
		if(r==EINTR)continue;
		if(r&&r!=ETIMEDOUT)return r;
		bool masked=__atomic_exchange_n(&ts->irq_pending,false,__ATOMIC_ACQ_REL);
		r=brl_process_event(ts);
		if(r==EAGAIN&&errors&&ts->active){
			brl_release_all(ts);
			errors=0;
		}else if(r&&r!=ESHUTDOWN&&r!=EAGAIN){
			if(!errors)dev_warn(&ts->dev,"event failed: %s",strerror(r));
			if(++errors>=3)brl_release_all(ts);
			msleep(5);
		}else errors=0;
		if(masked&&!__atomic_load_n(&ts->stopping,__ATOMIC_ACQUIRE))irq_enable(ts->irq);
	}
	return 0;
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
	if(!ts->reset_gpio&&errno&&errno!=ENODEV&&errno!=ENOENT)return errno;
	errno=0;
	/* Linux reset-gpios are active low (deasserted at 0); the vendor line is raw, high to run. */
	ts->reset_run=ts->downstream;
	if(ts->reset_gpio){
		if((r=gpiod_request(ts->reset_gpio,"goodix-berlin-reset"))!=0){
			gpiod_put(ts->reset_gpio);
			ts->reset_gpio=NULL;
			return r;
		}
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
	__atomic_store_n(&ts->stopping,true,__ATOMIC_RELEASE);
	if(ts->irq_registered){
		irq_disable(ts->irq);
		r=irq_unregister_handler(ts->irq,brl_irq_handler,ts);
		if(r&&r!=ENOENT)return r;
		ts->irq_registered=false;
	}
	if(ts->irq_worker){
		if(ts->worker_started){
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
	return 0;
}

static int brl_probe(spi_device*spi,const spi_device_id*id){
	brl_ts*ts;
	irq_type type=IRQ_TYPE_NONE;
	int r,cleanup;
	(void)id;
	if(unlikely(!spi||spi->data||!spi->controller||!spi->controller->dev))return EINVAL;
	if(!spi->max_speed_hz||spi->max_speed_hz>15000000U)spi->max_speed_hz=15000000U;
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
	completion_init(&ts->irq_event,"goodix-berlin-irq");
	/* The vendor binding muxes the touch pins from its own node. */
	if(ts->downstream&&(r=pinctrl_select_state(&ts->dev,"pmx_ts_active"))!=0&&r!=ENOENT)goto fail;
	if((r=brl_get_resources(ts,&type))!=0)goto fail;
	if((r=brl_power_on(ts))||(r=brl_configure(ts))){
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

#endif
static const of_match brl_matches[]={
	{.compatible="goodix,gt9916"},
	/* Xiaomi's binding names any Goodix SPI part; Berlin-D is the only one it describes on SM8750. */
	{.compatible="xiaomi,touch-spi"},
	{}
};

#ifdef ACPI_DT_HOST
ACPI_DRIVER_HOST(goodix_berlin_acpi,brl_matches,false);
#else
extern const struct driver_acpi_ops goodix_berlin_acpi;
static const spi_device_id brl_ids[]={{.name="gt9916"},{}};
static spi_driver brl_driver={
	.acpi=&goodix_berlin_acpi,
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
#endif
