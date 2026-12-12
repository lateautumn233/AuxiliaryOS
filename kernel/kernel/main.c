/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Kernel entrypoint
 *
 */

#include<errno.h>
#include<defines.h>
#include<generated/build-info.h>
#include<kernel/task/handoff.h>
#include<assert.h>
#include<stdint.h>
#include<stdbool.h>
#include<stddef.h>
#include<string.h>
#include<limits.h>
#include<list.h>
#include<kernel/core/log.h>
#include<kernel/core/boot.h>
#include<kernel/core/boot-info.h>
#include<kernel/core/fdt.h>
#include<kernel/core/of.h>
#include<kernel/core/of-tree.h>
#include<kernel/core/driver.h>
#include<kernel/core/kernel.h>
#include <kernel/core/boot-trace.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/numa.h>
#include <kernel/mm/inventory.h>
#include<kernel/core/initdata.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/dyndbg.h>
#include<kernel/firmware/efi-rt.h>
#include<kernel/firmware/firmware.h>
#include<kernel/firmware/acpi-input.h>
#include<kernel/core/spinlock.h>
#include<kernel/fs/filesystem.h>
#include<kernel/fs/devtmpfs.h>
#include<kernel/task/tombstone.h>
#include<kernel/fs/sysfs.h>
#include<kernel/tty/tty.h>
#include<kernel/task/fd.h>
#include<kernel/fs/pipe.h>
#include<kernel/fs/cpio.h>
#include<kernel/core/reboot.h>
#include<kernel/core/feature.h>
#include<kernel/task/task.h>
#include<kernel/task/wait-event.h>
#include<kernel/core/irq.h>
#include<kernel/time/timer.h>
#include<kernel/ipc/ipcbus.h>
#include<kernel/tests/selftest.h>
#include<kernel/security/security.h>
#include<kernel/security/mac.h>
#include<kernel/task/cgroup.h>
#include<kernel/soc/cpu.h>
#include<kernel/interaction/display/display.h>
#include<kernel/video/bootlogo.h>
#include<kernel/video/kiosk-guard.h>
#include<config.h>
#include<platform.h>
#include"test.h"

/*
 * The first userspace program, process 1: the service manager, unless
 * rdinit= names another, as Linux takes it from an initramfs. init= is left
 * alone: Android's bootloader passes init=/init for its own userspace.
 */
static char kernel_init_path[256]="/usr/bin/esysmgr";
static bool kernel_core_wait=true;
static unsigned kernel_core_timeout=30000;
REGISTER_CMDLINE(core_wait){
	.key="init.core_wait=",
	.type=cmd_cb_bool,
	.target.boolean=&kernel_core_wait,
	.val_len=sizeof(kernel_core_wait),
};
REGISTER_CMDLINE(core_timeout){
	.key="init.core_timeout_ms=",
	.type=cmd_cb_unsigned,
	.target.uint32=&kernel_core_timeout,
	.val_len=sizeof(kernel_core_timeout),
	.min.uint32=1,.max.uint32=30000,
};
REGISTER_CMDLINE(rdinit){
	.key="rdinit=",
	.type=cmd_cb_str,
	.target.ptr=kernel_init_path,
	.val_len=sizeof(kernel_init_path),
};

volatile int kernel_running=false;

/*
 * First real kernel task. Everything that wants to block, sleep or wait for
 * another task has to run from a task context rather than from the boot
 * path, so late initialization lives here.
 */
static void list_root(void){
	int r;
	size_t i,size;
	file*root=NULL,*fo;
	char name[FILE_NAME_MAX];
	if(unlikely((r=file_open(NULL,&root,"/",FILE_READ))!=0)){
		log_error("open the root failed: %s",strerror(r));
		return;
	}
	for(i=0;;i++){
		if(file_readdir(root,i,name,sizeof(name))!=0)break;
		if(file_open(root,&fo,name,FILE_READ)!=0){
			log_verb("  %s", name);
			continue;
		}
		size=0;
		if(fo->type==FILE_FOLDER)log_verb("  %s/",name);
		else if(file_get_size(fo,&size)==0)
			log_verb("  %s (%"FMT_S" bytes)",name,size);
		else log_verb("  %s",name);
		file_unref(fo);
	}
	file_unref(root);
}

