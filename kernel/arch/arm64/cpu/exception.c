/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * ARM64 Exception process
 *
 */

#include<asm.h>
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<stdint.h>
#include<limits.h>
#include<stddef.h>
#include<string.h>
#include<stdlib.h>
#include<stdio.h>
#include<stdbool.h>
#include<list.h>
#include<udisasm.h>
#include<platform.h>
#include<exception.h>
#include<implement.h>
#include<reference/current_el.h>
#include<reference/sctlr.h>
#include<reference/esr.h>
#include<context.h>
#include<kernel/core/log.h>
#include<kernel/task/context.h>
#include<kernel/core/kernel.h>
#include<kernel/core/debugging.h>
#include<kernel/core/spinlock.h>
#include<kernel/mm/fault.h>
#include<kernel/fs/filesystem.h>
#include<kernel/mm/vma.h>
#include<kernel/task/task.h>
#include<kernel/task/signal.h>
#include<probe-access.h>
#include<kernel/core/irq.h>
#include<irqflags.h>
#include<kernel/task/syscall.h>
#include<kernel/task/exec.h>
#include<kernel/task/handoff.h>
#include<mitigations.h>
#include<mmu.h>
#include<reference/mair.h>

#define FMT_ADR "0x%016"FMT_H64

#if defined(CONFIG_FULL_SELFTEST) && CONFIG_FULL_SELFTEST
extern void seccomp_fast_return_test_hook(void);
#endif

static const char*exception_type_to_str(exception_type type,const char*str){
	switch(type&EXC_TYPE_MASK){
		case EXC_TYPE_SYNC:return "Synchronous";
		case EXC_TYPE_IRQ:return "IRQ";
		case EXC_TYPE_FIQ:return "FIQ";
		case EXC_TYPE_SERR:return "System Error";
		default:return str;
	}
}

static const char*exception_el_to_str(exception_type type,const char*str){
	switch(type&EXC_EL_MASK){
		case EXC_EL_CUR:return "Current EL";
		case EXC_EL_LOW:return "Lower EL";
		default:return str;
	}
}

static const char*exception_sp_to_str(exception_type type,const char*str){
	switch(type&EXC_SP_MASK){
		case EXC_SP_EL0:return "EL0 SP";
		case EXC_SP_ELX:return "Current SP";
		default:return str;
	}
}

static const char*exception_low_to_str(exception_type type,const char*str){
	switch(type&EXC_LOW_MASK){
		case EXC_LOW_AARCH32:return "arm32";
		case EXC_LOW_AARCH64:return "arm64";
		default:return str;
	}
}

