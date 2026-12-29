// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2013 Red Hat
 * Author: Rob Clark <robdclark@gmail.com>
 */

#include "msm_ringbuffer.h"
#include "msm_gpu.h"

static uint num_hw_submissions = 8;
MODULE_PARM_DESC(num_hw_submissions, "The max # of jobs to write into ringbuffer (default 8)");
module_param(num_hw_submissions, uint, 0600);

/*
 * The private A540 has one hardware FIFO. Let a waiting LOW entity run
 * ahead of NORMAL for up to 6 ms after 50 ms of starvation, preserving
 * KERNEL and HIGH. Never reorder jobs within an entity.
 */
#define A540_STARVED (50 * NSEC_PER_MSEC)
#define A540_SLICE (6 * NSEC_PER_MSEC)

static const char *a540_yield_name(struct dma_fence *fence)
{
	return "a540-yield";
}

static const struct dma_fence_ops a540_yield_ops = {
	.get_driver_name = a540_yield_name,
	.get_timeline_name = a540_yield_name,
};

/* The ring owns the reference until hrtimer_cancel() has joined us. */
static enum hrtimer_restart a540_yield_expired(struct hrtimer *timer)
{
	struct a540_service *s = container_of(timer, struct a540_service, timer);

	dma_fence_signal(s->gate);
	return HRTIMER_NORESTART;
}

static void a540_end_yield(struct a540_service *s)
{
	if (!s->gate)
		return;
	hrtimer_cancel(&s->timer);
	dma_fence_signal(s->gate);
	dma_fence_put(s->gate);
	s->gate = NULL;
}

/*
 * The ordered submit worker is the only consumer. The LOW runqueue
 * lock excludes removal while examining each head. A dependency may
 * not have been discovered by drm_sched_entity_pop_job() yet. Count
 * only time since DRM could dispatch the job. Request notification
 * outside the lock for a fence that needs software signalling.
 */
static bool a540_low_ready(struct drm_gpu_scheduler *sched, ktime_t cutoff)
{
	struct drm_sched_rq *rq = sched->sched_rq[DRM_SCHED_PRIORITY_LOW];
	struct dma_fence *enable = NULL;
	struct rb_node *rb;
	bool ready = false;

	spin_lock(&rq->lock);
	for (rb = rb_first_cached(&rq->rb_tree_root); rb; rb = rb_next(rb)) {
		struct drm_sched_entity *entity;
		struct drm_sched_job *head;
		struct spsc_node *node;
		struct dma_fence *dep;
		unsigned long index;

		entity = rb_entry(rb, struct drm_sched_entity, rb_tree_node);
		if (READ_ONCE(entity->dependency))
			continue;

		node = spsc_queue_peek(&entity->job_queue);
		if (!node)
			continue;
		head = container_of(node, struct drm_sched_job, queue_node);
		if (ktime_after(head->submit_ts, cutoff))
			continue;

		ready = true;
		xa_for_each(&head->dependencies, index, dep) {
			struct drm_sched_fence *sf;

			/* Match drm_sched_entity_add_dependency_cb(). */
			if (dep->context == entity->fence_context ||
			    dep->context == entity->fence_context + 1)
				continue;

			sf = to_drm_sched_fence(dep);
			if (sf && sf->sched == sched && !READ_ONCE(dep->error) &&
			    !test_bit(DRM_SCHED_FENCE_DONT_PIPELINE, &dep->flags))
				dep = &sf->scheduled;

			if (!dma_fence_test_signaled_flag(dep)) {
				if (!enable && !test_bit(DMA_FENCE_FLAG_ENABLE_SIGNAL_BIT,
							 &dep->flags))
					enable = dma_fence_get(dep);
				ready = false;
				break;
			}
			if (!test_bit(DMA_FENCE_FLAG_TIMESTAMP_BIT, &dep->flags) ||
			    ktime_after(dma_fence_timestamp(dep), cutoff)) {
				ready = false;
				break;
			}
		}
		if (ready)
			break;
	}
	spin_unlock(&rq->lock);

	if (enable) {
		dma_fence_enable_sw_signaling(enable);
		dma_fence_put(enable);
	}
	return ready;
}

static struct dma_fence *a540_prepare(struct a540_service *s,
				      struct drm_sched_job *job)
{
	ktime_t now, cutoff;

	if (!s->enabled || job->s_priority != DRM_SCHED_PRIORITY_NORMAL)
		return NULL;

	if (s->gate) {
		if (!dma_fence_test_signaled_flag(s->gate))
			return dma_fence_get(s->gate);
		a540_end_yield(s);
	}

	now = ktime_get();
	cutoff = ktime_sub_ns(now, A540_STARVED);
	if (ktime_after(s->last, cutoff) || !a540_low_ready(job->sched, cutoff))
		return NULL;

	/*
	 * Use a bounded scheduling dependency, never the LOW job's own
	 * fence. It might be killed or depend on this NORMAL entity.
	 * A vanished candidate must not continuously defer the same job.
	 */
	s->gate = kzalloc_obj(*s->gate, GFP_NOWAIT);
	if (!s->gate) {
		s->last = ktime_get();
		return NULL;
	}