static void kernel_init_root(void){
	int r;

	// initialize filesystem
	filesystem_init();

	// and the console pseudo filesystem, which backs descriptors 0, 1 and 2
	console_file_init();

	// and the pipe one, which nothing mounts and only pipe2 can reach
	pipe_init();

	PANIC_IF((r=kifs_init()),"initialize kernel root failed: %s",strerror(r));
	if(unlikely((r=procfs_init())!=0))
		log_warn("initialize procfs failed: %s",strerror(r));
	if(unlikely((r=sysfs_init())!=0))
		log_warn("initialize sysfs failed: %s",strerror(r));
	else if(unlikely((r=cgroup_init())!=0))
		log_warn("mount cgroup2 failed: %s",strerror(r));

	/* Register Linux-compatible devices, then materialize them under /dev. */
	PANIC_IF(memdev_init()!=0,"initialize memory devices failed: %s",strerr);
#ifdef CONFIG_FUSE_FS
	extern int fuse_dev_init(void);
	PANIC_IF(fuse_dev_init()!=0,"initialize FUSE device failed: %s",strerr);
#endif
	PANIC_IF(tty_init()!=0,"initialize tty devices failed: %s",strerr);
	PANIC_IF(devtmpfs_init()!=0,"mount devtmpfs failed: %s",strerr);
}

static bool core_ready;
static bool boot_completed;
static uint64_t boot_completed_ms;
static wait_queue boot_wait=wait_queue_initiator("boot-complete");

bool kernel_boot_completed(void){
	return __atomic_load_n(&boot_completed,__ATOMIC_ACQUIRE);
}

uint64_t kernel_boot_completed_ms(void){
	return __atomic_load_n(&boot_completed_ms,__ATOMIC_ACQUIRE);
}

int kernel_boot_wait_completed(uint64_t timeout_ms){
	return wait_event_timeout(&boot_wait,kernel_boot_completed(),timeout_ms);
}
static wait_queue core_wait=wait_queue_initiator("core-ready");

static int kernel_core_ready(ipcbus_kcall*call,void*priv){
	(void)priv;
	if(ipcbus_kcall_role(call)!=AUX_ROLE_MANAGER)return -EPERM;
	__atomic_store_n(&core_ready,true,__ATOMIC_RELEASE);
	wait_queue_wake_all(&core_wait);
	return 0;
}

static void kernel_boot_state(const char*state){
	static ipcbus_kproperty*props[2];
	static const char*const names[]={"State","Timestamp"};
	uint64_t buf[2][16];
	ipcbus_writer w;
	const void*data[2];
	size_t len[2];
	uint64_t now=timer_read_milliseconds();
	int r;
	for(size_t i=0;i<ARRAY_SIZE(props);i++){
		ipcbus_writer_init(&w,buf[i],sizeof(buf[i]));
		if(i)ipcbus_write_int(&w,(int64_t)now);
		else ipcbus_write_string(&w,state);
		PANIC_IF((r=ipcbus_writer_finish(&w,&data[i],&len[i])),"encode boot state: %s",strerror(r));
	}
	if(!props[0]){
		for(size_t i=0;i<ARRAY_SIZE(props);i++){
			r=ipcbus_kproperty_create("/kernel/boot",names[i],IPCBUS_PROP_READONLY,data[i],len[i],NULL,NULL,&props[i]);
			PANIC_IF(r,"publish boot state: %s",strerror(r));
		}
	}else{
		r=ipcbus_kproperty_set_many(props,data,len,ARRAY_SIZE(props));
		PANIC_IF(r,"update boot state: %s",strerror(r));
	}
	if(!strcmp(state,"completed"))log_info("kernel boot completed at %llu ms",(unsigned long long)now);
}

static task*kernel_start_init(char**argv,char**envp,const char*mode){
	int r;
	task*init=user_task_create_init_args("init",kernel_init_path,argv,envp);
	PANIC_IF(!init,"no userspace init could be created: %s",strerr);
	log_info("init: starting %s%s%s",kernel_init_path,mode[0]?" ":"",mode);
	PANIC_IF((r=task_start(init)),"start the userspace init failed: %s",strerror(r));
	return init;
}

static bool acpi_available(void){
	return boot_info.source==BOOT_SOURCE_ACPI&&!boot_info.acpi_error;
}

