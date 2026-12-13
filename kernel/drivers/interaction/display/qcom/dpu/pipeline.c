/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Qualcomm DPU plane, CRTC and interrupt operations. */

#include "../format.h"
#include <platform.h>
#include "internal.h"
#include "fetch.h"
#include <kernel/task/task.h>

static uint32_t dpu_sspp_active_bit(unsigned id){
	switch(id){
		case DPU_SSPP_VIG0:return BIT(16);
		case DPU_SSPP_VIG1:return BIT(17);
		case DPU_SSPP_VIG2:return BIT(18);
		case DPU_SSPP_VIG3:return BIT(19);
		case DPU_SSPP_DMA0:return BIT(0);
		case DPU_SSPP_DMA1:return BIT(1);
		case DPU_SSPP_DMA2:return BIT(2);
		case DPU_SSPP_DMA3:return BIT(3);
		default:return 0;
	}
}

static uint32_t dpu_lm_flush_bit(unsigned lm_id){
	static const uint8_t bits[]={6,7,8,9,10,20,21,27};
	return lm_id<ARRAY_SIZE(bits)?BIT(bits[lm_id]):0;
}

unsigned dpu_vsync_bit(unsigned intf){
	static const uint8_t bits[]={25,27,29,31,21,23,17,19,13};
	return intf<ARRAY_SIZE(bits)?bits[intf]:UINT32_MAX;
}

uint32_t dpu_ctl_top_config(unsigned intf_id,bool video){
	/* CTL_TOP uses the hardware INTF_0=1 numbering; pipes use zero-based ids. */
	uint32_t value=(intf_id+1U)<<4;
	if(!video)value|=BIT(17);
	return value;
}

/*
 * From DPU 5 on, Linux drives a CRTC through one CTL: a bonded second
 * interface is staged, flushed and started by its owner's CTL, as the second
 * mixer of a single-interface split always is.
 */
unsigned int dpu_pipe_ctl_index(const qcom_dpu_pipe *pipe)
{
	const qcom_dpu *dpu = pipe->dpu;

	if (pipe->split_owner && (pipe->single_intf_split || dpu->variant->core_major >= 5))
		return (unsigned int)(pipe->split_owner - dpu->pipes);
	return (unsigned int)(pipe - dpu->pipes);
}

bool qcom_dpu_firmware_pending(display_crtc *crtc)
{
	qcom_dpu_pipe *pipe = crtc ? crtc->private : NULL;
	uint32_t interfaces;

	if (!pipe || crtc->ops != &dpu_crtc_ops || !pipe->bound || pipe->split_owner ||
	    pipe->firmware_completed)
		return false;
	interfaces = BIT(pipe->intf_id);
	if (pipe->split_peer)
		interfaces |= BIT(pipe->split_peer->intf_id);
	return (qcom_mdss_firmware_scanout(pipe->dpu->mdss) & interfaces) == interfaces;
}

bool dpu_firmware_value_valid(qcom_dpu_pipe *pipe, const char *field,
			      uint32_t offset, uint32_t mask, uint32_t expected)
{
	uint32_t actual = dpu_read(pipe->dpu, offset) & mask;

	if (actual == expected)
		return true;
	if (!pipe->firmware_reject_logged && pipe->dpu->dev) {
		dev_dbg(pipe->dpu->dev, "firmware INTF_%u %s at %#x: actual %#x expected %#x mask %#x",
			 pipe->intf_id, field, offset, actual, expected, mask);
		pipe->firmware_reject_logged = true;
	}
	return false;
}

bool dpu_firmware_route_valid(qcom_dpu_pipe *pipe)
{
	qcom_dpu *dpu = pipe->dpu;
	const qcom_dpu_variant *variant = dpu->variant;
	qcom_dpu_pipe *part = pipe;
	bool dsc_merge = pipe->single_intf_split && pipe->dsc_configured;

	if ((!pipe->split_peer || dsc_merge) &&
	    !dpu_firmware_value_valid(pipe, "split enable", DPU_TOP_SPLIT_ENABLE, 1, 0))
		return false;
	if (dsc_merge &&
	    (!dpu_firmware_value_valid(pipe, "PPB0 split", DPU_TOP_PPB0_CONFIG, DPU_TOP_PPB_SPLIT_ENABLE, 0) ||
	     !dpu_firmware_value_valid(pipe, "PPB1 split", DPU_TOP_PPB1_CONFIG, DPU_TOP_PPB_SPLIT_ENABLE, 0)))
		return false;
	if (dsc_merge && pipe->split_peer && !dpu_dsc_firmware_valid(pipe->split_peer))
		return false;
	for (unsigned int i = 0; part; i++) {
		unsigned int ctl = dpu_pipe_ctl_index(part);
		if (!dpu_firmware_value_valid(part, "CTL mode", variant->ctl[ctl] + CTL_TOP,
			BIT(17), part->video_mode ? 0 : BIT(17)) || !dpu_dsc_firmware_valid(part))
			return false;
		for (unsigned int j = 0; j < variant->pipe_count; j++) {
			uint32_t base = variant->ctl[j];
			uint32_t offset = base + (variant->core_major >= 5 ? CTL_INTF_ACTIVE : CTL_TOP);
			uint32_t mask = variant->core_major >= 5 ? BIT(part->intf_id) : 0xfU << 4;
			uint32_t selected = variant->core_major >= 5 ? BIT(part->intf_id) : (part->intf_id + 1U) << 4;
			uint32_t actual = dpu_read(dpu, offset) & mask;

			if ((j == ctl || actual == selected) &&
			    !dpu_firmware_value_valid(part, "CTL interface", offset, mask, j == ctl ? selected : 0))
				return false;
		}
		part = !i && !pipe->single_intf_split ? pipe->split_peer : NULL;
	}
	return true;
}

int qcom_dpu_reset_firmware(qcom_dpu *dpu)
{
	const qcom_dpu_variant *variant;

	if (!dpu || !dpu->variant)
		return ENODEV;
	variant = dpu->variant;
	for (unsigned int i = 0; i < variant->pipe_count; i++)
		if (dpu->pipes[i].mode_on || dpu->pipes[i].frame_pending)
			return EBUSY;
	for (unsigned int i = 0; i < variant->intf_count; i++) {
		uint32_t base = variant->intf[i];

		if (!base)
			continue;
		dpu_block_write(dpu, base, INTF_TIMING_ENGINE_EN, 0);
		if (variant->te_location == DPU_TE_INTF) {
			dpu_block_write(dpu, base, INTF_TE_ENABLE, 0);
			dpu_block_write(dpu, base, INTF_TE_AUTOREFRESH, 0);
			dpu_block_write(dpu, base, INTF_WD_TIMER_CTL2, 0);
		}
	}
	for (unsigned int i = 0; i < variant->pipe_count; i++) {
		uint32_t base = variant->pingpong[i];

		if (base && variant->te_location == DPU_TE_PINGPONG) {
			dpu_block_write(dpu, base, PP_AUTOREFRESH_CONFIG, 0);
			dpu_block_write(dpu, base, PP_TEAR_CHECK_EN, 0);
		}
	}
	for (unsigned int i = 0; i < variant->pipe_count; i++) {
		uint32_t base = variant->ctl[i];
		uint64_t deadline = timer_read_milliseconds() + 2;

		dpu_block_write(dpu, base, CTL_SW_RESET, 1);
		do {
			usleep(50);
			if (!(dpu_read(dpu, base + CTL_SW_RESET) & 1U))
				break;
			task_yield_if_safe();
		} while (timer_read_milliseconds() < deadline);
		if (dpu_read(dpu, base + CTL_SW_RESET) & 1U)
			return ETIMEDOUT;
		dpu_block_write(dpu, base, CTL_TOP, 0);
		if (variant->core_major >= 5) {
			dpu_block_write(dpu, base, CTL_INTF_ACTIVE, 0);
			dpu_block_write(dpu, base, CTL_INTF_MASTER, 0);
		}
	}
	dpu_write(dpu, DPU_TOP_SPLIT_ENABLE, 0);
	dpu_write(dpu, DPU_TOP_PPB0_CONFIG, 0);
	dpu_write(dpu, DPU_TOP_PPB1_CONFIG, 0);
	return 0;
}

int qcom_dpu_preserve_firmware_video(display_crtc *crtc)
{
	qcom_dpu_pipe *pipe = crtc ? crtc->private : NULL;

	if (!pipe || crtc->ops != &dpu_crtc_ops || !pipe->bound || pipe->split_owner || !pipe->video_mode)
		return EINVAL;
	pipe->firmware_adopted = pipe->firmware_video_compat = true;
	pipe->firmware_completed = false;
	return 0;
}

int qcom_dpu_prepare_firmware(display_crtc *crtc, const display_timing *mode, bool adopt)
{
	qcom_dpu_pipe *pipe = crtc ? crtc->private : NULL;
	qcom_dpu *dpu;
	int r;

	if (!pipe || crtc->ops != &dpu_crtc_ops || !pipe->bound || pipe->split_owner)
		return EINVAL;
	dpu = pipe->dpu;
	if (pipe->mode_on || pipe->frame_pending)
		return EBUSY;
	if (adopt) {
		pipe->firmware_reject_logged = false;
		if (pipe->split_peer)
			pipe->split_peer->firmware_reject_logged = false;
		if (!qcom_dpu_firmware_pending(crtc)) {
			uint32_t expected = BIT(pipe->intf_id) |
				(pipe->split_peer ? BIT(pipe->split_peer->intf_id) : 0);

			if (dpu->dev)
				dev_dbg(dpu->dev, "firmware interface ownership: actual %#x expected %#x completed %u",
					 qcom_mdss_firmware_scanout(dpu->mdss), expected, pipe->firmware_completed);
			return ENXIO;
		}
		if (!dpu_firmware_route_valid(pipe))
			return ENXIO;
		r = dpu_crtc_ops.mode_valid(crtc, mode);
		if (!r)
			r = dpu_perf_check_firmware(pipe, mode);
		if (r)
			return r;
		pipe->firmware_adopted = true;
		pipe->firmware_video_compat = false;
		pipe->firmware_completed = false;
		return 0;
	}
	if (!qcom_mdss_firmware_owned(dpu->mdss)) {
		pipe->firmware_adopted = false;
		pipe->firmware_video_compat = false;
		pipe->firmware_completed = false;
		return 0;
	}
	for (unsigned int i = 0; i < dpu->variant->pipe_count; i++)
		if (dpu->pipes[i].mode_on || dpu->pipes[i].frame_pending ||
		    (&dpu->pipes[i] != pipe && dpu->pipes[i].firmware_adopted))
			return EBUSY;
	r = dpu->mdss ? qcom_mdss_reset_firmware(dpu->mdss) : 0;
	if (!r)
		for (unsigned int i = 0; i < dpu->variant->pipe_count; i++) {
			dpu->pipes[i].firmware_adopted = false;
			dpu->pipes[i].firmware_video_compat = false;
			dpu->pipes[i].firmware_completed = false;
			dpu->pipes[i].firmware_fallback = &dpu->pipes[i] == pipe;
		}
	return r;
}

int dpu_command_tearcheck_values(const display_timing*mode,uint64_t vsync_rate,qcom_dpu_tearcheck*values){
	uint64_t pixels;
	uint64_t refresh;
	uint64_t divisor;
	uint64_t count;
	if(unlikely(!mode||!values||!vsync_rate||!mode->clock_khz||!mode->htotal||!mode->vtotal))return EINVAL;
	pixels=(uint64_t)mode->htotal*mode->vtotal;
	refresh=((uint64_t)mode->clock_khz*1000U+pixels/2U)/pixels;
	if(!refresh||mode->vtotal>UINT64_MAX/refresh)return ERANGE;
	divisor=(uint64_t)mode->vtotal*refresh;
	count=vsync_rate/divisor;
	if(!count||count>=PP_VSYNC_COUNTER_EN||mode->vdisplay>=UINT16_MAX)return ERANGE;
	*values=(qcom_dpu_tearcheck){
		.sync_config=PP_VSYNC_COUNTER_EN|PP_VSYNC_EXTERNAL_TE|(uint32_t)count,
		.sync_height=0xfff0U,
		.write_count=mode->vdisplay+5U,
		.vsync_init=mode->vdisplay,
		.sync_threshold=(4U<<16)|4U,
		.start_position=mode->vdisplay,
		.read_pointer_irq=mode->vdisplay+1U,
	};
	return 0;
}

