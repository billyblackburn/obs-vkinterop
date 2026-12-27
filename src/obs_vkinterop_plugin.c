/*
 * obs_vkinterop_plugin.c — Zero-copy Vulkan DMA-BUF input source for OBS Studio.
 *
 * Features:
 *   - Multi-source named channels ($HOME/.cache/obs-vkinterop/<channel>.sock)
 *     plus optional custom / @abstract socket override.
 *   - One-time DMA-BUF texture import via gs_texture_create_from_dmabuf() on
 *     the OBS graphics thread (zero per-frame allocations, zero CPU pixel copy).
 *   - Optional explicit GPU-to-GPU synchronization via Linux DRM syncobj
 *     timeline semaphores (vkinterop OPAQUE_FD timeline semaphore -> OBS 31+
 *     gs_sync_create_from_syncobj_timeline_point() + gs_sync_wait()), with
 *     automatic fallback to implicit DMA-BUF sync.
 */
#define _GNU_SOURCE
#include "obs_vkinterop_proto.h"

#include <obs-module.h>
#include <graphics/graphics.h>
#include <util/bmem.h>

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

OBS_DECLARE_MODULE()

#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 31
#  define OBS_VKINTEROP_HAVE_GS_SYNC 1
#else
#  define OBS_VKINTEROP_HAVE_GS_SYNC 0
#endif

#define PROP_CHANNEL "channel"
#define PROP_FLIP_Y "flip_y"
#define PROP_EXPLICIT_SYNC "explicit_sync"
#define PROP_CUSTOM_SOCKET "socket_path"

static bool g_obs_has_explicit_sync = false;

struct vkinterop_obs_source {
    obs_source_t *source;

    char *channel;
    char *socket_path;
    bool flip_y;
    bool allow_explicit_sync;

    int listen_fd;
    int client_fd;

    /* Pending DMA-BUF + optional syncobj config waiting for the graphics thread. */
    bool has_pending_config;
    obs_vkinterop_msg_t pending_config;
    int pending_fds[OBS_VKINTEROP_MAX_SLOTS];
    int pending_syncobj_fd;

    /* Active imported OBS GPU textures and optional DRM syncobj timeline fd. */
    gs_texture_t *textures[OBS_VKINTEROP_MAX_SLOTS];
    uint32_t num_slots;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    int syncobj_fd;
    bool sync_fallback_logged;

    int32_t active_slot;
    uint64_t active_sync_point;
    uint64_t last_waited_sync_point;
    uint64_t frames_received;
    uint64_t explicit_sync_waits;
    bool need_destroy_textures;
};

static enum gs_color_format drm_to_gs_format(uint32_t drm_format) {
    switch (drm_format) {
        case OBS_VKINTEROP_DRM_FORMAT_ABGR8888:
        case OBS_VKINTEROP_DRM_FORMAT_XBGR8888:
            return GS_RGBA;
        case OBS_VKINTEROP_DRM_FORMAT_ARGB8888:
            return GS_BGRA;
        case OBS_VKINTEROP_DRM_FORMAT_XRGB8888:
            return GS_BGRX;
        default:
            return GS_UNKNOWN;
    }
}

static void clear_pending_fds(struct vkinterop_obs_source *ctx) {
    for (uint32_t i = 0; i < OBS_VKINTEROP_MAX_SLOTS; ++i) {
        if (ctx->pending_fds[i] >= 0) {
            close(ctx->pending_fds[i]);
            ctx->pending_fds[i] = -1;
        }
    }
    if (ctx->pending_syncobj_fd >= 0) {
        close(ctx->pending_syncobj_fd);
        ctx->pending_syncobj_fd = -1;
    }
    ctx->has_pending_config = false;
}

static void destroy_textures_on_graphics(struct vkinterop_obs_source *ctx) {
    for (uint32_t i = 0; i < OBS_VKINTEROP_MAX_SLOTS; ++i) {
        if (ctx->textures[i]) {
            gs_texture_destroy(ctx->textures[i]);
            ctx->textures[i] = NULL;
        }
    }
    if (ctx->syncobj_fd >= 0) {
        close(ctx->syncobj_fd);
        ctx->syncobj_fd = -1;
    }
    ctx->num_slots = 0;
    ctx->active_slot = -1;
    ctx->active_sync_point = 0;
    ctx->last_waited_sync_point = 0;
    ctx->need_destroy_textures = false;
}