static void print_reg(cpu_context_aarch64*cpu){
	uint64_t ec=(cpu->esr&0xFC000000)>>26;
	uint64_t il=(cpu->esr>>25)&1;
	uint64_t iss=cpu->esr&0x1FFFFFF;
	#define X(_n) cpu->x##_n
	log_emerg("CPU General Registers");
	log_emerg("  X0:  "FMT_ADR" X1:  "FMT_ADR" X2:  "FMT_ADR" X3:  "FMT_ADR,X(0),X(1),X(2),X(3));
	log_emerg("  X4:  "FMT_ADR" X5:  "FMT_ADR" X6:  "FMT_ADR" X7:  "FMT_ADR,X(4),X(5),X(6),X(7));
	log_emerg("  X8:  "FMT_ADR" X9:  "FMT_ADR" X10: "FMT_ADR" X11: "FMT_ADR,X(8),X(9),X(10),X(11));
	log_emerg("  X12: "FMT_ADR" X13: "FMT_ADR" X14: "FMT_ADR" X15: "FMT_ADR,X(12),X(13),X(14),X(15));
	log_emerg("  X16: "FMT_ADR" X17: "FMT_ADR" X18: "FMT_ADR" X19: "FMT_ADR,X(16),X(17),X(18),X(19));
	log_emerg("  X20: "FMT_ADR" X21: "FMT_ADR" X22: "FMT_ADR" X23: "FMT_ADR,X(20),X(21),X(22),X(23));
	log_emerg("  X24: "FMT_ADR" X25: "FMT_ADR" X26: "FMT_ADR" X27: "FMT_ADR,X(24),X(25),X(26),X(27));
	log_emerg("  X28: "FMT_ADR" FP:  "FMT_ADR" LR:  "FMT_ADR" SP:  "FMT_ADR,X(28),cpu->fp,cpu->lr,cpu->sp);
	#undef X
	log_emerg("CPU Special Registers");
	log_emerg("  ESR: "FMT_ADR" SPSR: "FMT_ADR,cpu->esr,cpu->spsr);
	log_emerg("  ELR: "FMT_ADR" FPSR: 0x%08x FPCR: 0x%08x",cpu->elr,(unsigned)cpu->fpsr,(unsigned)cpu->fpcr);
	log_emerg("  FAR: "FMT_ADR,cpu->far);
	log_emerg("  ESR: EC 0x%02"FMT_H64" IL 0x%02"FMT_H64" ISS 0x%02"FMT_H64,ec,il,iss);
	log_emerg("  Current EL SCTLR: 0x%"FMT_H64,arm_read_sctlr().value);
	#if !defined(CONFIG_DISABLE_FLOAT) || !CONFIG_DISABLE_FLOAT
	#define V(_n) cpu->v##_n[1],cpu->v##_n[0]
	log_emerg("CPU Float Pointer Registers");
	log_emerg("  V0:  0x%016"FMT_H64"%016"FMT_H64" V1:  0x%016"FMT_H64"%016"FMT_H64,V(0),V(1));
	log_emerg("  V2:  0x%016"FMT_H64"%016"FMT_H64" V3:  0x%016"FMT_H64"%016"FMT_H64,V(2),V(3));
	log_emerg("  V4:  0x%016"FMT_H64"%016"FMT_H64" V5:  0x%016"FMT_H64"%016"FMT_H64,V(4),V(5));
	log_emerg("  V6:  0x%016"FMT_H64"%016"FMT_H64" V7:  0x%016"FMT_H64"%016"FMT_H64,V(6),V(7));
	log_emerg("  V8:  0x%016"FMT_H64"%016"FMT_H64" V9:  0x%016"FMT_H64"%016"FMT_H64,V(8),V(9));
	log_emerg("  V10: 0x%016"FMT_H64"%016"FMT_H64" V11: 0x%016"FMT_H64"%016"FMT_H64,V(10),V(11));
	log_emerg("  V12: 0x%016"FMT_H64"%016"FMT_H64" V13: 0x%016"FMT_H64"%016"FMT_H64,V(12),V(13));
	log_emerg("  V14: 0x%016"FMT_H64"%016"FMT_H64" V15: 0x%016"FMT_H64"%016"FMT_H64,V(14),V(15));
	log_emerg("  V16: 0x%016"FMT_H64"%016"FMT_H64" V17: 0x%016"FMT_H64"%016"FMT_H64,V(16),V(17));
	log_emerg("  V18: 0x%016"FMT_H64"%016"FMT_H64" V19: 0x%016"FMT_H64"%016"FMT_H64,V(18),V(19));
	log_emerg("  V20: 0x%016"FMT_H64"%016"FMT_H64" V21: 0x%016"FMT_H64"%016"FMT_H64,V(20),V(21));
	log_emerg("  V22: 0x%016"FMT_H64"%016"FMT_H64" V23: 0x%016"FMT_H64"%016"FMT_H64,V(22),V(23));
	log_emerg("  V24: 0x%016"FMT_H64"%016"FMT_H64" V25: 0x%016"FMT_H64"%016"FMT_H64,V(24),V(25));
	log_emerg("  V26: 0x%016"FMT_H64"%016"FMT_H64" V27: 0x%016"FMT_H64"%016"FMT_H64,V(26),V(27));
	log_emerg("  V28: 0x%016"FMT_H64"%016"FMT_H64" V29: 0x%016"FMT_H64"%016"FMT_H64,V(28),V(29));
	log_emerg("  V30: 0x%016"FMT_H64"%016"FMT_H64" V31: 0x%016"FMT_H64"%016"FMT_H64,V(30),V(31));
	#undef V
	#endif
}