static bool dpu_frame_latched(qcom_dpu_pipe *pipe)
{
	qcom_dpu *dpu = pipe->dpu;
	qcom_dpu_pipe *part = pipe;

	for (unsigned int i = 0; part; i++) {
		unsigned int ctl = dpu_pipe_ctl_index(part);

		if (dpu_read(dpu, dpu->variant->ctl[ctl] + CTL_FLUSH))
			return false;
		if (!part->video_mode && (dpu_read(dpu, dpu->variant->ctl[ctl] + CTL_START) & 1))
			return false;
		if (part->frame_events - pipe->frame_start[i] < pipe->frame_required)
			return false;
		part = !i && !pipe->single_intf_split ? pipe->split_peer : NULL;
	}
	return true;
}

static bool dpu_retire_frame_locked(qcom_dpu_pipe *pipe, bool *done)
{
	unsigned int old_slot, new_slot;
	int defer_error;
	bool direct_slot = false;

	*done = false;
	if (!pipe->frame_pending)
		return true;
	if (!dpu_frame_latched(pipe))
		return false;
	old_slot = pipe->active_slot;
	new_slot = pipe->stop_pending ? 0 : pipe->pending_slot;
	if (old_slot)
		for (unsigned int i = 0; i < DPU_MAX_SOURCES; i++)
			direct_slot |= pipe->scanout[old_slot - 1].buffers[i].direct;
	if (!pipe->stop_pending && !pipe->handoff_bound && direct_slot &&
	    old_slot && old_slot != new_slot) {
		defer_error = dpu_scanout_defer_slot(pipe, old_slot);
		if (defer_error)
			return false;
	}
	if (!pipe->stop_pending) {
		pipe->active_slot = pipe->pending_slot;
		pipe->active_dma = UINT64_MAX;
		if (pipe->active_slot)
			for (unsigned int i = 0; i < DPU_MAX_SOURCES; i++) {
				struct qcom_dpu_buffer *buffer =
					&pipe->scanout[pipe->active_slot - 1].buffers[i];

				if (buffer->cpu) {
					pipe->active_dma = buffer->dma;
					break;
				}
			}
		pipe->active_size = pipe->pending_size;
	}
	pipe->pending_slot = 0;
	pipe->pending_size = 0;
	pipe->source_retired = 0;
	pipe->source_flush = dpu_sources_flush(pipe, pipe->source_mask);
	pipe->frame_pending = false;
	*done = !pipe->stop_pending;
	if (*done)
		__atomic_store_n(&pipe->frame_done_undelivered, true, __ATOMIC_RELEASE);
	return true;
}

/*
 * Whoever retires a frame under irq_lock must tell the display core, but the
 * telling happens after the lock is dropped. A waiter that sees the frame
 * retired meanwhile would return before the completion counted, and a present
 * checking for it would fail with ENODATA. Whoever finds it outstanding
 * delivers it, once, and the others wait for that to finish.
 */
static void dpu_deliver_frame_done(qcom_dpu_pipe *pipe)
{
	uintn_t flags = spinlock_lock_irqsave(&pipe->frame_lock);

	if (__atomic_exchange_n(&pipe->frame_done_undelivered, false, __ATOMIC_ACQ_REL))
		display_crtc_handle_frame_done(&pipe->crtc);
	spinlock_unlock_irqrestore(&pipe->frame_lock, flags);
}

static bool dpu_native_source_valid(qcom_dpu_pipe *pipe)
{
	qcom_dpu *dpu = pipe->dpu;
	const qcom_dpu_variant *variant = dpu->variant;
	const struct qcom_dpu_scanout *frame = &pipe->scanout[pipe->active_slot - 1];
	qcom_dpu_pipe *parts[] = { pipe, pipe->split_peer };

	if (pipe->multi) {
		for (unsigned int i = 0; i < pipe->planes.count; i++) {
			const dpu_plane_part *part = &pipe->planes.parts[i];
			uint32_t base = variant->mixers->sources[part->source].base;

			if (dpu_read(dpu, base + SSPP_SRC0_ADDR) != frame->buffers[part->layer].dma)
				return false;
		}
	} else {
		for (unsigned int i = 0; i < ARRAY_SIZE(parts); i++) {
			if (!parts[i] || !parts[i]->dma_routed)
				continue;
			uint32_t base = variant->sspp[parts[i] - dpu->pipes];

			if (dpu_read(dpu, base + SSPP_SRC0_ADDR) != pipe->active_dma)
				return false;
		}
	}
	return true;
}

int dpu_queue_firmware_fallback_retire(qcom_dpu_pipe *pipe)
{
	int r;

	if (!pipe || !pipe->dpu)
		return EINVAL;
	if (!pipe->firmware_fallback)
		return 0;
	r = dpu_perf_complete_firmware(pipe->dpu);
	if (!r)
		pipe->firmware_fallback = false;
	return r;
}

int qcom_dpu_queue_firmware_fallback_retire(qcom_dpu *dpu)
{
	int r;

	if (!dpu || !dpu->variant)
		return EINVAL;
	for (unsigned int i = 0; i < dpu->variant->pipe_count; i++) {
		r = dpu_queue_firmware_fallback_retire(&dpu->pipes[i]);
		if (r)
			return r;
	}
	return 0;
}

int dpu_complete_firmware(qcom_dpu_pipe *pipe)
{
	qcom_dpu *dpu = pipe->dpu;
	uint32_t completed = 0;
	int r;

	if (pipe->firmware_fallback) {
		if (pipe->frame_pending || !pipe->active_slot || !dpu_native_source_valid(pipe))
			return 0;
		return dpu_queue_firmware_fallback_retire(pipe);
	}

	if (!pipe->firmware_adopted && pipe->firmware_completed)
		return 0;
	if ((!pipe->firmware_adopted && (!pipe->firmware_completed ||
	     !qcom_mdss_firmware_owned(dpu->mdss))) || pipe->frame_pending || !pipe->active_slot)
		return 0;
	if (!dpu_native_source_valid(pipe) ||
	    (!pipe->firmware_video_compat && !dpu_firmware_route_valid(pipe)))
		return EIO;
	if (!pipe->firmware_completed) {
		unsigned int index = (unsigned int)(pipe - dpu->pipes);

		dev_dbg(dpu->dev, "native INTF_%u frame complete: CTL %#x PP %#x DMA %#llx",
			 pipe->intf_id, dpu->variant->ctl[dpu_pipe_ctl_index(pipe)],
			 dpu->variant->pingpong[index], (unsigned long long)pipe->active_dma);
		pipe->frame_logged = true;
		pipe->firmware_completed = true;
	}
	for (unsigned int i = 0; i < dpu->variant->pipe_count; i++) {
		qcom_dpu_pipe *part = &dpu->pipes[i];

		if (!part->firmware_completed)
			continue;
		completed |= BIT(part->intf_id);
		if (part->split_peer)
			completed |= BIT(part->split_peer->intf_id);
	}
	r = qcom_mdss_firmware_scanout(dpu->mdss) & ~completed ? 0 : dpu_perf_complete_firmware(dpu);
	if (!r)
		pipe->firmware_adopted = false;
	return r;
}

static int dpu_fallback_error(qcom_dpu_pipe *pipe, int error)
{
	int r;

	if (!error || error == EAGAIN || !pipe || !pipe->firmware_fallback)
		return error;
	r = dpu_queue_firmware_fallback_retire(pipe);
	return r ? r : error;
}

static int dpu_finish_frame(qcom_dpu_pipe *pipe)
{
	qcom_dpu *dpu = pipe->dpu;
	uint64_t deadline = timer_read_milliseconds() + DPU_COMMIT_TIMEOUT_MS;

	for (;;) {
		bool done;
		uintn_t flags = spinlock_lock_irqsave(&dpu->irq_lock);
		bool ready = dpu_retire_frame_locked(pipe, &done);
		uint64_t now;
		spinlock_unlock_irqrestore(&dpu->irq_lock, flags);
		dpu_deliver_frame_done(pipe);
		if (ready) {
			if (!pipe->frame_logged && !pipe->firmware_adopted &&
			    !pipe->stop_pending && pipe->active_slot && dpu_native_source_valid(pipe)) {
				dev_dbg(dpu->dev, "native cold INTF_%u frame complete: DMA %#llx",
					 pipe->intf_id, (unsigned long long)pipe->active_dma);
				pipe->frame_logged = true;
			}
			return dpu_complete_firmware(pipe);
		}
		now = timer_read_milliseconds();
		if (now >= deadline) {
			unsigned int index = (unsigned int)(pipe - dpu->pipes);
			uint64_t count = ++pipe->frame_timeouts;

			if (count == 1) {
				uint32_t ctl = dpu->variant->ctl[dpu_pipe_ctl_index(pipe)];
				uint32_t pp = dpu->variant->pingpong[index];
				struct dpu_irq frame = dpu_frame_irq(pipe);
				const struct dpu_irq_regs *irq = dpu_irq_bank(dpu, frame.bank);

				dev_dbg(dpu->dev, "frame wait INTF_%u CTL %#x TOP %#x START %#x PP %#x DSC %#x",
					 pipe->intf_id, ctl, dpu_read(dpu, ctl + CTL_TOP),
					 dpu_read(dpu, ctl + CTL_START), pp,
					 dpu_read(dpu, pp + PP_DSC_MODE));
				if (irq)
					dev_dbg(dpu->dev, "frame IRQ bank %u bit %u enabled %#x status %#x TE %#x sync %#x",
						 frame.bank, frame.bit, dpu_read(dpu, irq->enable),
						 dpu_read(dpu, irq->status), dpu_read(dpu, pp + PP_TEAR_CHECK_EN),
						 dpu_read(dpu, pp + PP_SYNC_CONFIG_VSYNC));
				if (dpu->variant->te_location == DPU_TE_PINGPONG)
					dev_dbg(dpu->dev, "frame TE source select %#x",
						 dpu_read(dpu, DPU_TOP_VSYNC_SEL));
			}
			if (!(count & (count - 1)))
				dev_warn(dpu->dev, "DPU pipe %u frame timeout, flush %#x, frames %"
					 FMT_U64 "/%u, count %" FMT_U64, index,
					 dpu_read(dpu, dpu->variant->ctl[dpu_pipe_ctl_index(pipe)] + CTL_FLUSH),
					 pipe->frame_events - pipe->frame_start[0],
					 pipe->frame_required, count);
			return ETIMEDOUT;
		}
		(void)wait_for_completion_timeout(&pipe->frame_done, deadline - now);
	}
}

static int dpu_wait_for_frame(qcom_dpu_pipe *pipe)
{
	uint64_t start = pipe->commit_started ? timer_read_tick() : 0;
	int r = dpu_finish_frame(pipe);

	if (start)
		pipe->commit_wait += timer_read_tick() - start;
	return r;
}

static int dpu_commit_ready(qcom_dpu_pipe *pipe)
{
	uintn_t flags;
	bool ready, done;

	if (!pipe->commit_nonblocking)
		return dpu_wait_for_frame(pipe);
	flags = spinlock_lock_irqsave(&pipe->dpu->irq_lock);
	ready = dpu_retire_frame_locked(pipe, &done);
	spinlock_unlock_irqrestore(&pipe->dpu->irq_lock, flags);
	dpu_deliver_frame_done(pipe);
	return ready ? dpu_complete_firmware(pipe) : EAGAIN;
}

static void dpu_log_commit_timing(qcom_dpu_pipe *pipe, uint64_t flush, uint64_t wait, int r)
{
	uint64_t end = timer_read_tick(), frequency = timer_read_freq();
	uint64_t gap = flush - pipe->commit_prepared;
	uint64_t submit = end - flush - (pipe->commit_wait - wait);
	task *current = task_current();

	if (pipe->commit_started && frequency)
		dev_dbg(pipe->dpu->dev,
			 "DPU commit pipe=%u wait=%llu prepare=%llu gap=%llu submit=%llu total=%llu us prio=%d r=%d",
			 (unsigned int)(pipe - pipe->dpu->pipes),
			 (unsigned long long)(pipe->commit_wait * 1000000 / frequency),
			 (unsigned long long)(pipe->commit_prepare * 1000000 / frequency),
			 (unsigned long long)(gap * 1000000 / frequency),
			 (unsigned long long)(submit * 1000000 / frequency),
			 (unsigned long long)((end - pipe->commit_started) * 1000000 / frequency),
			 current ? current->priority : -1, r);
	pipe->commit_started = 0;
}