static void close_client(struct vkinterop_obs_source *ctx) {
    if (ctx->client_fd >= 0) {
        close(ctx->client_fd);
        ctx->client_fd = -1;
        blog(LOG_INFO,
             "[obs-vkinterop][%s] producer disconnected (received %llu frames, explicit_sync_waits=%llu)",
             ctx->channel ? ctx->channel : "custom",
             (unsigned long long)ctx->frames_received,
             (unsigned long long)ctx->explicit_sync_waits);
    }
    clear_pending_fds(ctx);
    ctx->active_slot = -1;
    ctx->active_sync_point = 0;
    ctx->last_waited_sync_point = 0;
    ctx->need_destroy_textures = true;
}

static void close_listener(struct vkinterop_obs_source *ctx) {
    if (ctx->listen_fd >= 0) {
        close(ctx->listen_fd);
        ctx->listen_fd = -1;
    }
    if (ctx->socket_path && ctx->socket_path[0] != '\0' && ctx->socket_path[0] != '@') {
        unlink(ctx->socket_path);
    }
}

static bool open_listener(struct vkinterop_obs_source *ctx, const char *channel, const char *custom_path) {
    close_client(ctx);
    close_listener(ctx);

    char resolved_path[108];
    char safe_channel[OBS_VKINTEROP_CHANNEL_MAX_LEN + 1];
    const char *path = NULL;
    const char *label = NULL;

    if (custom_path && custom_path[0] != '\0') {
        path = custom_path;
        label = "custom";
    } else {
        if (!obs_vkinterop_sanitize_channel(channel, safe_channel, sizeof(safe_channel)) ||
            !obs_vkinterop_channel_socket_path(safe_channel, resolved_path, sizeof(resolved_path))) {
            blog(LOG_ERROR, "[obs-vkinterop] invalid channel name '%s' (use letters, digits, '-', '_', '.')",
                 channel ? channel : "");
            return false;
        }
        path = resolved_path;
        label = safe_channel;
    }

    if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        blog(LOG_ERROR, "[obs-vkinterop] socket path too long: %s", path);
        return false;
    }

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        blog(LOG_ERROR, "[obs-vkinterop] socket(AF_UNIX, SOCK_SEQPACKET) failed: %s", strerror(errno));
        return false;
    }

    struct sockaddr_un addr;
    socklen_t addr_len = obs_vkinterop_fill_sockaddr(&addr, path);

    if (path[0] != '@') {
        unlink(path);
    }
    if (bind(fd, (struct sockaddr *)&addr, addr_len) != 0) {
        blog(LOG_ERROR, "[obs-vkinterop][%s] bind(%s) failed: %s", label, path, strerror(errno));
        close(fd);
        return false;
    }
    if (listen(fd, 4) != 0) {
        blog(LOG_ERROR, "[obs-vkinterop][%s] listen(%s) failed: %s", label, path, strerror(errno));
        close(fd);
        if (path[0] != '@') {
            unlink(path);
        }
        return false;
    }

    ctx->listen_fd = fd;
    bfree(ctx->channel);
    ctx->channel = bstrdup(label);
    bfree(ctx->socket_path);
    ctx->socket_path = bstrdup(path);
    blog(LOG_INFO, "[obs-vkinterop][%s] listening on %s", ctx->channel, ctx->socket_path);
    return true;
}