static void print_disasm(cpu_context_aarch64*cpu,int before,int after){
	char buf[128];
	uint32_t val=0;
	uint64_t off=cpu->elr-(before*4),n=0;
	log_emerg("Fatal code (disassemble)");
	if((cpu->elr%4)!=0)log_emerg("   [Invalid opcode offset]");
	else for(int i=0;i<before+after+1;i++,n=0,val=0){
		memzero(buf,sizeof(buf));
		if(platform_valid_address(off,4,S_IROTH)){
			n=disasm(off,buf);
			memcpy(&val,(void*)off,4);
		}else strcpy(buf,"[BAD MEM PERM]");
		if(!buf[0])strcpy(buf,"[UNKNOWN OPCODE]");
		log_emerg(
			" %c 0x%"FMT_H64": <%08"FMT_H32">  %s",
			off==cpu->elr?'>':' ',off,val,buf
		);
		off=n==0?off+4:n;
	}
}

static void print_iss(cpu_context_aarch64*cpu){
	const char*abort=NULL;
	esr_iss_fsc fsc;
	switch(cpu->esr_data.EC){
		// a fault from EL0 has to print its reason too
		case ESR_EC_LOW_EL_INS_ABRT:
		case ESR_EC_CUR_EL_INS_ABRT:fsc=cpu->esr_data.ISS.ins_abrt.IFSC;break;
		case ESR_EC_LOW_EL_DATA_ABRT:
		case ESR_EC_CUR_EL_DATA_ABRT:fsc=cpu->esr_data.ISS.data_abrt.DFSC;break;
		default:return;
	}
	if((abort=arm_esr_iss_fsc_to_string(fsc,NULL)))
		log_emerg("Abort: %s",abort);
}

static void fatal_exception(exception_type type,cpu_context*ctx){
	char buff[1024];
	kern_symbol sym;
	const char*str;
	cpu_context_aarch64*cpu;
	static int crash=0;
	static uintn_t last_crash_cpu=0;
	uintn_t cur_crash=cpu_get_number();
	crash++;
	if(unlikely(crash>1)){
		if(last_crash_cpu==cur_crash&&crash<=2)
			log_emerg("exception: recursive exception detected");
		arch_set_boot_status(BOOT_STATUS_REC_EXCEPTION);
		cpu_freeze();
	}
	last_crash_cpu=cur_crash;
	arm64_capture_fatal_frame(ctx);
	/* Other CPUs still run until panic_stop. Keep their scheduler, allocator
	 * and device locks effective while this CPU records the fatal exception. */
	libc_implement_init_fallback();
	cpu_send();
	log_feature_disable(LOG_FEATURE_FAST_FLUSH);
	if(unlikely(!ctx||ctx->arch!=ARCH_ARM64))return;
	cpu=&ctx->arm64;
	log_emerg("--------------------------------");
	log_emerg("Catch unhandled exception in kernel");
	if(lookup_symbol_mem(cpu->elr,&sym))
		snprintf(buff,sizeof(buff),"%s+0x%"FMT_H32,sym.name,sym.req_off);
	else strcpy(buff,"unknown address");
	log_emerg("Address: 0x%"FMT_H64" %s",cpu->elr,buff);
	log_emerg(
		"Type: %s, %s, %s, %s Exception",
		exception_el_to_str(type,"(Unknown)"),
		exception_low_to_str(type,"Kernel"),
		exception_sp_to_str(type,"(Unknown)"),
		exception_type_to_str(type,"(Unknown)")
	);
	if((str=arm_esr_ec_to_string(cpu->esr_data.EC,NULL)))
		log_emerg("Syndrome: %s",str);
	print_iss(cpu);
	print_reg(cpu);
	arm64_exception_backtrace(LOG_EMERG,ctx);
	print_disasm(cpu,4,4);
	panic_advance(0,false,"Unhandled CPU Exception");
}