/* Pipes and mixers of every routed pipe staged in this pipe's CTL. */
static void dpu_ctl_active_sets(qcom_dpu_pipe *pipe, uint32_t *pipes, uint32_t *layers)
{
	qcom_dpu *dpu = pipe->dpu;
	const qcom_dpu_variant *v = dpu->variant;
	qcom_dpu_pipe *owner = pipe->split_owner ? pipe->split_owner : pipe;
	qcom_dpu_pipe *parts[] = { owner, owner->split_peer };
	unsigned int ctl_index = dpu_pipe_ctl_index(pipe);

	*pipes = *layers = 0;
	for (unsigned int i = 0; i < ARRAY_SIZE(parts); i++) {
		unsigned int index;

		if (!parts[i] || (!parts[i]->dma_routed && !parts[i]->mode_on) ||
		    dpu_pipe_ctl_index(parts[i]) != ctl_index)
			continue;
		index = (unsigned int)(parts[i] - dpu->pipes);
		if (parts[i]->dma_routed)
			*pipes |= owner->multi ? dpu_sources_active(owner, owner->source_mask) :
				  dpu_sspp_active_bit(v->sspp_id[index]);
		*layers |= BIT(v->lm_id[index]);
	}
}

static void dpu_ctl_route_dma(qcom_dpu_pipe*pipe,bool enable){
	qcom_dpu*dpu=pipe->dpu;
	const qcom_dpu_variant*v=dpu->variant;
	unsigned index=(unsigned)(pipe-dpu->pipes);
	uint32_t ctl=v->ctl[dpu_pipe_ctl_index(pipe)],cfg=BIT(24);
	unsigned lm=v->lm_id[index],sspp=v->sspp_id[index];
	uint32_t pipes,layers;
	pipe->dma_routed=enable;
	dpu_ctl_active_sets(pipe,&pipes,&layers);
	if(v->core_major>=12){
		dpu_lm_v12_route(pipe,enable);
		dpu_block_write(dpu,ctl,CTL_FETCH_PIPE_ACTIVE,pipes);
		dpu_block_write(dpu,ctl,CTL_PIPE_ACTIVE,pipes);
		dpu_block_write(dpu,ctl,CTL_LAYER_ACTIVE,layers);
		return;
	}
	dpu_block_write(dpu,ctl,CTL_LAYER_EXT_BASE+lm*4U,0);
	dpu_block_write(dpu,ctl,CTL_LAYER_EXT2_BASE+lm*4U,0);
	dpu_block_write(dpu,ctl,CTL_LAYER_EXT3_BASE+lm*4U,0);
	if(v->core_major>=9)dpu_block_write(dpu,ctl,0x0b8U+lm*4U,0);
	if(enable){
		switch(sspp){
			case DPU_SSPP_VIG0:cfg|=1U<<0;break;
			case DPU_SSPP_VIG1:cfg|=1U<<3;break;
			case DPU_SSPP_VIG2:cfg|=1U<<6;break;
			case DPU_SSPP_VIG3:cfg|=1U<<26;break;
			case DPU_SSPP_DMA0:cfg|=1U<<18;break;
			case DPU_SSPP_DMA1:cfg|=1U<<21;break;
			case DPU_SSPP_DMA2:
				dpu_block_write(dpu,ctl,CTL_LAYER_EXT2_BASE+lm*4U,1);break;
			case DPU_SSPP_DMA3:
				dpu_block_write(dpu,ctl,CTL_LAYER_EXT2_BASE+lm*4U,1U<<4);break;
			default:break;
		}
	}
	dpu_block_write(dpu,ctl,dpu_ctl_layer_offset(lm),cfg);
	if(v->core_major>=7)dpu_block_write(dpu,ctl,CTL_FETCH_PIPE_ACTIVE,pipes);
}

static bool dpu_use_planes(qcom_dpu_pipe*pipe,const display_timing*mode,
	const display_layer_view*layers,size_t count){
	if(!pipe->dpu->variant->mixers||!count)return false;
	if(count>1)return true;
	const display_layer_info*info=&layers[0].info;
	display_layer_geometry geometry=info->geometry;
	if(display_layer_geometry_normalize(&geometry,info->width,info->height))return true;
	if(geometry.source_x||geometry.source_y||
		geometry.source_width!=info->width||geometry.source_height!=info->height||
		geometry.destination_width!=info->width||geometry.destination_height!=info->height)
		return true;
	return !info->state.opaque||info->state.corner_radius||info->state.opacity!=255||
		info->state.x<0||info->state.y<0||
		(uint64_t)info->state.x+info->width>mode->hdisplay||
		(uint64_t)info->state.y+info->height>mode->vdisplay;
}

static int dpu_plane_check(display_plane *plane, display_crtc *crtc, const display_timing *mode,
			   const display_layer_view *layers, size_t count)
{
	qcom_dpu_pipe *pipe = plane ? plane->private : NULL;
	const display_layer_view *layer;
	qcom_mdp_format format;
	struct dpu_perf_demand demand;
	size_t size;

	if (!pipe || !crtc || crtc != &pipe->crtc || !mode || (!layers && count))
		return EINVAL;
	if (!pipe->bound || count > (plane->max_layers ?: 1) || mode->hdisplay > DPU_MAX_WIDTH ||
	    mode->vdisplay > DPU_MAX_HEIGHT)
		return ENOTSUP;
	if (pipe->split_peer &&
	    ((mode->hdisplay | mode->hsync_start | mode->hsync_end | mode->htotal) & 1))
		return ERANGE;
	if (dpu_use_planes(pipe, mode, layers, count)) {
		dpu_plane_plan plan;

		return dpu_planes_check(pipe, mode, layers, count, &plan, false);
	}
	if (!count || !layers[0].info.state.visible || !layers[0].info.state.opacity)
		return 0;
	layer = &layers[0];
	if (!layer->buffer || !layer->info.width || !layer->info.height ||
	    qcom_mdp_format_from_color(layer->info.format, &format) ||
	    layer->info.width > DPU_MAX_WIDTH || layer->info.height > DPU_MAX_HEIGHT ||
	    !layer->info.stride || layer->info.stride > UINT16_MAX ||
	    layer->info.width * format.bytes > layer->info.stride ||
	    layer->info.height > SIZE_MAX / layer->info.stride)
		return ENOTSUP;
	{
		display_layer_geometry geometry=layer->info.geometry;

		if(display_layer_geometry_normalize(&geometry,layer->info.width,layer->info.height) ||
			geometry.source_x||geometry.source_y||
			geometry.source_width!=layer->info.width||
			geometry.source_height!=layer->info.height||
			geometry.destination_width!=layer->info.width||
			geometry.destination_height!=layer->info.height)
			return ENOTSUP;
	}
	size = layer->info.stride * layer->info.height;
	if (layer->info.buffer_size < size || layer->info.state.x < 0 || layer->info.state.y < 0 ||
	    (uint64_t)layer->info.state.x + layer->info.width > mode->hdisplay ||
	    (uint64_t)layer->info.state.y + layer->info.height > mode->vdisplay)
		return ENOTSUP;
	return dpu_perf_check(pipe, mode, layer, &demand);
}

static void dpu_program_source_region(qcom_dpu *dpu, unsigned int index,
				      uint32_t width, uint32_t height)
{
	static const uint32_t components[] = {
		SSPP_SW_PIX_EXT_C0_LR, SSPP_SW_PIX_EXT_C1C2_LR, SSPP_SW_PIX_EXT_C3_LR,
	};
	const qcom_dpu_variant *variant = dpu->variant;
	uint32_t sspp = variant->sspp[index];

	for (size_t i = 0; i < ARRAY_SIZE(components); i++) {
		dpu_block_write(dpu, sspp, components[i], 0);
		dpu_block_write(dpu, sspp, components[i] + 4, 0);
		dpu_block_write(dpu, sspp, components[i] + 8, dpu_size(width, height));
	}
	if (variant->multirect_sspp_mask & BIT(variant->sspp_id[index]))
		dpu_block_write(dpu, sspp, SSPP_MULTIRECT_OPMODE, 0);
}

static void dpu_program_tile(
	qcom_dpu_pipe*pipe,const display_timing*mode,const display_layer_view*layer,dma_addr_t dma,uint32_t tile_start,uint32_t tile_width
){
	qcom_dpu*dpu=pipe->dpu;
	const qcom_dpu_variant*v=dpu->variant;
	unsigned index=(unsigned)(pipe-dpu->pipes);
	qcom_mdp_format mdp_fmt;
	uint32_t first,last,source_x,output_x,width;
	uint32_t blend_alpha=0xffU;
	if(layer&&layer->info.state.visible&&qcom_mdp_format_from_color(layer->info.format,&mdp_fmt)!=0)
		return;
	if(layer&&layer->info.state.opacity<255U)blend_alpha=layer->info.state.opacity;
	dpu_block_write(dpu,v->lm[index],LM_OUT_SIZE,dpu_size(tile_width,mode->vdisplay));
	if(v->core_major>=12){
		dpu_block_write(dpu,v->lm[index],LM_BORDER_COLOR_0_V12,0);
		dpu_block_write(dpu,v->lm[index],LM_BORDER_COLOR_1_V12,0);
	}else{
		dpu_block_write(dpu,v->lm[index],LM_BORDER_COLOR_0,0);
		dpu_block_write(dpu,v->lm[index],LM_BORDER_COLOR_1,0);
	}
	if(!layer||!layer->info.state.visible){
		dpu_ctl_route_dma(pipe,false);
		return;
	}
	first=MAX((uint32_t)layer->info.state.x,tile_start);
	last=MIN((uint32_t)layer->info.state.x+(uint32_t)layer->info.width,tile_start+tile_width);
	if(first>=last){
		dpu_ctl_route_dma(pipe,false);
		return;
	}
	source_x=first-(uint32_t)layer->info.state.x;
	output_x=first-tile_start,width=last-first;
	dpu_block_write(dpu,v->sspp[index],SSPP_SRC_SIZE,dpu_size(width,(uint32_t)layer->info.height));
	dpu_block_write(dpu,v->sspp[index],SSPP_SRC_XY,source_x);
	dpu_block_write(dpu,v->sspp[index],SSPP_OUT_SIZE,dpu_size(width,(uint32_t)layer->info.height));
	dpu_block_write(dpu,v->sspp[index],SSPP_OUT_XY,((uint32_t)layer->info.state.y<<16)|output_x);
	dpu_block_write(dpu,v->sspp[index],SSPP_SRC0_ADDR,(uint32_t)dma);
	dpu_block_write(dpu,v->sspp[index],SSPP_SRC_YSTRIDE0,(uint32_t)layer->info.stride);
	dpu_program_source_region(dpu, index, width, (uint32_t)layer->info.height);
	dpu_block_write(dpu,v->sspp[index],SSPP_SRC_FORMAT,mdp_fmt.src_format);
	dpu_block_write(dpu,v->sspp[index],SSPP_SRC_UNPACK_PATTERN,mdp_fmt.unpack);
	dpu_block_write(dpu,v->sspp[index],SSPP_SRC_OP_MODE,SSPP_OP_PE_OVERRIDE);
	if (v->cdp_sspp_mask & BIT(v->sspp_id[index]))
		dpu_block_write(dpu, v->sspp[index], SSPP_CDP_CNTL,
				SSPP_CDP_ENABLE | SSPP_CDP_PRELOAD_AHEAD_64);
	if(v->core_major<4){
		dpu_block_write(dpu,v->lm[index],LM_BLEND0_BASE+LM_BLEND_OP,0x100U);
		dpu_block_write(dpu,v->lm[index],LM_BLEND0_BASE+LM_BLEND_CONST_ALPHA,blend_alpha);
		dpu_block_write(dpu,v->lm[index],LM_BLEND0_BASE+LM_BLEND_BG_ALPHA,0);
	}else if(v->core_major<12){
		dpu_block_write(dpu,v->lm[index],LM_BLEND0_BASE+LM_BLEND_OP,0x100U);
		dpu_block_write(dpu,v->lm[index],LM_BLEND0_BASE+LM_BLEND_CONST_ALPHA,blend_alpha<<16);
	}
	if(v->core_major<12){
		uint32_t op=dpu_read(dpu,v->lm[index]+LM_OP_MODE);
		dpu_block_write(dpu,v->lm[index],LM_OP_MODE,(op&(BIT(31)|BIT(30)))|BIT(1));
	}
	dpu_ctl_route_dma(pipe,true);
}