	dma_fence_init(s->gate, &a540_yield_ops, NULL, dma_fence_context_alloc(1), 1);
	hrtimer_setup(&s->timer, a540_yield_expired, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	/* Scanning dependencies and allocating the fence take no slice time. */
	s->last = ktime_get();
	hrtimer_start(&s->timer, ktime_add_ns(s->last, A540_SLICE), HRTIMER_MODE_ABS);
	return dma_fence_get(s->gate);
}

static void a540_dispatched(struct a540_service *s, struct drm_sched_job *job)
{
	if (!s->enabled || job->s_priority != DRM_SCHED_PRIORITY_LOW)
		return;

	s->last = ktime_get();
	/* Do not idle the ring for the remainder of an empty slice. */
	if (s->gate && !a540_low_ready(job->sched, s->last))
		a540_end_yield(s);
}

static struct dma_fence *msm_job_prepare(struct drm_sched_job *job,
					 struct drm_sched_entity *entity)
{
	struct msm_ringbuffer *ring = container_of(job->sched, struct msm_ringbuffer, sched);

	return a540_prepare(&ring->service, job);
}

static struct dma_fence *msm_job_run(struct drm_sched_job *job)
{
	struct msm_gem_submit *submit = to_msm_submit(job);
	struct msm_gpu *gpu = submit->gpu;
	struct drm_device *dev = gpu->dev;
	unsigned nr_cmds = submit->nr_cmds;
	int i, ret;

	a540_dispatched(&submit->ring->service, job);

	/* The scheduler has resolved the wait on this context's entity. */
	if (submit->kgsl_sync_only)
		return dma_fence_get_stub();

	mutex_lock(&dev->gem_lru_mutex);

	for (i = 0; i < submit->nr_bos; i++) {
		struct drm_gem_object *obj = submit->bos[i].obj;

		msm_gem_unpin_active(obj);
	}

	submit->bos_pinned = false;

	mutex_unlock(&dev->gem_lru_mutex);

	/* TODO move submit path over to using a per-ring lock.. */
	mutex_lock(&gpu->lock);

	if (submit->queue->ctx->closed)
		submit->nr_cmds = 0;

	ret = msm_gpu_submit(gpu, submit);

	/*
	 * Recovery reuses nr_cmds. Keep a skipped A540 KGSL job empty
	 * on replay. Its object references are released independently
	 * of nr_cmds and it has no per-command relocations to free.
	 */
	if (!submit->queue->ctx->kgsl)
		submit->nr_cmds = nr_cmds;

	mutex_unlock(&gpu->lock);

	return ret ? ERR_PTR(ret) : dma_fence_get(submit->hw_fence);
}

static void msm_job_free(struct drm_sched_job *job)
{
	struct msm_gem_submit *submit = to_msm_submit(job);

	drm_sched_job_cleanup(job);
	msm_gem_submit_put(submit);
}

static const struct drm_sched_backend_ops msm_sched_ops = {
	.prepare_job = msm_job_prepare,
	.run_job = msm_job_run,
	.free_job = msm_job_free
};

struct msm_ringbuffer *msm_ringbuffer_new(struct msm_gpu *gpu, int id,
		void *memptrs, uint64_t memptrs_iova)
{
	struct drm_sched_init_args args = {
		.ops = &msm_sched_ops,
		.num_rqs = DRM_SCHED_PRIORITY_COUNT,
		.credit_limit = num_hw_submissions,
		.timeout = MAX_SCHEDULE_TIMEOUT,
		.dev = gpu->dev->dev,
	};
	struct msm_ringbuffer *ring;
	char name[32];
	int ret;

	/* We assume everywhere that MSM_GPU_RINGBUFFER_SZ is a power of 2 */
	BUILD_BUG_ON(!is_power_of_2(MSM_GPU_RINGBUFFER_SZ));

	ring = kzalloc_obj(*ring);
	if (!ring) {
		ret = -ENOMEM;
		goto fail;
	}

	ring->gpu = gpu;
	ring->id = id;

	ring->start = msm_gem_kernel_new(gpu->dev, MSM_GPU_RINGBUFFER_SZ,
		check_apriv(gpu, MSM_BO_WC | MSM_BO_GPU_READONLY),
		gpu->vm, &ring->bo, &ring->iova);

	if (IS_ERR(ring->start)) {
		ret = PTR_ERR(ring->start);
		ring->start = NULL;
		goto fail;
	}

	msm_gem_object_set_name(ring->bo, "ring%d", id);
	args.name = to_msm_bo(ring->bo)->name;

	ring->end   = ring->start + (MSM_GPU_RINGBUFFER_SZ >> 2);
	ring->next  = ring->start;
	ring->cur   = ring->start;

	ring->memptrs = memptrs;
	ring->memptrs_iova = memptrs_iova;

	ret = drm_sched_init(&ring->sched, &args);
	if (ret) {
		goto fail;
	}

	INIT_LIST_HEAD(&ring->submits);
	spin_lock_init(&ring->submit_lock);
	spin_lock_init(&ring->preempt_lock);

	snprintf(name, sizeof(name), "gpu-ring-%d", ring->id);

	ring->fctx = msm_fence_context_alloc(gpu->dev, &ring->memptrs->fence, name);

	return ring;

fail:
	msm_ringbuffer_destroy(ring);
	return ERR_PTR(ret);
}

void msm_ringbuffer_destroy(struct msm_ringbuffer *ring)
{
	if (IS_ERR_OR_NULL(ring))
		return;

	if (ring->service.enabled) {
		drm_sched_wqueue_stop(&ring->sched);
		a540_end_yield(&ring->service);
	}
	drm_sched_fini(&ring->sched);

	msm_fence_context_free(ring->fctx);

	msm_gem_kernel_put(ring->bo, ring->gpu->vm);

	kfree(ring);
}