void arm64_capture_fatal_frame(const cpu_context*ctx){
	memzero(&last_crash,sizeof(last_crash));
	__memcpy_fallback(&last_crash,ctx,CPU_CONTEXT_FRAME_SIZE);
}

bool arm64_handle_break(exception_type type,cpu_context*ctx){
	cpu_context_aarch64*cpu=&ctx->arm64;
	esr_data esr=cpu->esr_data;
	if((type&EXC_TYPE_MASK)!=EXC_TYPE_SYNC)return false;
	switch(esr.EC){
		case ESR_EC_BRK_AARCH32:
		case ESR_EC_BRK_AARCH64:
			if((type&EXC_EL_MASK)==EXC_EL_LOW){
				task*owner=task_current();
				if(owner&&exec_task_fault(owner,ctx))return true;
				signal_raise(SIGTRAP,TRAP_BRKPT,cpu->elr);
				return true;
			}
			return false;
		default:return false;
	}
}

static bool arm64_handle_wfx(exception_type type,cpu_context*ctx){
	cpu_context_aarch64*cpu=&ctx->arm64;
	if((type&EXC_TYPE_MASK)!=EXC_TYPE_SYNC||
		(type&EXC_EL_MASK)!=EXC_EL_LOW||cpu->esr_data.EC!=ESR_EC_TRAP_WFX)
		return false;
	/* Linux emulates trapped WFI by skipping it; WFE falls through to SIGILL. */
	if(cpu->esr_data.ISS.wfx.TI==ESR_ISS_WFI_TI){
		cpu->elr+=4;
		return true;
	}
	return false;
}


/* -1 means no VMA, 0 means a VMA denied the access, and 1 means allowed. */
static int arm64_user_vma_access(mm_struct*mm,uintn_t address,
	bool write,bool exec){
	vm_area*area;
	bool allowed;
	if(!mm)return -1;
	spinlock_lock(&mm->lock);
	area=mm_find_area_locked(mm,address);
	if(!area){
		spinlock_unlock(&mm->lock);
		return -1;
	}
	if(exec)allowed=has_bit(area->prot,VM_EXEC);
	else if(write)allowed=has_bit(area->prot,VM_WRITE);
	else allowed=has_bit(area->prot,VM_READ)||has_bit(area->prot,VM_WRITE)||
		(mm_arch_exec_implies_read()&&has_bit(area->prot,VM_EXEC));
	spinlock_unlock(&mm->lock);
	return allowed?1:0;
}