/* CTL flush bits of one pipe; its DSC and interface sub-flush bits accumulate in @dsc/@intf. */
static uint32_t dpu_pipe_flush_bits(qcom_dpu_pipe *pipe, uint32_t *dsc, uint32_t *intf)
{
	qcom_dpu *dpu = pipe->dpu;
	const qcom_dpu_variant *v = dpu->variant;
	unsigned int index = (unsigned int)(pipe - dpu->pipes);
	uint32_t flush = dpu_sspp_flush_bit(v->sspp_id[index]) | dpu_lm_flush_bit(v->lm_id[index]) |
			 CTL_FLUSH_MASK_CTL;
	qcom_dpu_pipe *owner = pipe->split_owner ?: pipe;

	flush |= owner->source_flush;

	if (pipe->dsc_hw_on && v->core_major >= 5U) {
		*dsc |= BIT(dpu_dsc_id(pipe));
		flush |= CTL_FLUSH_DSC_GROUP;
	}
	if (v->core_major >= 5) {
		*intf |= BIT(pipe->intf_id);
		flush |= CTL_FLUSH_INTF_GROUP;
	} else if (pipe->intf_id < 4) {
		flush |= BIT(31U - pipe->intf_id);
	}
	return flush;
}

/* Registers only: the handoff stop also flushes while tasks are frozen. */
static void dpu_flush_ctl(qcom_dpu_pipe *pipe, uint32_t flush, uint32_t dsc, uint32_t intf)
{
	qcom_dpu *dpu = pipe->dpu;
	uint32_t ctl = dpu->variant->ctl[dpu_pipe_ctl_index(pipe)];

	if (dsc)
		dpu_block_write(dpu, ctl, CTL_DSC_FLUSH, dsc);
	if (intf)
		dpu_block_write(dpu, ctl, CTL_INTF_FLUSH, intf);
	dpu_block_write(dpu, ctl, CTL_FLUSH, flush);
}

/*
 * A shared CTL latches both halves with one write, and so does the legacy
 * split flush through the owner's CTL; separate CTLs latch their own half.
 */
static void dpu_flush_bound_pipes(qcom_dpu_pipe *pipe)
{
	qcom_dpu *dpu = pipe->dpu;
	qcom_dpu_pipe *peer = pipe->split_peer;
	uint32_t dsc = 0, intf = 0, flush = dpu_pipe_flush_bits(pipe, &dsc, &intf);

	if (peer && (dpu->variant->core_major < 5 ||
		     dpu_pipe_ctl_index(peer) == dpu_pipe_ctl_index(pipe))) {
		flush |= dpu_pipe_flush_bits(peer, &dsc, &intf);
		peer = NULL;
	}
	dpu_flush_ctl(pipe, flush, dsc, intf);
	if (peer) {
		dsc = intf = 0;
		flush = dpu_pipe_flush_bits(peer, &dsc, &intf);
		dpu_flush_ctl(peer, flush, dsc, intf);
	}
}

static void dpu_kickoff_bound_pipes(qcom_dpu_pipe*pipe){
	qcom_dpu*dpu=pipe->dpu;
	unsigned index=(unsigned)(pipe-dpu->pipes);
	/* Video mode latches a flush at vsync; START restarts the active path. */
	if (pipe->video_mode)
		return;
	if(!pipe->command_kicks)
		pipe->first_kick_flush=dpu_read(dpu,dpu->variant->ctl[index]+CTL_FLUSH);
	pipe->command_kicks++;
	if(dpu->variant->core_major>=5)
		dpu_block_write(dpu,dpu->variant->ctl[index],CTL_PREPARE,1);
	dpu_block_write(dpu,dpu->variant->ctl[index],CTL_START,1);
	if(pipe->split_peer&&dpu->variant->core_major>=5&&dpu_pipe_ctl_index(pipe->split_peer)!=index){
		unsigned peer=(unsigned)(pipe->split_peer-dpu->pipes);
		dpu_block_write(dpu,dpu->variant->ctl[peer],CTL_PREPARE,1);
		dpu_block_write(dpu,dpu->variant->ctl[peer],CTL_START,1);
	}
}

/* Both halves of a bonded output start back to back after the flush that latched them. */
static void dpu_start_pending_timing(qcom_dpu_pipe *pipe)
{
	qcom_dpu *dpu = pipe->dpu;
	qcom_dpu_pipe *halves[] = { pipe, pipe->split_peer };

	for (unsigned int i = 0; i < ARRAY_SIZE(halves); i++) {
		if (!halves[i] || !halves[i]->timing_engine_pending)
			continue;
		dpu_block_write(dpu, dpu->variant->intf[halves[i]->intf_id], INTF_TIMING_ENGINE_EN, 1);
		halves[i]->timing_engine_pending = false;
	}
}

static int dpu_submit_frame(qcom_dpu_pipe *pipe, bool stop)
{
	qcom_dpu *dpu = pipe->dpu;
	uint32_t masks[DPU_IRQ_BANK_COUNT] = { 0 };
	uintn_t flags;
	bool first_kick = !pipe->video_mode && !pipe->command_kicks;
	int r = dpu_irq_collect(pipe, true, masks);

	if (r)
		return r;
	flags = spinlock_lock_irqsave(&dpu->irq_lock);
	if (dpu_irq_raised(dpu, masks))
		dpu->irq_consumed = true;
	dpu_irq_clear(dpu, masks);
	completion_reinit(&pipe->frame_done);
	pipe->frame_start[0] = pipe->frame_events;
	if (pipe->split_peer)
		pipe->frame_start[1] = pipe->split_peer->frame_events;
	pipe->frame_required = stop && pipe->video_mode ? 2 : 1;
	pipe->pending_slot = stop ? 0 : pipe->staged_slot;
	pipe->pending_size = stop ? 0 : pipe->staged_size;
	pipe->frame_pending = true;
	pipe->stop_pending = stop;
	pipe->staged_valid = false;
	mem_barrier();
	dpu_flush_bound_pipes(pipe);
	mem_barrier();
	if (!stop)
		dpu_start_pending_timing(pipe);
	mem_barrier();
	dpu_kickoff_bound_pipes(pipe);
	spinlock_unlock_irqrestore(&dpu->irq_lock, flags);
#ifdef CONFIG_FULL_SELFTEST
	if (dpu->test_irq_notify)
		dpu->test_irq_notify(dpu, dpu->test_irq_data);
#endif
	if (first_kick) {
		uint32_t ctl = dpu->variant->ctl[dpu_pipe_ctl_index(pipe)];
		uint32_t pp = dpu->variant->pingpong[pipe - dpu->pipes];

		dev_dbg(dpu->dev, "first command kick CTL %#x TOP %#x FLUSH before %#x START now %#x",
			 ctl, dpu_read(dpu, ctl + CTL_TOP), pipe->first_kick_flush,
			 dpu_read(dpu, ctl + CTL_START));
		if (dpu->variant->te_location == DPU_TE_PINGPONG)
			dev_dbg(dpu->dev, "kick TE height %#x init %#x start %#x rdptr %#x threshold %#x autorefresh %#x",
				 dpu_read(dpu, pp + PP_SYNC_CONFIG_HEIGHT), dpu_read(dpu, pp + PP_VSYNC_INIT_VAL),
				 dpu_read(dpu, pp + PP_START_POS), dpu_read(dpu, pp + PP_RD_PTR_IRQ),
				 dpu_read(dpu, pp + PP_SYNC_THRESH), dpu_read(dpu, pp + PP_AUTOREFRESH_CONFIG));
	}
	return 0;
}

static void dpu_log_commit_state(qcom_dpu_pipe*pipe){
	qcom_dpu*dpu=pipe?pipe->dpu:NULL;
	const qcom_dpu_variant*v=dpu?dpu->variant:NULL;
	unsigned index;
	uint32_t ctl,sspp,lm;
	if(!dpu||!v||!pipe||pipe->commit_logged)return;
	index=(unsigned)(pipe-dpu->pipes);
	if(index>=v->pipe_count)return;
	ctl=v->ctl[index],sspp=v->sspp[index],lm=v->lm[index];
	dev_verb(
		dpu->dev,
		"DPU commit pipe %u sspp %#x addr %#x size %#x stride %#x format %#x unpack %#x",
		index,sspp,dpu_read(dpu,sspp+SSPP_SRC0_ADDR),dpu_read(dpu,sspp+SSPP_SRC_SIZE),
		dpu_read(dpu,sspp+SSPP_SRC_YSTRIDE0),dpu_read(dpu,sspp+SSPP_SRC_FORMAT),
		dpu_read(dpu,sspp+SSPP_SRC_UNPACK_PATTERN)
	);
	dev_verb(
		dpu->dev,
		"DPU commit pipe %u lm %#x out %#x op %#x ctl %#x top %#x layer %#x flush %#x start %#x intr %#x/%#x",
		index,lm,dpu_read(dpu,lm+LM_OUT_SIZE),dpu_read(dpu,lm+LM_OP_MODE),ctl,
		dpu_read(dpu,ctl+CTL_TOP),dpu_read(dpu,ctl+dpu_ctl_layer_offset(v->lm_id[index])),
		dpu_read(dpu,ctl+CTL_FLUSH),dpu_read(dpu,ctl+CTL_START),
		dpu_read(dpu,DPU_TOP_INTR_STATUS),dpu_read(dpu,DPU_TOP_INTR_EN)
	);
	pipe->commit_logged=true;
}

static int dpu_plane_prepare(display_plane *plane, display_crtc *crtc, const display_timing *mode,
			    const display_layer_view *layers, size_t count)
{
	qcom_dpu_pipe *pipe = plane ? plane->private : NULL;
	const display_layer_view *layer = NULL;
	dma_addr_t dma = UINT64_MAX;
	uint32_t tile_width;
	int r;

	r = dpu_plane_check(plane, crtc, mode, layers, count);
	if (r)
		return dpu_fallback_error(pipe, r);
	if (!pipe->mode_on)
		return dpu_fallback_error(pipe, ENODEV);
	r = dpu_commit_ready(pipe);
	if (r)
		return dpu_fallback_error(pipe, r);
	if (pipe->stop_pending)
		return dpu_fallback_error(pipe, EBUSY);
	if (dpu_use_planes(pipe, mode, layers, count)) {
		r = dpu_planes_commit(pipe, mode, layers, count);
		return dpu_fallback_error(pipe, r);
	}
	if (count && layers[0].info.state.visible && layers[0].info.state.opacity) {
		layer = &layers[0];
		if(layer->bo&&gfx_bo_scanout_eligible(layer->bo,dpu_dma_device(pipe->dpu))&&
			display_layer_geometry_is_identity(&layer->info)){
			dpu_plane_plan plan={.layers=1};

			plan.sizes[0]=layer->info.stride*layer->info.height;
			r=dpu_scanout_bind_layers(pipe,layer,1,&plan);
		}else r = dpu_scanout_stage(pipe, layer);
		if (r)
			return dpu_fallback_error(pipe, r);
		dma = pipe->scanout[pipe->staged_slot - 1].buffers[0].dma;
	} else {
		r = dpu_scanout_release_deferred(pipe);
		if (r)
			return r;
		pipe->staged_slot = 0;
		pipe->staged_size = 0;
		pipe->staged_direct = false;
		pipe->staged_valid = true;
	}
	r = dpu_perf_prepare(pipe, mode, layer);
	if (r) {
		if(pipe->staged_direct)
			(void)dpu_scanout_abort_direct(pipe);
		uint64_t count = ++pipe->perf_failures;

		if (!(count & (count - 1)))
			dev_warn(pipe->dpu->dev, "DPU pipe %u perf vote failed: %s, count %"
				 FMT_U64, (unsigned int)(pipe - pipe->dpu->pipes), strerror(r),
				 count);
		return dpu_fallback_error(pipe, r);
	}
	r = dpu_fetch_prepare(pipe);
	if (!r && pipe->split_peer)
		r = dpu_fetch_prepare(pipe->split_peer);
	if (r) {
		if (pipe->staged_direct)
			(void)dpu_scanout_abort_direct(pipe);
		pipe->staged_valid = false;
		return dpu_fallback_error(pipe, r);
	}
	tile_width = pipe->split_peer ? mode->hdisplay / 2 : mode->hdisplay;
	dpu_sources_legacy(pipe);
	dpu_program_tile(pipe, mode, layer, dma, 0, tile_width);
	if (pipe->split_peer)
		dpu_program_tile(pipe->split_peer, mode, layer, dma, tile_width, tile_width);
	return 0;
}

