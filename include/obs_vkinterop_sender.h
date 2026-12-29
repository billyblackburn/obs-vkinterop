/*
 * obs_vkinterop_sender.h — C API for pushing frames into obs-vkinterop.
 *
 * Two modes:
 *   - vkinterop_obs_sender_create_channel() / send_rgba(): standalone sender that
 *     own a Vulkan device and copies host RGBA8 bytes into its own DMA-BUF slots.
 *   - vkinterop_obs_sender_connect_external() / send_external(): zero-copy path for
 *     producers that already render into exported DMA-BUF images (e.g. pahoe.Image).
 *     The caller owns the slot images and submits GPU work that signals the exported
 *     timeline semaphore before calling send_external(slot, sync_point).
 */
#ifndef OBS_VKINTEROP_SENDER_H
#define OBS_VKINTEROP_SENDER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vkinterop_obs_sender vkinterop_obs_sender_t;

typedef struct vkinterop_obs_external_slot {
    int fd;              /* borrowed DMA-BUF fd (duplicated by SCM_RIGHTS; caller keeps ownership) */
    uint32_t stride;     /* row pitch in bytes */
    uint32_t offset;     /* plane byte offset (usually 0) */
    uint64_t modifier;   /* DRM format modifier (0 = DRM_FORMAT_MOD_LINEAR) */
} vkinterop_obs_external_slot_t;

const char *vkinterop_obs_sender_last_error(void);

vkinterop_obs_sender_t *vkinterop_obs_sender_create_channel(uint32_t width,
                                                           uint32_t height,
                                                           const char *channel,
                                                           const char *custom_socket_path,
                                                           double wait_seconds);
vkinterop_obs_sender_t *vkinterop_obs_sender_create(uint32_t width,
                                                   uint32_t height,
                                                   const char *socket_path,
                                                   double wait_seconds);
void vkinterop_obs_sender_destroy(vkinterop_obs_sender_t *sender);
int vkinterop_obs_sender_is_explicit_sync(const vkinterop_obs_sender_t *sender);
int vkinterop_obs_sender_send_rgba(vkinterop_obs_sender_t *sender,
                                  const void *rgba_bytes,
                                  size_t byte_len);

/*
 * Connect using caller-owned external DMA-BUF slots (no host copy, no sender
 * Vulkan device). `drm_format` is an OBS_VKINTEROP_DRM_FORMAT_* fourcc;
 * `syncobj_fd` is an optional exported timeline semaphore fd (or -1 for implicit
 * DMA-BUF sync). Returns NULL on error and sets last_error().
 */
vkinterop_obs_sender_t *vkinterop_obs_sender_connect_external(uint32_t width,
                                                            uint32_t height,
                                                            uint32_t drm_format,
                                                            uint32_t num_slots,
                                                            const vkinterop_obs_external_slot_t *slots,
                                                            int syncobj_fd,
                                                            const char *channel,
                                                            const char *custom_socket_path,
                                                            double wait_seconds);

/*
 * Notify OBS that `slot` contains a newly rendered frame. With explicit sync,
 * `sync_point` must be the monotonic timeline value (>= 1) signaled by the
 * producer's GPU submission for this frame; without explicit sync pass 0.
 */
int vkinterop_obs_sender_send_external(vkinterop_obs_sender_t *sender,
                                      uint32_t slot,
                                      uint64_t sync_point);

#ifdef __cplusplus
}
#endif

#endif /* OBS_VKINTEROP_SENDER_H */