static void arm64_user_fault_signal_info(const cpu_context_aarch64*cpu,
	mm_struct*mm,int*sig,int*code,uint64_t*address){
	*sig=SIGSEGV;
	*code=SEGV_MAPERR;
	*address=0;
	switch(cpu->esr_data.EC){
		case ESR_EC_LOW_EL_DATA_ABRT:{
			bool write=cpu->esr_data.ISS.data_abrt.WnR;
			if(!cpu->esr_data.ISS.data_abrt.FnV){
				*address=cpu->far;
				int access=arm64_user_vma_access(mm,cpu->far,write,false);
				if(access<0)*code=SEGV_MAPERR;
				else if(access==0)*code=SEGV_ACCERR;
				else{
					*sig=SIGBUS;
					*code=BUS_ADRERR;
				}
			}else *code=SEGV_MAPERR;
			break;
		}
		case ESR_EC_LOW_EL_INS_ABRT:
			if(!cpu->esr_data.ISS.ins_abrt.FnV){
				*address=cpu->far;
				int access=arm64_user_vma_access(mm,cpu->far,false,true);
				if(access<0)*code=SEGV_MAPERR;
				else if(access==0)*code=SEGV_ACCERR;
				else{
					*sig=SIGBUS;
					*code=BUS_ADRERR;
				}
			}else *code=SEGV_MAPERR;
			break;
		case ESR_EC_SP_ALIGN:
			*sig=SIGBUS;
			*code=BUS_ADRALN;
			*address=cpu->sp;
			break;
		case ESR_EC_PC_ALIGN:
			*sig=SIGBUS;
			*code=BUS_ADRALN;
			*address=cpu->far;
			break;
		case ESR_EC_UNKNOWN:
		case ESR_EC_ILL_EXEC_STATE:
		case ESR_EC_TRAP_WFX:
			*sig=SIGILL;
			*code=ILL_ILLOPC;
			*address=cpu->elr;
			break;
		case ESR_EC_TRAP_FPE_AARCH64:
		case ESR_EC_TRAP_FPE_AARCH32:
			*sig=SIGFPE;
			*code=FPE_FLTUNK;
			*address=cpu->elr;
			if(cpu->esr_data.ISS.trap_fpe.TFV){
				if(cpu->esr_data.ISS.trap_fpe.IOF)*code=FPE_FLTINV;
				else if(cpu->esr_data.ISS.trap_fpe.DZF)*code=FPE_FLTDIV;
				else if(cpu->esr_data.ISS.trap_fpe.OFF)*code=FPE_FLTOVF;
				else if(cpu->esr_data.ISS.trap_fpe.UFF)*code=FPE_FLTUND;
				else if(cpu->esr_data.ISS.trap_fpe.TXF)*code=FPE_FLTRES;
			}
			break;
		default:
			*sig=SIGILL;
			*code=ILL_ILLOPC;
			*address=cpu->elr;
			break;
	}
}

#if defined(CONFIG_FULL_SELFTEST) && CONFIG_FULL_SELFTEST
void arm64_user_fault_signal_test(const cpu_context_aarch64*cpu,
	int*sig,int*code,uint64_t*address){
	arm64_user_fault_signal_info(cpu,NULL,sig,code,address);
}
#endif

/*
 * A fault that came from EL0 and nobody could resolve is the process's
 * problem, not the kernel's. Turn it into the signal it corresponds to; if
 * nothing catches that, the default action ends the process while the kernel
 * carries on with everything else.
 */
static void user_fault_mapping(mm_struct*mm,uintn_t address,const char*kind){
	uint8_t level=0;
	mair_data mair=arm_read_mair_el1();
	uintn_t start=0,end=0;
	uint32_t prot=0,flags=0;
	uint64_t offset=0,descriptor;
	unsigned index,attr;
	char name[64];
	spinlock_lock(&mm->lock);
	vm_area*area=mm_find_area_locked(mm,address);
	table_desc*entry=mmu_lookup_map_in(mm->root,address,&level);
	descriptor=entry?entry->value:0;
	index=entry&&entry->valid?entry->block.mair_index:0;
	attr=entry&&entry->valid?mair.entry[index].value:0;
	if(area){
		start=area->start,end=area->end,prot=area->prot,flags=area->flags;
		offset=(uint64_t)area->offset+address-area->start;
		strlcpy(name,area->backing?area->backing->name:"(anonymous)",sizeof(name));
	}
	spinlock_unlock(&mm->lock);
	log_debug("user fault %s va=0x%"FMT_HN" pte=0x%"FMT_H64" level=%u index=%u attr=0x%x",
		kind,address,descriptor,level,index,attr);
	if(start)log_debug("user fault %s VMA=0x%"FMT_HN"-0x%"FMT_HN" prot=0x%x flags=0x%x file=%s offset=0x%"FMT_H64,
		kind,start,end,prot,flags,name,offset);
}