static int kernel_init_task(void*arg){
	int r,code=0;
	task*init=NULL;
	bool poweroff,late;
	ipcbus_kmethod*ready;
	const char*init_mode;
	char*init_argv[]={kernel_init_path,NULL,NULL,NULL};
	char*init_envp[]={"PATH=/usr/bin","HOME=/","TERM=linux",NULL};
	(void)arg;
	log_verb("kernel init task running");
	if(acpi_available())
		PANIC_IF(acpi_interpreter_initialize()!=0,"initialize ACPI interpreter failed: %s",strerr);
	if(acpi_available())
		PANIC_IF(acpi_namespace_scan()!=0,"enumerate ACPI namespace failed: %s",strerr);
	kernel_init_root();
	mac_bootstrap();
	kernel_boot_state("starting");
	PANIC_IF((r=ipcbus_kmethod_create("/kernel/boot","CoreReady",kernel_core_ready,NULL,&ready)),
		"publish core handshake: %s",strerror(r));
	initdata_run_task_init();
	poweroff=kernel_test_init_args(init_argv,ARRAY_SIZE(init_argv),&init_mode);
	late=init_mode[0]||selftest_requested()||cmdline_lookup("kernel_only_test")>=0||
		!kernel_core_wait||(cmdline_lookup("rdinit")>=0&&cmdline_lookup("init.core_wait")<0);
	/* Test userspace still follows all device-dependent kernel self tests. */
	if(!late){
		init=kernel_start_init(init_argv,init_envp,init_mode);
		r=wait_event_timeout(&core_wait,__atomic_load_n(&core_ready,__ATOMIC_ACQUIRE),kernel_core_timeout);
		if(r==ETIMEDOUT)log_warn("PID 1 core-ready timed out; continuing device probing");
		else{
			PANIC_IF(r,"wait for core-ready: %s",strerror(r));
			log_info("init core ready at %llu ms",(unsigned long long)timer_read_milliseconds());
		}
	}
	initramfs_load();
	tombstone_init();
	firmware_root_ready();
	kernel_boot_state("probing");
	device_probe_all();
	firmware_storage_ready();
	device_probe_all();
	PANIC_IF(!irq_is_ready(),"no interrupt controller was enumerated after probing");
	console_populate();
	PANIC_IF(tty_populate()!=0,"populate tty devices failed: %s",strerr);
	/* A CPU, IRQ domain or clocksource may have become ready after the last
	 * probe pass; converge deferred devices before the boot inventory. */
	device_schedule_deferred_probe();
	device_flush_deferred_probe();
	initdata_run_probe_init();
	kernel_boot_state("completed");
	__atomic_store_n(&boot_completed_ms,timer_read_milliseconds(),__ATOMIC_RELEASE);
	__atomic_store_n(&boot_completed,true,__ATOMIC_RELEASE);
	wait_queue_wake_all(&boot_wait);
	device_schedule_deferred_probe();
	log_verb("root filesystem contents:");
	list_root();
	sched_dump();
	irq_dump();
	if(kernel_test_kernel_only())return 0;
	if(late)init=kernel_start_init(init_argv,init_envp,init_mode);
	/* Keep the task object until the system-wide userspace init exits. */
	if(unlikely((r=task_join_handoff(init,&code))!=0))
		panic("wait for userspace init failed: %s",strerror(r));
	log_info("userspace init exited with %d",code);
	if(!poweroff)
		panic("Attempted to kill init! exitcode=0x%08x",code);
	kernel_test_power_off();
	return 0;
}

void kernel_runner(cpu*c){
	static bool handoff_logged;
	if(!__atomic_exchange_n(&handoff_logged,true,__ATOMIC_RELAXED))
		log_debug("switching CPU %"FMT_UN" to scheduler",c->index);
	sched_idle_loop();
}

