/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DSI_BRIDGE_STATUS_H_
#define _DSI_BRIDGE_STATUS_H_

#include <linux/types.h>

struct drm_bridge;

/* DRM bridge callbacks return void. Check their result on the commit thread. */
#ifdef CONFIG_DRM_MSM_DSI_STAGING
void dsi_bridge_defer_restore(struct drm_bridge *bridge);
bool dsi_bridge_retry_restore(struct drm_bridge *bridge);
bool dsi_bridge_prepare_failed(struct drm_bridge *bridge);
bool dsi_bridge_enable_failed(struct drm_bridge *bridge);
bool dsi_bridge_unblank_pending(struct drm_bridge *bridge, bool request,
				bool complete);
#else
static inline void dsi_bridge_defer_restore(struct drm_bridge *bridge)
{
}

static inline bool dsi_bridge_retry_restore(struct drm_bridge *bridge)
{
	return false;
}

static inline bool dsi_bridge_prepare_failed(struct drm_bridge *bridge)
{
	return false;
}

static inline bool dsi_bridge_enable_failed(struct drm_bridge *bridge)
{
	return false;
}

static inline bool dsi_bridge_unblank_pending(struct drm_bridge *bridge,
					      bool request, bool complete)
{
	return request;
}
#endif

#endif