static bool proc_user_fault(exception_type type,cpu_context*ctx){
	char buff[256];
	const char*str;
	task*t;
	int sig,code;
	uint64_t address;
	cpu_context_aarch64*cpu=&ctx->arm64;
	if((type&EXC_EL_MASK)!=EXC_EL_LOW)return false;
	if(!(t=task_current())||!t->mm)return false;
	if(exec_task_fault(t,ctx))return true;
	arm64_user_fault_signal_info(cpu,t->mm,&sig,&code,&address);
	address_stringify(cpu->elr,buff,sizeof(buff));
	log_error(
		"task %"FMT_32" (%s) faulted at 0x%"FMT_H64" accessing 0x%"FMT_H64,
		t->pid,t->name?:"(unnamed)",cpu->elr,cpu->far
	);
	uint32_t instruction=0;
	int read=mm_copy_from_user(t->mm,&instruction,cpu->elr,sizeof(instruction));
	log_debug("user fault ESR=0x%"FMT_H64" SP=0x%"FMT_H64" LR=0x%"FMT_H64" instruction=0x%x read=%d",
		cpu->esr,cpu->sp,cpu->lr,instruction,read);
	user_fault_mapping(t->mm,cpu->elr,"PC");
	user_fault_mapping(t->mm,cpu->far,"FAR");
	if((str=arm_esr_ec_to_string(cpu->esr_data.EC,NULL)))
		log_error("  %s",str);
	print_iss(cpu);
	/*
	 * Post it rather than killing outright. exception_exit_to_user() runs
	 * immediately after this and delivers it, so a process that installed
	 * a handler gets to run it and a process that did not still dies.
	 */
	signal_raise(sig,code,address);
	return true;
}

#if defined(CONFIG_FULL_SELFTEST) && CONFIG_FULL_SELFTEST
bool arm64_user_fault_dispatch_test(exception_type type,cpu_context*ctx){
	return proc_user_fault(type,ctx);
}

bool arm64_user_wfx_test(exception_type type,cpu_context*ctx){
	return arm64_handle_wfx(type,ctx);
}
#endif

extern const char arm64_probe_read64_insn[],arm64_probe_write64_insn[],arm64_probe_recover[];
uint64_t arm64_probe_last_esr,arm64_probe_last_far;

/* A data abort on one of the probe instructions resumes at the probe's
 * recovery return instead of being fatal. */
static bool arm64_probe_fixup(exception_type type,cpu_context*ctx){
	cpu_context_aarch64*cpu=&ctx->arm64;
	if((type&EXC_EL_MASK)==EXC_EL_LOW)return false;
	if(((cpu->esr>>26)&0x3F)!=ESR_EC_CUR_EL_DATA_ABRT)return false;
	if(cpu->elr!=(uint64_t)(uintptr_t)arm64_probe_read64_insn&&
		cpu->elr!=(uint64_t)(uintptr_t)arm64_probe_write64_insn)return false;
	arm64_probe_last_esr=cpu->esr;
	arm64_probe_last_far=cpu->far;
	cpu->elr=(uint64_t)(uintptr_t)arm64_probe_recover;
	return true;
}

/*
 * Everything below the switch reads ESR and FAR, and the hardware only
 * updates those on a *synchronous* exception. The vector reads them
 * unconditionally, so on an interrupt they still hold whatever the last
 * synchronous exception left there. Without this gate the first timer
 * interrupt after any svc would be read as a repeat of that syscall and
 * execute it a second time.
 */
