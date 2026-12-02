/* SPDX-License-Identifier: MIT */

#ifndef _DRM_GPU_SCHEDULER_INTERNAL_H_
#define _DRM_GPU_SCHEDULER_INTERNAL_H_

#include <drm/gpu_scheduler.h>

/**
 * drm_sched_entity_can_skip_dependency() - Check if a dependency can be skipped.
 * @entity: entity the dependency will be waited on
 * @fence: fence representing the dependency
 *
 * Returns true if the dependency can be skipped, false if it can't.
 */
static inline bool
drm_sched_entity_can_skip_dependency(struct drm_sched_entity *entity,
				     struct dma_fence *fence)
{
	/* Scheduled and finished fences from the same entity are ordered. */
	return fence->context == entity->fence_context ||
	       fence->context == entity->fence_context + 1;
}

#endif