static void import_pending_config_on_graphics(struct vkinterop_obs_source *ctx) {
    if (!ctx->has_pending_config) {
        return;
    }
    destroy_textures_on_graphics(ctx);

    const obs_vkinterop_msg_t cfg = ctx->pending_config;
    enum gs_color_format gs_fmt = drm_to_gs_format(cfg.drm_format);
    if (gs_fmt == GS_UNKNOWN || cfg.width == 0 || cfg.height == 0 ||
        cfg.num_slots == 0 || cfg.num_slots > OBS_VKINTEROP_MAX_SLOTS) {
        blog(LOG_ERROR, "[obs-vkinterop][%s] invalid DMA-BUF config: %ux%u drm_format=0x%08x slots=%u",
             ctx->channel, cfg.width, cfg.height, cfg.drm_format, cfg.num_slots);
        clear_pending_fds(ctx);
        return;
    }

    bool ok = true;
    for (uint32_t i = 0; i < cfg.num_slots; ++i) {
        int fd = ctx->pending_fds[i];
        uint32_t stride = cfg.strides[i];
        uint32_t offset = cfg.offsets[i];
        uint64_t modifier = cfg.modifiers[i];

        gs_texture_t *tex = gs_texture_create_from_dmabuf(
            cfg.width, cfg.height, cfg.drm_format, gs_fmt,
            1, &fd, &stride, &offset, &modifier);

        /* EGL does not take ownership of the DMA-BUF fd; close it after import. */
        close(ctx->pending_fds[i]);
        ctx->pending_fds[i] = -1;

        if (!tex) {
            blog(LOG_ERROR,
                 "[obs-vkinterop][%s] gs_texture_create_from_dmabuf failed for slot %u "
                 "(%ux%u drm_format=0x%08x stride=%u offset=%u modifier=0x%llx)",
                 ctx->channel, i, cfg.width, cfg.height, cfg.drm_format, stride, offset,
                 (unsigned long long)modifier);
            ok = false;
            break;
        }
        ctx->textures[i] = tex;
    }

    int sync_fd = ctx->pending_syncobj_fd;
    ctx->pending_syncobj_fd = -1;
    clear_pending_fds(ctx);

    if (!ok) {
        if (sync_fd >= 0) {
            close(sync_fd);
        }
        destroy_textures_on_graphics(ctx);
        return;
    }

    ctx->num_slots = cfg.num_slots;
    ctx->width = cfg.width;
    ctx->height = cfg.height;
    ctx->flags = cfg.flags;
    ctx->sync_fallback_logged = false;
    ctx->active_slot = -1;
    ctx->active_sync_point = 0;
    ctx->last_waited_sync_point = 0;
    ctx->frames_received = 0;
    ctx->explicit_sync_waits = 0;

    if (sync_fd >= 0) {
        if (g_obs_has_explicit_sync && ctx->allow_explicit_sync) {
            ctx->syncobj_fd = sync_fd;
        } else {
            close(sync_fd);
        }
    }

    blog(LOG_INFO,
         "[obs-vkinterop][%s] imported %u zero-copy DMA-BUF slot(s): %ux%u drm_format=0x%08x "
         "stride=%u modifier=0x%llx sync=%s",
         ctx->channel, ctx->num_slots, ctx->width, ctx->height, cfg.drm_format,
         cfg.strides[0], (unsigned long long)cfg.modifiers[0],
         ctx->syncobj_fd >= 0 ? "explicit-drm-syncobj" : "implicit-dmabuf");
}