static syscall_result trap_dispatch(exception_type type,cpu_context*ctx){
	switch(type&EXC_TYPE_MASK){
		case EXC_TYPE_IRQ:
		case EXC_TYPE_FIQ:
			irq_handle(ctx);
			return SYSCALL_NOT_HANDLED;
		case EXC_TYPE_SYNC:break;
		// an SError carries no syndrome we can act on
		default:
			fatal_exception(type,ctx);
			return SYSCALL_NOT_HANDLED;
	}
	if((type&EXC_EL_MASK)==EXC_EL_LOW&&arch_task_sve_trap(task_current(),ctx))return SYSCALL_HANDLED;
	if(arm64_handle_break(type,ctx))return SYSCALL_HANDLED;
	if(arm64_handle_wfx(type,ctx))return SYSCALL_HANDLED;
	// an svc from EL0 is a system call
	syscall_result result=syscall_handle(ctx);
	if(result!=SYSCALL_NOT_HANDLED)return result;
	/*
	 * Give the memory manager a chance before declaring the fault fatal.
	 * A translation fault in the vmalloc window, or in a region of the
	 * current process, is resolved by mapping a page and retrying the
	 * faulting instruction.
	 */
	if(arm64_probe_fixup(type,ctx))return SYSCALL_HANDLED;
	if(mm_handle_fault(ctx))return SYSCALL_HANDLED;
	// anything left that came from user mode kills the task, not the kernel
	if(proc_user_fault(type,ctx))return SYSCALL_HANDLED;
	fatal_exception(type,ctx);
	return SYSCALL_NOT_HANDLED;
}

/*
 * The work that has to happen on the way back to EL0, whatever brought us
 * into the kernel. The exception epilogue reloads every register from this
 * context immediately before the eret, so a reschedule here resumes the task
 * exactly where it left off.
 *
 * This is the only place schedule() may be called from the interrupt path:
 * an interrupt handler sets need_resched and returns, and by the time we get
 * here the handler has finished and no lock is held.
 */
static void exception_exit_to_user(cpu_context*ctx,bool resume,bool fast){
	task*t;
	bool resume_pending,checkpoint_pending,resume_retry_pending=false;

	/* Keep the final scheduler and signal checks masked around the eret frame. */
	arch_local_irq_disable();
	#if defined(CONFIG_FULL_SELFTEST) && CONFIG_FULL_SELFTEST
	if(fast)seccomp_fast_return_test_hook();
	#endif
	t=task_current();
	resume_pending=resume&&!fast;
	if(resume&&fast&&t&&(t->need_resched||signal_pending(t)))resume_pending=true;
	checkpoint_pending=!resume;
	for(;;){
		t=task_current();
		if(t&&t->need_resched){
			task*before=t;
			uint64_t switches=before?before->switches:0;
			arch_local_irq_enable();
			t=task_current();
			if(t&&t->need_resched){
				t->need_resched=false;
				schedule();
			}
			arch_local_irq_disable();
			t=task_current();
			/* Do not replay a callback staged before a no-op schedule. */
			if(t!=before||(t&&t->switches!=switches)){
				resume_pending=resume;
				checkpoint_pending=!resume;
			}
			continue;
		}
		if(resume_pending){
			task*before=t;
			uint64_t switches=before?before->switches:0;
			arch_local_irq_enable();
			if(resume_retry_pending)exec_task_resume_retry(task_current(),ctx);
			else exec_task_resume(task_current(),ctx);
			arch_local_irq_disable();
			resume_pending=false;
			resume_retry_pending=true;
			t=task_current();
			if(t!=before||(t&&t->switches!=switches)){
				resume_pending=resume;
				checkpoint_pending=!resume;
				continue;
			}
		}else if(checkpoint_pending){
			task*before=t;
			uint64_t switches=before?before->switches:0;
			arch_local_irq_enable();
			sched_handoff_checkpoint();
			arch_local_irq_disable();
			checkpoint_pending=false;
			t=task_current();
			if(t!=before||(t&&t->switches!=switches)){
				resume_pending=resume;
				checkpoint_pending=!resume;
				resume_retry_pending=false;
				continue;
			}
		}
		t=task_current();
		if(t&&t->need_resched){
			continue;
		}
		if(t&&signal_pending(t)){
			task*before=t;
			uint64_t switches=before->switches;
			bool delivered;
			arch_local_irq_enable();
			delivered=signal_deliver(ctx);
			arch_local_irq_disable();
			t=task_current();
			if(t!=before||(t&&t->switches!=switches)){
				resume_pending=resume;
				checkpoint_pending=!resume;
				continue;
			}
			if(!delivered&&signal_pending(t))break;
			continue;
		}
		break;
	}
	signal_restore_deferred_mask(task_current());
	arm64_spectre_exit(&ctx->arm64.spsr);
}