static int dpu_plane_commit(display_plane *plane, display_crtc *crtc, const display_timing *mode,
			    const display_layer_view *layers, size_t count)
{
	qcom_dpu_pipe *pipe = plane ? plane->private : NULL;
	int r;

	if (pipe)
		pipe->commit_nonblocking = display_flush_is_nonblocking(pipe->output_dev);
	if (pipe && dpu_commit_timing) {
		pipe->commit_started = timer_read_tick();
		pipe->commit_wait = 0;
	}
	r = dpu_plane_prepare(plane, crtc, mode, layers, count);
	if (pipe && pipe->commit_started) {
		pipe->commit_prepared = timer_read_tick();
		pipe->commit_prepare = pipe->commit_prepared - pipe->commit_started -
			pipe->commit_wait;
		if (r)
			dpu_log_commit_timing(pipe, pipe->commit_prepared, pipe->commit_wait, r);
	}
	return r;
}

static int dpu_plane_disable_checked(display_plane *plane, display_crtc *crtc)
{
	qcom_dpu_pipe *pipe = plane ? plane->private : NULL;
	int r;

	if (!pipe || crtc != &pipe->crtc)
		return dpu_fallback_error(pipe, EINVAL);
	r = dpu_scanout_release(pipe);
	return dpu_fallback_error(pipe, r);
}

static void dpu_plane_disable(display_plane *plane, display_crtc *crtc)
{
	(void)dpu_plane_disable_checked(plane, crtc);
}

static device *dpu_plane_dma_device(display_plane *plane)
{
	qcom_dpu_pipe *pipe = plane ? plane->private : NULL;

	return pipe && pipe->dpu ? dpu_dma_device(pipe->dpu) : NULL;
}

const display_plane_ops dpu_plane_ops = {
	.syncs_scanout = true,
	.check = dpu_plane_check,
	.commit = dpu_plane_commit,
	.disable = dpu_plane_disable,
	.disable_checked = dpu_plane_disable_checked,
	.dma_device = dpu_plane_dma_device,
};

static int dpu_crtc_mode_valid(display_crtc *crtc, const display_timing *mode)
{
	qcom_dpu_pipe *pipe = crtc ? crtc->private : NULL;
	bool invalid;
	struct dpu_perf_demand demand;
	int r;

	if (unlikely(!pipe || !pipe->bound || !mode))
		return ERANGE;

	invalid = mode->clock_khz < 1000U || !mode->hdisplay || !mode->vdisplay;
	invalid |= mode->hdisplay > DPU_MAX_WIDTH || mode->vdisplay > DPU_MAX_HEIGHT ||
		   mode->hsync_start < mode->hdisplay;
	invalid |= mode->hsync_end < mode->hsync_start || mode->htotal < mode->hsync_end;
	invalid |= mode->vsync_start < mode->vdisplay || mode->vsync_end < mode->vsync_start ||
		   mode->vtotal < mode->vsync_end;
	if (unlikely(invalid))
		return ERANGE;
	if (pipe->split_peer &&
	    ((mode->hdisplay | mode->hsync_start | mode->hsync_end | mode->htotal) & 1U))
		return ERANGE;
	if (pipe->intf_type == QCOM_DPU_INTF_DP && pipe->pixels_per_clock == 2 &&
	    !pipe->dsc_configured) {
		unsigned int divider = pipe->split_peer && !pipe->single_intf_split ? 2 : 1;
		uint32_t width = (mode->hdisplay / divider) >> 1;
		uint32_t sync = ((mode->hsync_end - mode->hsync_start) / divider) >> 1;
		uint32_t back = ((mode->htotal - mode->hsync_end) / divider +
				 (mode->hsync_start - mode->hdisplay) / divider) >> 1;
		uint64_t period = (uint64_t)width + sync + back;

		if (!width || period > UINT16_MAX ||
		    period * mode->vtotal + sync + back - 1 > UINT32_MAX)
			return ERANGE;
	}
	if (!pipe->video_mode) {
		r = dpu_te_check(pipe, mode);
		if (r)
			return r;
		if (pipe->split_peer && !pipe->single_intf_split) {
			r = dpu_te_check(pipe->split_peer, mode);
			if (r)
				return r;
		}
	}
	if (pipe->dsc_configured) {
		uint32_t interfaces = pipe->split_peer && !pipe->single_intf_split ? 2U : 1U;

		invalid =
		    pipe->dsc.pic_width != mode->hdisplay || pipe->dsc.pic_height != mode->vdisplay;
		invalid |= (uint32_t)pipe->dsc.slice_width * pipe->dsc.slice_count * interfaces !=
			   mode->hdisplay;
		if (invalid)
			return ERANGE;
	}
	return dpu_perf_check(pipe, mode, NULL, &demand);
}

static void dpu_program_timing(qcom_dpu_pipe*pipe,const display_timing*m){
	qcom_dpu*dpu=pipe->dpu;
	uint32_t base=dpu->variant->intf[pipe->intf_id];
	uint32_t divider=(pipe->split_peer||pipe->split_owner)&&!pipe->single_intf_split?2U:1U;
	uint32_t hp=m->htotal/divider,vp=m->vtotal;
	uint32_t hdisplay=m->hdisplay/divider;
	uint32_t data_width=hdisplay;
	uint32_t hsync=(m->hsync_end-m->hsync_start)/divider;
	uint32_t vsync=m->vsync_end-m->vsync_start;
	uint32_t hback=(m->htotal-m->hsync_end)/divider;
	uint32_t hfront = (m->hsync_start - m->hdisplay) / divider;
	uint32_t vback=m->vtotal-m->vsync_end;
	uint32_t vfront = m->vsync_start - m->vdisplay;
	uint32_t hstart,hend,vstart,vend;
	uint32_t active_vend;
	/* Keep fields owned by earlier boot stages; only the active window is ours. */
	uint32_t cfg = (dpu_read(dpu, base + INTF_CONFIG) &
			~(INTF_CFG_ACTIVE_H_EN | INTF_CFG_ACTIVE_V_EN)) |
		       INTF_CFG_ACTIVE_H_EN | INTF_CFG_ACTIVE_V_EN;
	uint32_t cfg2=INTF_CFG2_DATA_HCTL_EN;
	uint32_t polarity=0;
	bool wide_bus = pipe->pixels_per_clock == 2 ||
		(pipe->dsc_configured && dpu->variant->dsc_wide_bus);

	if (wide_bus)
		cfg2 |= INTF_CFG2_DATABUS_WIDEN;
	if (pipe->intf_type == QCOM_DPU_INTF_DP && wide_bus && !pipe->dsc_configured) {
		hback = (hback + hfront) >> 1;
		hfront = 0;
		vback += vfront;
		vfront = 0;
		hdisplay >>= 1;
		hsync >>= 1;
		hp = hdisplay + hsync + hback;
		data_width = hdisplay;
	}
	if(pipe->dsc_configured){
		uint32_t bytes=(uint32_t)pipe->dsc.slice_chunk_size*
			pipe->dsc.slice_count;
		uint32_t bits_per_clock=pipe->dsc.bits_per_component*3U;
		hp-=hdisplay;
		hdisplay=(bytes*8U+bits_per_clock-1U)/bits_per_clock;
		hp+=hdisplay;
		data_width = (bytes + (wide_bus ? 5U : 2U)) / (wide_bus ? 6U : 3U);
		cfg2|=INTF_CFG2_DCE_DATA_COMPRESS;
	} else if (wide_bus && pipe->intf_type != QCOM_DPU_INTF_DP) {
		data_width >>= 1;
	}
	hstart=hsync+hback,hend=hstart+hdisplay-1U;
	vstart=(vsync+vback)*hp;
	vend = (vp - vfront) * hp - 1U;
	active_vend = vend;
	if(pipe->intf_type==QCOM_DPU_INTF_DP){
		vstart += hstart;
		vend -= hfront;
		active_vend = vstart + m->vdisplay * hp - 1;
	}
	if (pipe->intf_type != QCOM_DPU_INTF_DSI) {
		if (m->flags & DISPLAY_TIMING_NHSYNC)
			polarity |= BIT(0);
		if (m->flags & DISPLAY_TIMING_NVSYNC)
			polarity |= BIT(1);
	}
	dpu_block_write(dpu,base,INTF_HSYNC_CTL,(hp<<16)|hsync);
	dpu_block_write(dpu,base,INTF_VSYNC_PERIOD_F0,vp*hp);
	dpu_block_write(dpu,base,INTF_VSYNC_PULSE_WIDTH_F0,vsync*hp);
	dpu_block_write(dpu,base,INTF_DISPLAY_HCTL,(hend<<16)|hstart);
	dpu_block_write(dpu,base,INTF_DISPLAY_V_START_F0,vstart);
	dpu_block_write(dpu,base,INTF_DISPLAY_V_END_F0,vend);
	dpu_block_write(dpu,base,INTF_ACTIVE_HCTL,(hend<<16)|hstart);
	dpu_block_write(dpu,base,INTF_ACTIVE_V_START_F0,vstart);
	dpu_block_write(dpu, base, INTF_ACTIVE_V_END_F0, active_vend);
	dpu_block_write(dpu,base,INTF_BORDER_COLOR,0);
	dpu_block_write(dpu,base,INTF_UNDERFLOW_COLOR,0xffU);
	dpu_block_write(dpu,base,INTF_HSYNC_SKEW,0);
	dpu_block_write(dpu,base,INTF_POLARITY_CTL,polarity);
	dpu_block_write(dpu,base,INTF_FRAME_LINE_COUNT_EN,3);
	dpu_block_write(dpu,base,INTF_CONFIG,cfg);
	dpu_block_write(dpu,base,INTF_PANEL_FORMAT,DPU_PANEL_RGB888);
	if(dpu->variant->core_major>=5){
		dpu_block_write(dpu,base,INTF_CONFIG2,cfg2);
		dpu_block_write(dpu,base,INTF_DISPLAY_DATA_HCTL,((hstart+data_width-1U)<<16)|hstart);
		dpu_block_write(dpu,base,INTF_ACTIVE_DATA_HCTL,0);
	}
}

static void dpu_setup_split(qcom_dpu_pipe*pipe,bool enable){
	qcom_dpu*dpu=pipe->dpu;
	uint32_t lower=0,upper=0;
	if(enable){
		if(pipe->intf_id==2U)lower=BIT(4),upper=BIT(8);
		else lower=BIT(8),upper=BIT(4);
	}
	/* Linux requests the single split flush for every bonded video pair. */
	dpu_write(dpu,DPU_TOP_SSPP_SPARE,enable&&(dpu->variant->core_major<5||pipe->video_mode)?1U:0U);
	dpu_write(dpu,DPU_TOP_SPLIT_LOWER_CTRL,lower);
	dpu_write(dpu,DPU_TOP_SPLIT_UPPER_CTRL,upper);
	dpu_write(dpu,DPU_TOP_SPLIT_ENABLE,enable?1U:0U);
}

static void dpu_setup_pingpong_split(qcom_dpu_pipe*pipe,bool enable){
	qcom_dpu*dpu=pipe->dpu;
	unsigned index;
	uint32_t config;
	if(unlikely(!dpu||!pipe||!pipe->single_intf_split))return;
	index=(unsigned)(pipe-dpu->pipes);
	if(pipe->split_owner)index=(unsigned)(pipe->split_owner-dpu->pipes);
	if(!enable){
		dpu_write(dpu,DPU_TOP_SSPP_SPARE,0);
		dpu_write(dpu,DPU_TOP_SPLIT_LOWER_CTRL,0);
		dpu_write(dpu,DPU_TOP_SPLIT_UPPER_CTRL,0);
		dpu_write(dpu,DPU_TOP_SPLIT_ENABLE,0);
		dpu_write(dpu,DPU_TOP_PPB0_CTL,0);
		dpu_write(dpu,DPU_TOP_PPB0_CONFIG,0);
		dpu_write(dpu,DPU_TOP_PPB1_CTL,0);
		dpu_write(dpu,DPU_TOP_PPB1_CONFIG,0);
		return;
	}
	config=DPU_TOP_PPB_SPLIT_ENABLE|((pipe->intf_id+1U)<<20);
	dpu_write(dpu,DPU_TOP_SSPP_SPARE,1);
	dpu_write(dpu,DPU_TOP_SPLIT_LOWER_CTRL,DPU_TOP_SPLIT_FREE_RUN);
	dpu_write(dpu,DPU_TOP_SPLIT_UPPER_CTRL,DPU_TOP_SPLIT_FREE_RUN);
	dpu_write(dpu,DPU_TOP_SPLIT_ENABLE,1);
	if(index&1U){
		dpu_write(dpu,DPU_TOP_PPB0_CTL,0);
		dpu_write(dpu,DPU_TOP_PPB0_CONFIG,0);
		dpu_write(dpu,DPU_TOP_PPB1_CTL,DPU_TOP_PPB_HORZ_SPLIT);
		dpu_write(dpu,DPU_TOP_PPB1_CONFIG,config);
	}else{
		dpu_write(dpu,DPU_TOP_PPB0_CTL,DPU_TOP_PPB_HORZ_SPLIT);
		dpu_write(dpu,DPU_TOP_PPB0_CONFIG,config);
		dpu_write(dpu,DPU_TOP_PPB1_CTL,0);
		dpu_write(dpu,DPU_TOP_PPB1_CONFIG,0);
	}
}

