/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef A540_KGSL_H
#define A540_KGSL_H

struct msm_context;
struct msm_drm_private;
struct msm_gem_submit;

#ifdef CONFIG_DRM_MSM_A540_KGSL
extern const struct file_operations a540_ion_fops;
bool a540_kgsl_render_allowed(struct msm_context *ctx);
int a540_kgsl_register(struct msm_drm_private *priv);
void a540_kgsl_unregister(struct msm_drm_private *priv);
void a540_kgsl_close(struct msm_context *ctx);
void a540_kgsl_drain(struct msm_context *ctx);
void a540_kgsl_reset(struct msm_context *ctx, u32 id);
void a540_kgsl_timestamp(struct msm_gem_submit *submit, bool end);
void a540_kgsl_put_objects(struct msm_gem_submit *submit);
#else
static inline bool a540_kgsl_render_allowed(struct msm_context *ctx) { return false; }
static inline int a540_kgsl_register(struct msm_drm_private *priv) { return 0; }
static inline void a540_kgsl_unregister(struct msm_drm_private *priv) {}
static inline void a540_kgsl_close(struct msm_context *ctx) {}
static inline void a540_kgsl_drain(struct msm_context *ctx) {}
static inline void a540_kgsl_reset(struct msm_context *ctx, u32 id) {}
static inline void a540_kgsl_timestamp(struct msm_gem_submit *submit, bool end) {}
static inline void a540_kgsl_put_objects(struct msm_gem_submit *submit) {}
#endif
#endif