bool arm64_trap_timing;
static uint64_t trap_timing[4];

/* Takes the user-mode trap totals: count, dispatch, return path, gap ticks. */
void arm64_trap_timing_take(uint64_t out[4]){
	for(unsigned i=0;i<4;i++)out[i]=__atomic_exchange_n(&trap_timing[i],0,__ATOMIC_RELAXED);
}

static void trap_timing_account(uint64_t start,uint64_t dispatched){
	static uint64_t last_exit;
	uint64_t end=arm_read_cntvct();
	__atomic_add_fetch(&trap_timing[0],1,__ATOMIC_RELAXED);
	__atomic_add_fetch(&trap_timing[1],dispatched-start,__ATOMIC_RELAXED);
	__atomic_add_fetch(&trap_timing[2],end-dispatched,__ATOMIC_RELAXED);
	/* Time spent outside trap_handler since the previous user trap returned:
	 * the vector, the hardware exception and the user code in between. */
	if(last_exit&&start>last_exit)__atomic_add_fetch(&trap_timing[3],start-last_exit,__ATOMIC_RELAXED);
	last_exit=end;
}

void trap_handler(exception_type type,cpu_context*ctx){
	bool user_sync=(type&EXC_EL_MASK)==EXC_EL_LOW&&
		(type&EXC_TYPE_MASK)==EXC_TYPE_SYNC;
	if((type&EXC_EL_MASK)==EXC_EL_LOW&&ctx&&ctx->arch==ARCH_ARM64)
		arm64_spectre_entry(&ctx->arm64.spsr);
	if((type&EXC_EL_MASK)==EXC_EL_LOW)arch_task_user_vector_exit(task_current());
	/* Only tasks bound to a foreign executable format: blocking syscalls of
	 * ordinary processes would swamp the per-trap average. */
	task*timed_task=arm64_trap_timing&&(type&EXC_EL_MASK)==EXC_EL_LOW?task_current():NULL;
	bool timed=timed_task&&timed_task->exec_binding&&(type&EXC_TYPE_MASK)==EXC_TYPE_SYNC;
	uint64_t start=timed?arm_read_cntvct():0;
	if((type&EXC_EL_MASK)==EXC_EL_LOW){
		task*current=task_current();
		if(current&&current->scope==TASK_USER){
			current->user_tls=arm_read_tpidr();
			current->user_frame=ctx;
		}
	}
	if(unlikely(!ctx||ctx->arch!=ARCH_ARM64))return;
	/*
	 * ARM exception entry masks IRQs before it reaches the vector.  A
	 * synchronous trap from EL0 is ordinary task context, so leave that
	 * short entry critical section before dispatching a syscall or fault.
	 * IRQ exceptions themselves stay masked until irq_handle() completes.
	 */
	if(user_sync){
		arch_local_irq_enable();
	}
	syscall_result result=trap_dispatch(type,ctx);
	uint64_t dispatched=timed?arm_read_cntvct():0;
	// everything below only applies on the way back out to user mode
	if((type&EXC_EL_MASK)==EXC_EL_LOW){
		exception_exit_to_user(
			ctx,result!=SYSCALL_REJECTED,result==SYSCALL_FAST
		);
	}
	if(timed)trap_timing_account(start,dispatched);
	if((type&EXC_EL_MASK)==EXC_EL_LOW)arch_task_user_vector_return();
}