static int dpu_bind_pingpong(qcom_dpu_pipe *pipe, bool enable)
{
	qcom_dpu *dpu = pipe->dpu;
	const qcom_dpu_variant *variant = dpu->variant;
	unsigned int index = (unsigned int)(pipe - dpu->pipes);
	uint32_t base, value;

	if (!variant->pingpong_ids)
		return 0;
	if (index >= variant->pipe_count || pipe->intf_id >= variant->intf_count)
		return EINVAL;
	if (enable && variant->pingpong_ids[index] > 7)
		return ERANGE;
	base = variant->intf[pipe->intf_id];
	if (!base)
		return ENODEV;
	value = dpu_read(dpu, base + INTF_MUX) & ~0xfU;
	value |= enable ? variant->pingpong_ids[index] : 0xf;
	dpu_block_write(dpu, base, INTF_MUX, value);
	return 0;
}

static void dpu_retire_firmware_route(qcom_dpu_pipe *pipe)
{
	qcom_dpu *dpu = pipe->dpu;
	const qcom_dpu_variant *variant = dpu->variant;
	unsigned int owner = dpu_pipe_ctl_index(pipe);
	uint32_t mask = BIT(pipe->intf_id);

	if (variant->core_major < 5)
		return;
	for (unsigned int i = 0; i < variant->pipe_count; i++) {
		uint32_t ctl = variant->ctl[i];
		uint32_t active = dpu_read(dpu, ctl + CTL_INTF_ACTIVE);

		if (i == owner || !(active & mask))
			continue;
		/* Only the native CTL may feed the interface after the mux moves. */
		active &= ~mask;
		dpu_block_write(dpu, ctl, CTL_INTF_ACTIVE, active);
		dpu_block_write(dpu, ctl, CTL_INTF_MASTER,
				dpu_read(dpu, ctl + CTL_INTF_MASTER) & ~mask);
		if (active)
			continue;
		dpu_block_write(dpu, ctl, CTL_FETCH_PIPE_ACTIVE, 0);
		if (variant->core_major >= 12) {
			dpu_block_write(dpu, ctl, CTL_PIPE_ACTIVE, 0);
			dpu_block_write(dpu, ctl, CTL_LAYER_ACTIVE, 0);
		}
	}
}

/*
 * With adopt, the firmware's interface timing and compression keep running
 * untouched: the panel decodes the stream with the parameters the firmware
 * set it up with, and only the pixels' source changes.
 */
static int dpu_enable_pipe(qcom_dpu_pipe *pipe, const display_timing *mode,
			   bool master, bool program_interface, bool adopt)
{
	qcom_dpu *dpu = pipe->dpu;
	const qcom_dpu_variant *variant = dpu->variant;
	unsigned int index = (unsigned int)(pipe - dpu->pipes);
	unsigned int ctl_index = dpu_pipe_ctl_index(pipe);
	uint32_t ctl = variant->ctl[ctl_index];
	int r;

	if (program_interface) {
		if (adopt)
			dpu_retire_firmware_route(pipe);
		r = dpu_bind_pingpong(pipe, true);
		if (r)
			return r;
		if (pipe->video_mode) {
			if (!adopt)
				dpu_program_timing(pipe, mode);
		} else {
			r = dpu_te_configure(pipe, mode);
			if (r) {
				(void)dpu_bind_pingpong(pipe, false);
				return r;
			}
		}
		if (variant->core_major >= 5) {
			uint32_t top = variant->core_major >= 7 ? 0xfU << 28 : 0;
			bool intf_master = master && pipe->split_peer && !pipe->single_intf_split;

			if (!pipe->video_mode)
				top |= BIT(17);
			if (ctl_index != index) {
				/* The owner already set the mode and master; add this interface. */
				dpu_block_write(dpu, ctl, CTL_INTF_ACTIVE,
						dpu_read(dpu, ctl + CTL_INTF_ACTIVE) | BIT(pipe->intf_id));
			} else {
				dpu_block_write(dpu, ctl, CTL_TOP, top);
				dpu_block_write(dpu, ctl, CTL_INTF_ACTIVE, BIT(pipe->intf_id));
				dpu_block_write(dpu, ctl, CTL_INTF_MASTER,
						intf_master ? BIT(pipe->intf_id) : 0);
			}
			if (!pipe->video_mode) {
				uint32_t base = variant->intf[pipe->intf_id];
				uint32_t cfg = dpu_read(dpu, base + INTF_CONFIG2);

				cfg &= ~(INTF_CFG2_DATABUS_WIDEN | INTF_CFG2_DCE_DATA_COMPRESS);
				if (pipe->pixels_per_clock == 2)
					cfg |= INTF_CFG2_DATABUS_WIDEN;
				if (pipe->dsc_configured) {
					cfg |= INTF_CFG2_DCE_DATA_COMPRESS;
					if (variant->dsc_wide_bus)
						cfg |= INTF_CFG2_DATABUS_WIDEN;
				}
				dpu_block_write(dpu, base, INTF_CONFIG2, cfg);
			}
		} else {
			dpu_block_write(dpu, ctl, CTL_TOP,
					dpu_ctl_top_config(pipe->intf_id, pipe->video_mode));
		}
	}
	/* Downstream _sde_encoder_update_ppb_size(): hdisplay x lines per pingpong. */
	if (variant->ppb_lines && !adopt) {
		uint32_t pingpongs = pipe->split_peer || pipe->split_owner ? 2U : 1U;
		uint32_t pixels = (uint32_t)mode->hdisplay * variant->ppb_lines / pingpongs;

		dpu_block_write(dpu, variant->pingpong[index], PP_PPB_FIFO_SIZE,
				(pixels / 4U) & 0xfffU);
	}
	if (pipe->dsc_configured && adopt)
		pipe->dsc_hw_on = true;
	else if (pipe->dsc_configured)
		dpu_dsc_enable(pipe);
	/*
	 * As Linux dpu_encoder_phys_vid_handle_post_kickoff(): video timing
	 * starts only after the first CTL flush, so the bridge and panel enable
	 * commands reach the panel before the interface streams pixels.
	 */
	if (program_interface && pipe->video_mode && !adopt)
		pipe->timing_engine_pending = true;
	pipe->timing = *mode;
	pipe->mode_on = true;
	return 0;
}

static void dpu_disable_pipe(qcom_dpu_pipe*pipe,bool program_interface){
	qcom_dpu*dpu=pipe->dpu;
	const qcom_dpu_variant*v=dpu->variant;
	unsigned index=(unsigned)(pipe-dpu->pipes);
	unsigned ctl_index=dpu_pipe_ctl_index(pipe);
	uint32_t ctl=v->ctl[ctl_index];
	if(program_interface){
		pipe->timing_engine_pending=false;
		if(pipe->video_mode)dpu_block_write(dpu,v->intf[pipe->intf_id],INTF_TIMING_ENGINE_EN,0);
		else
			dpu_te_disable(pipe);
		(void)dpu_bind_pingpong(pipe, false);
	}
	dpu_dsc_disable(pipe);
	if(program_interface){
		if(v->core_major>=5&&ctl_index!=index){
			dpu_block_write(dpu,ctl,CTL_INTF_ACTIVE,dpu_read(dpu,ctl+CTL_INTF_ACTIVE)&~BIT(pipe->intf_id));
		}else if(v->core_major>=5){
			dpu_block_write(dpu,ctl,CTL_INTF_ACTIVE,0);
			dpu_block_write(dpu,ctl,CTL_INTF_MASTER,0);
		}else dpu_block_write(dpu,ctl,CTL_TOP,0);
	}
	pipe->mode_on=false;
}

static int dpu_crtc_enable(display_crtc *crtc, const display_timing *mode)
{
	qcom_dpu_pipe *pipe = crtc ? crtc->private : NULL;
	qcom_dpu *dpu = pipe ? pipe->dpu : NULL;
	uint32_t masks[DPU_IRQ_BANK_COUNT] = { 0 };
	bool adopt;
	uintn_t flags;
	int r;

	r = dpu_crtc_mode_valid(crtc, mode);
	if (r)
		return dpu_fallback_error(pipe, r);
	if (pipe->mode_on || pipe->frame_pending || pipe->stop_pending)
		return dpu_fallback_error(pipe, EBUSY);
	r = dpu_irq_collect(pipe, false, masks);
	if (r)
		return dpu_fallback_error(pipe, r);
	adopt = !pipe->firmware_fallback && (pipe->firmware_adopted ||
		(pipe->intf_type == QCOM_DPU_INTF_DP && qcom_dpu_firmware_pending(crtc)));
	pipe->firmware_adopted = adopt;
	if (adopt && pipe->firmware_video_compat && !pipe->firmware_fallback) {
		r = dpu_perf_retire_firmware(dpu);
		if (r)
			return r;
	}
	if (adopt) {
		/*
		 * The firmware may have flagged a mixer as the right half of a
		 * source split, placing its layers in whole-screen coordinates;
		 * this pipeline's mixers each place theirs in their own tile, as
		 * after a reset.
		 */
		dpu_block_write(dpu, dpu->variant->lm[pipe - dpu->pipes], LM_OP_MODE, 0);
		if (pipe->split_peer)
			dpu_block_write(dpu, dpu->variant->lm[pipe->split_peer - dpu->pipes], LM_OP_MODE, 0);
		dev_dbg(dpu->dev, "adopting %s INTF_%u", pipe->video_mode ? "video" : "command", pipe->intf_id);
	}
	r = dpu_perf_prepare(pipe, mode, NULL);
	if (r)
		goto fail_perf;
	r = dpu_fetch_prepare(pipe);
	if (!r && pipe->split_peer)
		r = dpu_fetch_prepare(pipe->split_peer);
	if (r)
		goto fail_perf;
	if (!pipe->video_mode && !pipe->split_peer)
		dpu_setup_split(pipe, false);
	if (pipe->split_peer && !pipe->single_intf_split && (!adopt || !pipe->video_mode))
		dpu_setup_split(pipe, true);
	if (pipe->split_peer && pipe->single_intf_split && (!adopt || !pipe->video_mode))
		dpu_setup_pingpong_split(pipe, !pipe->dsc_configured);
	r = dpu_enable_pipe(pipe, mode, true, true, adopt);
	if (r)
		goto fail_split;
	if (pipe->split_peer) {
		r = dpu_enable_pipe(pipe->split_peer, mode, false, !pipe->single_intf_split, adopt);
		if (r)
			goto fail_primary;
	}
	flags = spinlock_lock_irqsave(&dpu->irq_lock);
	dpu_irq_clear(dpu, masks);
	dpu_irq_update(dpu, masks, true);
	spinlock_unlock_irqrestore(&dpu->irq_lock, flags);
	/* Other MDSS children retire their firmware IRQs before modesetting. */
	if (dpu->irq_registered)
		irq_enable(dpu->irq);
	return 0;
fail_primary:
	dpu_disable_pipe(pipe, true);
fail_split:
	if (pipe->split_peer && pipe->single_intf_split)
		dpu_setup_pingpong_split(pipe, false);
	if (pipe->split_peer && !pipe->single_intf_split)
		dpu_setup_split(pipe, false);
fail_perf:
	{
		int fallback = dpu_queue_firmware_fallback_retire(pipe);
		int cleanup = dpu_perf_stop(pipe);

		return fallback ? fallback : cleanup ? cleanup : r;
	}
}