static void poll_socket(struct vkinterop_obs_source *ctx) {
    if (ctx->listen_fd >= 0) {
        for (;;) {
            int accepted = accept4(ctx->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (accepted < 0) {
                break;
            }
            if (ctx->client_fd >= 0) {
                blog(LOG_INFO, "[obs-vkinterop][%s] replacing previous producer connection", ctx->channel);
                close_client(ctx);
            }
            ctx->client_fd = accepted;
            ctx->frames_received = 0;
            ctx->explicit_sync_waits = 0;
            blog(LOG_INFO, "[obs-vkinterop][%s] producer connected", ctx->channel);
        }
    }

    if (ctx->client_fd < 0) {
        return;
    }

    /* Drain all queued messages so OBS always renders the newest GPU frame. */
    for (int iter = 0; iter < 64; ++iter) {
        obs_vkinterop_msg_t msg;
        int fds[OBS_VKINTEROP_MAX_FDS];
        for (uint32_t i = 0; i < OBS_VKINTEROP_MAX_FDS; ++i) {
            fds[i] = -1;
        }
        size_t fd_count = 0;
        int r = obs_vkinterop_recv_msg(ctx->client_fd, &msg, fds, OBS_VKINTEROP_MAX_FDS,
                                     &fd_count, MSG_DONTWAIT);
        if (r == 0) {
            break;
        }
        if (r < 0) {
            close_client(ctx);
            break;
        }

        if (msg.type == OBS_VKINTEROP_MSG_CONFIG) {
            bool has_sync = (msg.flags & OBS_VKINTEROP_FLAG_EXPLICIT_SYNC) != 0;
            size_t expected_fds = (size_t)msg.num_slots + (has_sync ? 1u : 0u);
            if (msg.num_slots == 0 || msg.num_slots > OBS_VKINTEROP_MAX_SLOTS ||
                fd_count != expected_fds) {
                blog(LOG_ERROR, "[obs-vkinterop][%s] CONFIG slot/fd mismatch (slots=%u expected_fds=%zu got=%zu)",
                     ctx->channel, msg.num_slots, expected_fds, fd_count);
                for (size_t i = 0; i < fd_count; ++i) {
                    close(fds[i]);
                }
                close_client(ctx);
                break;
            }
            clear_pending_fds(ctx);
            ctx->pending_config = msg;
            for (uint32_t i = 0; i < msg.num_slots; ++i) {
                ctx->pending_fds[i] = fds[i];
            }
            if (has_sync) {
                ctx->pending_syncobj_fd = fds[msg.num_slots];
            }
            ctx->has_pending_config = true;
            ctx->width = msg.width;
            ctx->height = msg.height;
        } else if (msg.type == OBS_VKINTEROP_MSG_FRAME) {
            for (size_t i = 0; i < fd_count; ++i) {
                close(fds[i]);
            }
            uint32_t max_slots = ctx->has_pending_config ? ctx->pending_config.num_slots : ctx->num_slots;
            if (msg.slot < max_slots) {
                ctx->active_slot = (int32_t)msg.slot;
                ctx->active_sync_point = msg.sync_point;
                ctx->frames_received++;
            }
        } else {
            for (size_t i = 0; i < fd_count; ++i) {
                close(fds[i]);
            }
        }
    }
}

static const char *vkinterop_source_get_name(void *unused) {
    (void)unused;
    return "vkinterop Zero-Copy DMA-BUF";
}

static void vkinterop_source_get_defaults(obs_data_t *settings) {
    obs_data_set_default_string(settings, PROP_CHANNEL, OBS_VKINTEROP_DEFAULT_CHANNEL);
    obs_data_set_default_bool(settings, PROP_FLIP_Y, false);
    obs_data_set_default_bool(settings, PROP_EXPLICIT_SYNC, true);
    obs_data_set_default_string(settings, PROP_CUSTOM_SOCKET, "");
}

static obs_properties_t *vkinterop_source_get_properties(void *data) {
    (void)data;
    obs_properties_t *props = obs_properties_create();
    obs_properties_add_text(props, PROP_CHANNEL, "Channel Name", OBS_TEXT_DEFAULT);
    obs_properties_add_bool(props, PROP_EXPLICIT_SYNC, "Explicit GPU Sync (DRM syncobj)");
    obs_properties_add_bool(props, PROP_FLIP_Y, "Flip Vertically");
    obs_properties_add_text(props, PROP_CUSTOM_SOCKET, "Custom Socket Path (optional)", OBS_TEXT_DEFAULT);
    return props;
}

static void vkinterop_source_update(void *data, obs_data_t *settings) {
    struct vkinterop_obs_source *ctx = (struct vkinterop_obs_source *)data;
    const char *channel = obs_data_get_string(settings, PROP_CHANNEL);
    const char *custom_path = obs_data_get_string(settings, PROP_CUSTOM_SOCKET);
    ctx->flip_y = obs_data_get_bool(settings, PROP_FLIP_Y);
    ctx->allow_explicit_sync = obs_data_get_bool(settings, PROP_EXPLICIT_SYNC);

    char target_path[108];
    const char *wanted_path = custom_path;
    if (!custom_path || custom_path[0] == '\0') {
        if (!obs_vkinterop_channel_socket_path(channel, target_path, sizeof(target_path))) {
            blog(LOG_ERROR, "[obs-vkinterop] invalid channel name '%s'", channel ? channel : "");
            return;
        }
        wanted_path = target_path;
    }

    if (!ctx->socket_path || strcmp(ctx->socket_path, wanted_path) != 0 || ctx->listen_fd < 0) {
        open_listener(ctx, channel, custom_path);
    }
}

static void *vkinterop_source_create(obs_data_t *settings, obs_source_t *source) {
    struct vkinterop_obs_source *ctx = (struct vkinterop_obs_source *)bzalloc(sizeof(*ctx));
    ctx->source = source;
    ctx->listen_fd = -1;
    ctx->client_fd = -1;
    ctx->pending_syncobj_fd = -1;
    ctx->syncobj_fd = -1;
    ctx->active_slot = -1;
    ctx->allow_explicit_sync = true;
    for (uint32_t i = 0; i < OBS_VKINTEROP_MAX_SLOTS; ++i) {
        ctx->pending_fds[i] = -1;
    }
    vkinterop_source_update(ctx, settings);
    return ctx;
}

static void vkinterop_source_destroy(void *data) {
    struct vkinterop_obs_source *ctx = (struct vkinterop_obs_source *)data;
    if (!ctx) {
        return;
    }
    close_client(ctx);
    close_listener(ctx);

    obs_enter_graphics();
    destroy_textures_on_graphics(ctx);
    obs_leave_graphics();

    bfree(ctx->channel);
    bfree(ctx->socket_path);
    bfree(ctx);
}

static uint32_t vkinterop_source_get_width(void *data) {
    struct vkinterop_obs_source *ctx = (struct vkinterop_obs_source *)data;
    return ctx->width;
}

static uint32_t vkinterop_source_get_height(void *data) {
    struct vkinterop_obs_source *ctx = (struct vkinterop_obs_source *)data;
    return ctx->height;
}

static void vkinterop_source_video_tick(void *data, float seconds) {
    (void)seconds;
    struct vkinterop_obs_source *ctx = (struct vkinterop_obs_source *)data;
    poll_socket(ctx);

    if (ctx->need_destroy_textures || ctx->has_pending_config) {
        obs_enter_graphics();
        if (ctx->need_destroy_textures) {
            destroy_textures_on_graphics(ctx);
        }
        if (ctx->has_pending_config) {
            import_pending_config_on_graphics(ctx);
        }
        obs_leave_graphics();
    }
}

static void vkinterop_source_video_render(void *data, gs_effect_t *effect) {
    (void)effect;
    struct vkinterop_obs_source *ctx = (struct vkinterop_obs_source *)data;

    if (ctx->active_slot < 0 || (uint32_t)ctx->active_slot >= ctx->num_slots) {
        return;
    }

    gs_texture_t *tex = ctx->textures[ctx->active_slot];
    if (!tex) {
        return;
    }

#if OBS_VKINTEROP_HAVE_GS_SYNC
    if (ctx->syncobj_fd >= 0 && ctx->allow_explicit_sync &&
        ctx->active_sync_point > 0 && ctx->active_sync_point > ctx->last_waited_sync_point) {
        gs_sync_t *sync = gs_sync_create_from_syncobj_timeline_point(ctx->syncobj_fd, ctx->active_sync_point);
        if (sync) {
            if (gs_sync_wait(sync)) {
                ctx->last_waited_sync_point = ctx->active_sync_point;
                ctx->explicit_sync_waits++;
            } else if (!ctx->sync_fallback_logged) {
                blog(LOG_WARNING, "[obs-vkinterop][%s] gs_sync_wait failed; continuing with implicit sync",
                     ctx->channel);
                ctx->sync_fallback_logged = true;
            }
            gs_sync_destroy(sync);
        } else if (!ctx->sync_fallback_logged) {
            blog(LOG_WARNING,
                 "[obs-vkinterop][%s] gs_sync_create_from_syncobj_timeline_point returned NULL "
                 "(point=%llu); falling back to implicit DMA-BUF sync",
                 ctx->channel, (unsigned long long)ctx->active_sync_point);
            ctx->sync_fallback_logged = true;
        }
    }
#endif

    bool flip = ctx->flip_y ^ ((ctx->flags & OBS_VKINTEROP_FLAG_FLIP_Y) != 0);
    obs_source_draw(tex, 0, 0, 0, 0, flip);
}

static struct obs_source_info vkinterop_source_info = {
    .id = "vkinterop_dmabuf_source",
    .type = OBS_SOURCE_TYPE_INPUT,
    .output_flags = OBS_SOURCE_VIDEO,
    .get_name = vkinterop_source_get_name,
    .create = vkinterop_source_create,
    .destroy = vkinterop_source_destroy,
    .get_width = vkinterop_source_get_width,
    .get_height = vkinterop_source_get_height,
    .get_defaults = vkinterop_source_get_defaults,
    .get_properties = vkinterop_source_get_properties,
    .update = vkinterop_source_update,
    .video_tick = vkinterop_source_video_tick,
    .video_render = vkinterop_source_video_render,
};

bool obs_module_load(void) {
    enum gs_dmabuf_flags dmabuf_flags = GS_DMABUF_FLAG_NONE;
    uint32_t *formats = NULL;
    size_t n_formats = 0;

    obs_enter_graphics();
    bool has_dmabuf = gs_query_dmabuf_capabilities(&dmabuf_flags, &formats, &n_formats);
#if OBS_VKINTEROP_HAVE_GS_SYNC
    g_obs_has_explicit_sync = gs_query_sync_capabilities();
#else
    g_obs_has_explicit_sync = false;
#endif
    obs_leave_graphics();
    if (formats) {
        bfree(formats);
    }

    if (!has_dmabuf) {
        blog(LOG_WARNING, "[obs-vkinterop] EGL DMA-BUF import unavailable on this OBS graphics context");
    } else {
        blog(LOG_INFO,
             "[obs-vkinterop] loaded (EGL DMA-BUF ready: %zu formats, flags=0x%x, explicit_sync=%s)",
             n_formats, (unsigned)dmabuf_flags, g_obs_has_explicit_sync ? "yes" : "no");
    }

    obs_register_source(&vkinterop_source_info);
    return true;
}

const char *obs_module_name(void) {
    return "vkinterop Zero-Copy DMA-BUF Source";
}

const char *obs_module_description(void) {
    return "Multi-channel zero-copy Vulkan DMA-BUF texture receiver with explicit GPU sync";
}