cdecl_attr_used
void kernel_main(void){
	int r;
	task*runner;
	arch_set_cpu_pointer(NULL);
	mm_inventory_init();
	spinlock_set_enabled(true);
	kernel_running=true;

	// init kernel heap for malloc/free
	mm_heap_init();

	// create boot cpu
	cpus_init_boot();

	// print version
	log_info(
		"Kernel version %s (%s) %s",
		CONFIG_VERSION,
		CONFIG_BUILD_FQDN,
		CONFIG_BUILD_DATE
	);

	// validate device tree
	kernel_check_fdt();
	/* Apply only the immutable boot policy captured before userspace exists. */
	PANIC_IF(kiosk_guard_boot_init()!=0,"initialize kiosk boot policy failed: %s",strerr);

	// early cmdline
	/* Enable selected debug call sites before any device initcall can log. */
	dyndbg_cmdline_apply();
	cmdline_call_setup(INITDATA_EARLY_CMDLINE);

	// init system root device
	PANIC_IF(
		(!device_init_model()||!drv_system),
		"Initialize root device failed: %s",strerr
	);

	// init boot serial devices and flush log buffer
	if(boot_info.source!=BOOT_SOURCE_ACPI){
		boot_serial_init();
		bootlogo_show_early();
		boot_trace_dump_log();
	}

	// probe uefi runtime
	efi_runtime_init();

	// no clocksource or reboot notifier exists yet
	if(kernel_test_early_panic())panic("deliberate early panic test");

	// initialize early consoles
	console_populate();

	// call cmdline parameters setup
	if(cmdline_get_length()>0)
		log_info("Command line: %s",strstr(cmdline_get(),"qcom_qtee.pin=")?
			"[redacted]":cmdline_get());

	cmdline_call_setup(INITDATA_CMDLINE);
	security_init();

	// probe cpu features
	cpu_feature_init();

	/*
	 * Validate and register firmware tables before architecture setup. The
	 * early handlers only need the boot heap and the initial direct map, and
	 * their diagnostics make a later platform failure attributable.
	 */
	if(acpi_available()){
		int error=acpi_input_initialize(boot_info.acpi_root);
		if(!error)error=acpi_table_dispatch(ACPI_PHASE_EARLY);
		if(error){
			boot_info.acpi_error=error;
			PANIC_IF(!boot_info_acpi_forced(),
				"initialize ACPI input failed: %s",strerror(error));
			log_error("ACPI input disabled after forced failure: %s",strerror(error));
		}
	}

	// early setup
	arch_early_setup();

	// init system memory and mmu
	mm_init();
	of_tree_init_default();
	if(!acpi_available())boot_serial_attach_ramoops();
	// boot serial sources that needed the live physical map
	boot_serial_init_late();

	if(acpi_available()){
		PANIC_IF(acpi_platform_create()!=0,"create ACPI platform devices failed: %s",strerr);
		boot_serial_init();
		bootlogo_show_early();
		boot_trace_dump_log();
	}

	// probe all secondary cpu
	if(acpi_available())
		PANIC_IF(acpi_platform_probe_cpus()!=0,"probe ACPI cpus failed: %s",strerr);
	else if(boot_info.source!=BOOT_SOURCE_ACPI)cpus_probe_fdt();
	if(numa_bind_cpus()!=0)log_warn("bind NUMA CPUs failed");

	// create all devices
	driver_scan_all();

	// init platform mmu
	mm_mmu_init();
	security_freeze();

	// setup cpu
	arch_cpu_setup();

	// start all secondary cpu
	cpus_start_all();
	if(numa_bind_cpus()!=0)log_warn("refresh NUMA CPUs failed");

	/*
	 * Create the first kernel task before any constructor or device probe can
	 * create a worker. PID 1 remains reserved for userspace init, so this task
	 * receives PID 2. It brings the devices and the root up once scheduled.
	 */
	runner=task_create_kernel("kernel_main",kernel_init_task,NULL);
	PANIC_IF(!runner,"create kernel_main task failed: %s",strerr);
	PANIC_IF(
		task_get_pid(runner)!=2,
		"kernel_main received pid %"FMT_32", expected 2",task_get_pid(runner)
	);
	PANIC_IF(
		(r=task_start(runner))!=0,
		"start kernel_main task failed: %s",strerror(r)
	);

	// call all kernel constructor, which queue their own tasks such as the boot logo's
	initdata_run_constructor();

	/*
	 * Everything the scheduler needs is up: memory, the interrupt controller
	 * and the timer arch_cpu_setup() probed, and the secondary cpus. Create
	 * the idle task of this cpu and allow task switching.
	 */
	PANIC_IF(sched_init_cpu()!=0,"Initialize scheduler failed: %s",strerr);
	sched_start();

	// run tasks
	kernel_runner(cpu_get_current());
}

void secondary_main(cpu*c){

	// initialize secondary cpu
	cpus_init_secondary(c);

	/*
	 * Boot-time device discovery and filesystem setup are deliberately
	 * single-threaded.  Per-cpu initialization requests still have to run
	 * here (the PMU probe uses this handoff), but idle-task allocation and
	 * scheduler housekeeping must wait for the boot cpu to publish
	 * sched_start().  Both work submission and sched_start() send an event,
	 * so an event arriving just before wfe is retained by the architecture.
	 */
	while(!sched_is_enabled()){
		runnable_t*todo;
		if((todo=__atomic_exchange_n(&c->todo,NULL,__ATOMIC_ACQUIRE))){
			todo(c);
		}else cpu_wait();
	}

	/*
	 * Initialize the banked interrupt-controller state and start the periodic
	 * timer only once their interrupts can be consumed.  This also keeps a
	 * stale firmware timer from interrupting half-complete cpu startup.
	 */
	irq_init_cpu();
	arch_timer_irq_init();

	// run tasks
	kernel_runner(c);
}