static int dpu_crtc_disable_checked(display_crtc *crtc)
{
	qcom_dpu_pipe *pipe = crtc ? crtc->private : NULL;
	qcom_dpu *dpu = pipe ? pipe->dpu : NULL;
	uint32_t masks[DPU_IRQ_BANK_COUNT] = { 0 };
	uintn_t flags;
	int r;

	if (!dpu || !pipe->bound || pipe->split_owner)
		return dpu_fallback_error(pipe, EINVAL);
	if (!pipe->mode_on && (!pipe->split_peer || !pipe->split_peer->mode_on))
		return pipe->frame_pending ? dpu_fallback_error(pipe, EBUSY) :
			dpu_fallback_error(pipe, dpu_perf_stop(pipe));
	r = dpu_irq_collect(pipe, false, masks);
	if (r)
		return dpu_fallback_error(pipe, r);
	r = dpu_wait_for_frame(pipe);
	if (r)
		return dpu_fallback_error(pipe, r);
	if (!pipe->stop_pending && pipe->active_slot) {
		dpu_ctl_route_dma(pipe, false);
		if (pipe->split_peer)
			dpu_ctl_route_dma(pipe->split_peer, false);
		r = dpu_submit_frame(pipe, true);
		if (r)
			return dpu_fallback_error(pipe, r);
		r = dpu_wait_for_frame(pipe);
		if (r)
			return dpu_fallback_error(pipe, r);
	}
	if (pipe->split_peer)
		dpu_disable_pipe(pipe->split_peer, !pipe->single_intf_split);
	dpu_disable_pipe(pipe, true);
	flags = spinlock_lock_irqsave(&dpu->irq_lock);
	dpu_irq_update(dpu, masks, false);
	spinlock_unlock_irqrestore(&dpu->irq_lock, flags);
	if (pipe->split_peer && pipe->single_intf_split)
		dpu_setup_pingpong_split(pipe, false);
	if (pipe->split_peer && !pipe->single_intf_split)
		dpu_setup_split(pipe, false);
	pipe->stop_pending = false;
	pipe->staged_valid = false;
	flags = spinlock_lock_irqsave(&dpu->irq_lock);
	pipe->source_mask = pipe->source_retired = pipe->source_flush = 0;
	pipe->multi = false;
	spinlock_unlock_irqrestore(&dpu->irq_lock, flags);
	return dpu_fallback_error(pipe, dpu_perf_stop(pipe));
}

static void dpu_crtc_disable(display_crtc *crtc)
{
	(void)dpu_crtc_disable_checked(crtc);
}

static int dpu_crtc_submit(display_crtc *crtc)
{
	qcom_dpu_pipe *pipe = crtc ? crtc->private : NULL;
	int r;

	if (!pipe)
		return ENODEV;
	if (!pipe->bound || !pipe->mode_on)
		return dpu_fallback_error(pipe, ENODEV);
	if (pipe->stop_pending)
		return dpu_fallback_error(pipe, EBUSY);
	r = dpu_commit_ready(pipe);
	if (r || !pipe->staged_valid)
		return dpu_fallback_error(pipe, r);
	if (!pipe->active_slot && !pipe->staged_slot) {
		pipe->staged_valid = false;
		return 0;
	}
	r = dpu_submit_frame(pipe, false);
	if (!r)
		dpu_log_commit_state(pipe);
	if (!r && (pipe->firmware_adopted || pipe->firmware_fallback))
		r = dpu_wait_for_frame(pipe);
	return dpu_fallback_error(pipe, r);
}

static int dpu_crtc_flush(display_crtc *crtc)
{
	qcom_dpu_pipe *pipe = crtc ? crtc->private : NULL;
	uint64_t start = pipe && pipe->commit_started ? timer_read_tick() : 0;
	uint64_t wait = pipe ? pipe->commit_wait : 0;
	int r = dpu_crtc_submit(crtc);

	if (start)
		dpu_log_commit_timing(pipe, start, wait, r);
	return r;
}

static int dpu_crtc_wait(display_crtc *crtc)
{
	qcom_dpu_pipe *pipe = crtc ? crtc->private : NULL;
	int r;

	r = pipe ? dpu_wait_for_frame(pipe) : EINVAL;
	if (!r)
		r = dpu_scanout_release_deferred(pipe);
	return dpu_fallback_error(pipe, r);
}

const display_crtc_ops dpu_crtc_ops = {
	.mode_valid = dpu_crtc_mode_valid,
	.atomic_enable = dpu_crtc_enable,
	.atomic_disable = dpu_crtc_disable,
	.atomic_disable_checked = dpu_crtc_disable_checked,
	.atomic_flush = dpu_crtc_flush,
	.atomic_wait = dpu_crtc_wait,
	.handoff = &dpu_crtc_handoff_ops,
};

static const unsigned int dpu_handoff_sspp_regs[DPU_HANDOFF_SSPP_REGS] = {
	SSPP_SRC_SIZE, SSPP_SRC_XY, SSPP_OUT_SIZE, SSPP_OUT_XY, SSPP_SRC0_ADDR,
	SSPP_SRC_YSTRIDE0, SSPP_SRC_FORMAT, SSPP_SRC_UNPACK_PATTERN, SSPP_SRC_OP_MODE,
	SSPP_SW_PIX_EXT_C0_LR, SSPP_SW_PIX_EXT_C0_LR + 4, SSPP_SW_PIX_EXT_C0_LR + 8,
	SSPP_SW_PIX_EXT_C1C2_LR, SSPP_SW_PIX_EXT_C1C2_LR + 4, SSPP_SW_PIX_EXT_C1C2_LR + 8,
	SSPP_SW_PIX_EXT_C3_LR, SSPP_SW_PIX_EXT_C3_LR + 4, SSPP_SW_PIX_EXT_C3_LR + 8,
};

static void dpu_handoff_save(qcom_dpu_pipe *pipe, uint32_t *regs)
{
	qcom_dpu *dpu = pipe->dpu;
	uint32_t sspp = dpu->variant->sspp[pipe - dpu->pipes];

	for (unsigned int i = 0; i < DPU_HANDOFF_SSPP_REGS; i++)
		regs[i] = dpu_read(dpu, sspp + dpu_handoff_sspp_regs[i]);
}

static void dpu_handoff_restore(qcom_dpu_pipe *pipe, const uint32_t *regs, bool routed)
{
	qcom_dpu *dpu = pipe->dpu;
	uint32_t sspp = dpu->variant->sspp[pipe - dpu->pipes];

	for (unsigned int i = 0; i < DPU_HANDOFF_SSPP_REGS; i++)
		dpu_block_write(dpu, sspp, dpu_handoff_sspp_regs[i], regs[i]);
	dpu_ctl_route_dma(pipe, routed);
}

/* Latches the staged slot, so slot tracking matches the hardware again. */
static int dpu_handoff_latch(qcom_dpu_pipe *pipe, unsigned int slot, size_t size)
{
	int r;

	pipe->staged_slot = slot;
	pipe->staged_size = size;
	r = dpu_submit_frame(pipe, false);
	return r ? r : dpu_wait_for_frame(pipe);
}

/* Scans a full-screen BGRA framebuffer at a DMA address equal to its PA. */
int dpu_handoff_bind(qcom_dpu_pipe *pipe, uint32_t address, uint32_t stride,
		     qcom_dpu_handoff_saved *saved)
{
	const display_timing *mode = &pipe->timing;
	display_layer_view layer = {
		.info = {
			.state = { .opacity = 255, .visible = true, .opaque = true },
			.buffer_size = (size_t)stride * mode->vdisplay,
			.width = mode->hdisplay,
			.height = mode->vdisplay,
			.stride = stride,
			.format = FORMAT_BGRA8888,
		},
	};
	uint32_t tile_width = pipe->split_peer ? mode->hdisplay / 2 : mode->hdisplay;
	int r;

	if (!pipe->mode_on || !dpu_handoff_can_refresh(pipe))
		return ENOTSUP;
	r = dpu_wait_for_frame(pipe);
	if (r)
		return r;
	if (pipe->stop_pending || pipe->staged_valid || (pipe->multi && !pipe->active_slot))
		return EBUSY;
	dpu_handoff_save(pipe, saved->sspp[0]);
	if (pipe->split_peer)
		dpu_handoff_save(pipe->split_peer, saved->sspp[1]);
	saved->slot = pipe->active_slot;
	saved->size = pipe->active_size;
	saved->multi = pipe->multi;
	pipe->multi = false;
	dpu_program_tile(pipe, mode, &layer, address, 0, tile_width);
	if (pipe->split_peer)
		dpu_program_tile(pipe->split_peer, mode, &layer, address, tile_width, tile_width);
	/* Keep the saved slot in place while the temporary handoff frame is live. */
	pipe->handoff_bound = true;
	r = dpu_handoff_latch(pipe, 0, 0);
	if (!r) {
		return 0;
	}
	(void)dpu_handoff_unbind(pipe, saved);
	return r;
}

int dpu_handoff_unbind(qcom_dpu_pipe *pipe, const qcom_dpu_handoff_saved *saved)
{
	int r = dpu_wait_for_frame(pipe);

	if (r)
		return r;
	pipe->multi = saved->multi;
	if (saved->multi) {
		dpu_planes_program(pipe, &pipe->timing, &pipe->scanout[saved->slot - 1]);
	} else {
		dpu_handoff_restore(pipe, saved->sspp[0], saved->slot != 0);
		if (pipe->split_peer)
			dpu_handoff_restore(pipe->split_peer, saved->sspp[1], saved->slot != 0);
	}
	r = dpu_handoff_latch(pipe, saved->slot, saved->size);
	if (!r)
		pipe->handoff_bound = false;
	return r;
}

#define DPU_HANDOFF_TIMEOUT_MS 50U
#define DPU_HANDOFF_IDLE_MS    2U

/* Handoff stop runs with tasks frozen: registers only, no locks or logging. */
static void dpu_handoff_stop_pipe(qcom_dpu_pipe *pipe)
{
	qcom_dpu *dpu = pipe->dpu;
	const qcom_dpu_variant *v = dpu->variant;
	qcom_dpu_pipe *peer = pipe->split_peer;

	dpu_ctl_route_dma(pipe, false);
	if (peer)
		dpu_ctl_route_dma(peer, false);
	dpu_flush_bound_pipes(pipe);
	if (!pipe->video_mode)
		return;
	dpu_block_write(dpu, v->intf[pipe->intf_id], INTF_TIMING_ENGINE_EN, 0);
	if (peer && !pipe->single_intf_split)
		dpu_block_write(dpu, v->intf[peer->intf_id], INTF_TIMING_ENGINE_EN, 0);
}

/* True while an interface still scans out or a command-mode kick is pending. */
static bool dpu_handoff_sample(qcom_dpu *dpu, uint32_t counts[QCOM_DPU_MAX_PIPES][2])
{
	const qcom_dpu_variant *v = dpu->variant;
	bool changed = false;

	for (unsigned int i = 0; i < v->pipe_count; i++) {
		qcom_dpu_pipe *pipe = &dpu->pipes[i];
		uint32_t base, frame, line;

		if (!pipe->bound || !pipe->mode_on || pipe->handoff_bound ||
		    (pipe->split_owner && pipe->split_owner->handoff_bound))
			continue;
		if (!pipe->video_mode) {
			unsigned int ctl = dpu_pipe_ctl_index(pipe);

			if (dpu_read(dpu, v->ctl[ctl] + CTL_START) & 1)
				changed = true;
			continue;
		}
		base = v->intf[pipe->intf_id];
		frame = dpu_read(dpu, base + INTF_FRAME_COUNT);
		line = dpu_read(dpu, base + INTF_LINE_COUNT);
		if (frame != counts[i][0] || line != counts[i][1])
			changed = true;
		counts[i][0] = frame;
		counts[i][1] = line;
	}
	return changed;
}

/* Bounds for stopping a scanout this kernel does not own yet. */
#define DPU_FIRMWARE_FETCH_FRAMES_MS 100U
#define DPU_FIRMWARE_FETCH_HALT_MS   50U

static bool dpu_firmware_frames_advanced(const qcom_dpu_variant *v, uint8_t *mdp, uint32_t running,
					 const uint32_t *start, uint32_t frames)
{
	for (unsigned int i = 0; i < v->intf_count; i++) {
		if (!(running & BIT(i)) || !v->intf[i])
			continue;
		if (mmio_read32(mdp + v->intf[i] + INTF_FRAME_COUNT) - start[i] < frames)
			return false;
	}
	return true;
}

/*
 * A scanout left by an earlier kernel reads its frames through that kernel's
 * IOMMU tables. Before those tables are replaced, every source pipe is taken
 * off its mixer and flushed, so the mixers show their border colour while the
 * interfaces and the panel link keep running; then the fetch is confirmed
 * stopped: by the VBIF halt acknowledgement where the fetch layout is known,
 * else by two frames passing on a running video timing engine. ETIMEDOUT
 * whenever neither confirms it (a command-mode panel without a halt
 * layout included): the caller must not trust the fetch to be stopped.
 */
uint32_t dpu_takeover_halted_xins;

int dpu_stop_firmware_fetch(const qcom_dpu_variant *v, uint8_t *mdp, uint8_t *vbif, uint32_t running)
{
	uint32_t start[ARRAY_SIZE(v->intf)] = { 0 }, ctls[QCOM_DPU_MAX_PIPES], flushes[QCOM_DPU_MAX_PIPES];
	unsigned int ctl_count = 0;
	uint64_t deadline;
	bool frames = false;

	if (!v || !mdp)
		return EINVAL;
	/* Only interfaces whose timing engine runs count frames. */
	for (unsigned int i = 0; i < v->intf_count && i < ARRAY_SIZE(start); i++) {
		if (!(running & BIT(i)) || !v->intf[i] ||
		    !(mmio_read32(mdp + v->intf[i] + INTF_TIMING_ENGINE_EN) & 1U)) {
			running &= ~BIT(i);
			continue;
		}
		start[i] = mmio_read32(mdp + v->intf[i] + INTF_FRAME_COUNT);
	}
	for (unsigned int i = 0; i < v->pipe_count; i++) {
		uint32_t ctl = v->ctl[i], flush;
		unsigned int lm = v->lm_id[i], at;

		if (!ctl)
			continue;
		if (v->core_major >= 12) {
			uint32_t mixer = v->lm[i];

			mmio_write32(mdp + ctl + CTL_FETCH_PIPE_ACTIVE, 0);
			mmio_write32(mdp + ctl + CTL_PIPE_ACTIVE, 0);
			mmio_write32(mdp + ctl + CTL_LAYER_ACTIVE, 0);
			/* v12 mixers name their sources themselves: none, border colour only. */
			if (mixer) {
				mmio_write32(mdp + mixer + LM_BG_SRC_SEL_V12, LM_SRC_SEL_RESET_V12);
				for (unsigned int stage = 0; stage < LM_BLEND_STAGE_COUNT_V12; stage++)
					mmio_write32(mdp + mixer + LM_BLEND0_BASE_V12 + stage * LM_BLEND0_STRIDE_V12 +
						     LM_BLEND_FG_SRC_SEL_V12, LM_SRC_SEL_RESET_V12);
			}
		} else {
			mmio_write32(mdp + ctl + CTL_LAYER_EXT_BASE + lm * 4U, 0);
			mmio_write32(mdp + ctl + CTL_LAYER_EXT2_BASE + lm * 4U, 0);
			mmio_write32(mdp + ctl + CTL_LAYER_EXT3_BASE + lm * 4U, 0);
			if (v->core_major >= 9)
				mmio_write32(mdp + ctl + 0x0b8U + lm * 4U, 0);
			/* Border colour only. */
			mmio_write32(mdp + ctl + dpu_ctl_layer_offset(lm), BIT(24));
			if (v->core_major >= 7)
				mmio_write32(mdp + ctl + CTL_FETCH_PIPE_ACTIVE, 0);
		}
		flush = dpu_sspp_flush_bit(v->sspp_id[i]) | dpu_lm_flush_bit(lm) | CTL_FLUSH_MASK_CTL;
		for (at = 0; at < ctl_count && ctls[at] != ctl; at++)
			;
		if (at == ctl_count) {
			ctls[ctl_count] = ctl;
			flushes[ctl_count++] = 0;
		}
		flushes[at] |= flush;
	}
	/* No interface flush: their timing and the link stay as they are. */
	for (unsigned int i = 0; i < ctl_count; i++)
		mmio_write32(mdp + ctls[i] + CTL_FLUSH, flushes[i]);
	/* Video mode latches the flush at the next frame start. */
	if (running) {
		deadline = timer_read_milliseconds() + DPU_FIRMWARE_FETCH_FRAMES_MS;
		while (!(frames = dpu_firmware_frames_advanced(v, mdp, running, start, 2)) &&
		       timer_read_milliseconds() < deadline)
			cpu_relax();
	}
	if (v->fetch && vbif) {
		uint32_t mask = 0;

		for (unsigned int i = 0; i < v->pipe_count; i++)
			if (v->fetch->sspp_mask & BIT(v->sspp_id[i]))
				mask |= BIT(v->fetch->xin[i]);
		mmio_write32(vbif + VBIF_XIN_HALT_CTRL0, mmio_read32(vbif + VBIF_XIN_HALT_CTRL0) | mask);
		/* halted even if it times out: the fetch setup lets them run again */
		dpu_takeover_halted_xins |= mask;
		deadline = timer_read_milliseconds() + DPU_FIRMWARE_FETCH_HALT_MS;
		while ((mmio_read32(vbif + VBIF_XIN_HALT_CTRL1) & mask) != mask) {
			if (timer_read_milliseconds() >= deadline)
				return ETIMEDOUT;
			cpu_relax();
		}
		return 0;
	}
	/*
	 * Without a halt acknowledgement only frames passing on a running
	 * timing engine show the flush took. A command-mode interface latches
	 * it at its next kick, which nothing confirms: not stopped.
	 */
	return running && frames ? 0 : ETIMEDOUT;
}

/* Stops every scanout fetch and confirms the interfaces stopped counting. */
static int dpu_handoff_drain(qcom_dpu *dpu)
{
	uint32_t counts[QCOM_DPU_MAX_PIPES][2] = { 0 };
	uint64_t now, idle, deadline;
	bool active = false;

	for (unsigned int i = 0; i < dpu->variant->pipe_count; i++) {
		qcom_dpu_pipe *pipe = &dpu->pipes[i];

		if (!pipe->bound || pipe->split_owner || pipe->handoff_bound ||
		    (!pipe->mode_on && (!pipe->split_peer || !pipe->split_peer->mode_on)))
			continue;
		dpu_handoff_stop_pipe(pipe);
		active = true;
	}
	if (!active)
		return 0;
	(void)dpu_handoff_sample(dpu, counts);
	idle = timer_read_milliseconds();
	deadline = idle + DPU_HANDOFF_TIMEOUT_MS;
	for (;;) {
		bool changed = dpu_handoff_sample(dpu, counts);

		now = timer_read_milliseconds();
		/* Line counts move every few microseconds while a frame is scanned. */
		if (changed)
			idle = now;
		else if (now - idle >= DPU_HANDOFF_IDLE_MS)
			return 0;
		if (now >= deadline)
			return ETIMEDOUT;
		cpu_relax();
	}
}

/*
 * The next OS connects the MDSS interrupt before it programs the DPU, so
 * nothing may stay enabled or latched once scanout has stopped.
 */
int dpu_handoff_stop(qcom_dpu *dpu)
{
	int r = dpu_handoff_drain(dpu);

	for (unsigned int bank = 1; bank < DPU_IRQ_BANK_COUNT; bank++) {
		const struct dpu_irq_regs *regs = dpu_irq_bank(dpu, bank);

		if (!regs)
			continue;
		dpu_write(dpu, regs->enable, 0);
		dpu_write(dpu, regs->clear, UINT32_MAX);
	}
	return r;
}

bool dpu_irq_handler(unsigned int irq, void *arg)
{
	qcom_dpu *dpu = arg;
	uint32_t status[DPU_IRQ_BANK_COUNT] = { 0 };
	uint64_t underruns[QCOM_DPU_MAX_PIPES] = { 0 };
	display_frame_source ticks[QCOM_DPU_MAX_PIPES] = { DISPLAY_FRAME_NONE };
	bool done[QCOM_DPU_MAX_PIPES] = { false };
	uintn_t flags;
	unsigned int trace;
	bool handled = false;

	if (!dpu)
		return false;
	trace = qcom_display_irq_trace_begin(&dpu->irq_trace_count);
	if (trace)
		dev_dbg(dpu->dev, "dpu-irq %u irq=%u enter clocks=%u", trace, irq,
			 dpu->clocks_on);
	flags = spinlock_lock_irqsave(&dpu->irq_lock);
	for (unsigned int bank = 1; bank < DPU_IRQ_BANK_COUNT; bank++) {
		const struct dpu_irq_regs *regs = dpu_irq_bank(dpu, bank);
		uint32_t raw, enabled;

		if (!regs)
			continue;
		if (trace)
			dev_dbg(dpu->dev, "dpu-irq %u bank=%u read status reg=%#x", trace,
				 bank, regs->status);
		raw = dpu_read(dpu, regs->status);
		if (trace)
			dev_dbg(dpu->dev, "dpu-irq %u bank=%u raw=%#x read enable reg=%#x",
				 trace, bank, raw, regs->enable);
		enabled = dpu_read(dpu, regs->enable);
		status[bank] = raw & enabled;
		if (status[bank]) {
			if (trace)
				dev_dbg(dpu->dev, "dpu-irq %u bank=%u pending=%#x write clear=%#x",
					 trace, bank, status[bank], regs->clear);
			dpu_write(dpu, regs->clear, status[bank]);
			handled = true;
		}
		if (trace)
			dev_dbg(dpu->dev, "dpu-irq %u bank=%u enabled=%#x cleared=%#x", trace,
				 bank, enabled, status[bank]);
	}
	/* The interrupt of a frame-done that a submit cleared finds nothing left; it is still ours. */
	if (!handled && dpu->irq_consumed)
		handled = true;
	dpu->irq_consumed = false;
	for (unsigned int i = 0; i < dpu->variant->pipe_count; i++) {
		qcom_dpu_pipe *pipe = &dpu->pipes[i];
		qcom_dpu_pipe *owner = pipe->split_owner ?: pipe;
		struct dpu_irq frame, vblank, underrun;

		if (!pipe->bound || !pipe->mode_on)
			continue;
		frame = dpu_frame_irq(pipe);
		vblank = dpu_vblank_irq(pipe);
		underrun = dpu_underrun_irq(pipe);
		if (dpu_irq_valid(dpu, underrun) && (status[underrun.bank] & BIT(underrun.bit)))
			underruns[i] = ++pipe->underruns;
		if (dpu_irq_valid(dpu, frame) && (status[frame.bank] & BIT(frame.bit))) {
			pipe->frame_events++;
			if (owner->frame_pending)
				complete(&owner->frame_done);
		}
		if (dpu_irq_valid(dpu, vblank) && (status[vblank.bank] & BIT(vblank.bit)) &&
		    !pipe->split_owner)
			ticks[i] = pipe->video_mode ? DISPLAY_FRAME_VBLANK : DISPLAY_FRAME_TE;
	}
	for (unsigned int i = 0; i < dpu->variant->pipe_count; i++) {
		qcom_dpu_pipe *pipe = &dpu->pipes[i];

		if (pipe->bound && pipe->mode_on && !pipe->split_owner)
			(void)dpu_retire_frame_locked(pipe, &done[i]);
	}
	spinlock_unlock_irqrestore(&dpu->irq_lock, flags);
	/* Frame notifications take the pipeline lock, which precedes irq_lock. */
#ifdef CONFIG_FULL_SELFTEST
	if (dpu->test_irq_notify)
		dpu->test_irq_notify(dpu, dpu->test_irq_data);
#endif
	for (unsigned int i = 0; i < dpu->variant->pipe_count; i++) {
		if (ticks[i] == DISPLAY_FRAME_VBLANK)
			display_crtc_handle_vblank(&dpu->pipes[i].crtc);
		else if (ticks[i] == DISPLAY_FRAME_TE)
			display_crtc_handle_te(&dpu->pipes[i].crtc);
	}
	for (unsigned int i = 0; i < dpu->variant->pipe_count; i++)
		if (done[i])
			dpu_deliver_frame_done(&dpu->pipes[i]);
	/* Underruns can repeat every frame; report counts at powers of two. */
	for (unsigned int i = 0; i < dpu->variant->pipe_count; i++)
		if (underruns[i] && !(underruns[i] & (underruns[i] - 1)))
			dev_warn(dpu->dev, "DPU pipe %u INTF%u underrun, count %" FMT_U64, i,
				 dpu->pipes[i].intf_id, underruns[i]);
	if (trace)
		dev_dbg(dpu->dev, "dpu-irq %u return handled=%u", trace, handled);
	return handled;
}
