/*
 * vkinterop_obs_sender.c — Tiny C11 shared library allowing Python / C / C++
 * apps (such as pahoehoe) to push RGBA8 frames into obs-vkinterop over Linux
 * DMA-BUF + optional DRM syncobj explicit GPU sync.
 */
#include "obs_vkinterop_proto.h"
#include "obs_vkinterop_sender.h"

#include <vkinterop.h>
#include <vulkan/vulkan.h>

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define NUM_SLOTS 2u

#if defined(__GNUC__) || defined(__clang__)
#  define SENDER_API __attribute__((visibility("default")))
#else
#  define SENDER_API
#endif

static _Thread_local char g_err[512] = "";

static void set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof(g_err), fmt, ap);
    va_end(ap);
}

struct vkinterop_obs_sender {
    uint32_t width;
    uint32_t height;
    size_t frame_bytes;
    uint64_t frame_id;
    bool explicit_sync;

    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    vkinterop_device_t *share;

    vkinterop_image_t slots[NUM_SLOTS];
    vkinterop_semaphore_t timeline_sem;

    VkBuffer staging_buf[NUM_SLOTS];
    VkDeviceMemory staging_mem[NUM_SLOTS];
    void *staging_mapped[NUM_SLOTS];

    VkCommandPool cmd_pool;
    VkCommandBuffer cmds[NUM_SLOTS];
    VkFence fences[NUM_SLOTS];

    int sock_fd;

    /* External DMA-BUF mode (caller owns slots and GPU submission). */
    bool external;
    uint32_t num_slots;
    uint64_t last_sync_point;
};

SENDER_API const char *vkinterop_obs_sender_last_error(void) {
    return g_err;
}

static bool device_has_ext(VkPhysicalDevice phys, const char *name) {
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(phys, NULL, &count, NULL) != VK_SUCCESS || count == 0) {
        return false;
    }
    VkExtensionProperties *props = (VkExtensionProperties *)calloc(count, sizeof(*props));
    if (!props) {
        return false;
    }
    bool found = false;
    if (vkEnumerateDeviceExtensionProperties(phys, NULL, &count, props) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i) {
            if (strcmp(props[i].extensionName, name) == 0) {
                found = true;
                break;
            }
        }
    }
    free(props);
    return found;
}

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *mp,
                              uint32_t bits,
                              VkMemoryPropertyFlags req,
                              VkMemoryPropertyFlags pref) {
    uint32_t fallback = UINT32_MAX;
    for (uint32_t i = 0; i < mp->memoryTypeCount; ++i) {
        if ((bits & (1u << i)) == 0) {
            continue;
        }
        VkMemoryPropertyFlags f = mp->memoryTypes[i].propertyFlags;
        if ((f & req) == req) {
            if ((f & pref) == pref) {
                return i;
            }
            if (fallback == UINT32_MAX) {
                fallback = i;
            }
        }
    }
    return fallback;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int connect_socket(const char *path, double wait_seconds) {
    double deadline = now_s() + wait_seconds;
    for (;;) {
        int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            set_err("socket() failed: %s", strerror(errno));
            return -1;
        }
        struct sockaddr_un addr;
        socklen_t len = obs_vkinterop_fill_sockaddr(&addr, path);
        if (connect(fd, (struct sockaddr *)&addr, len) == 0) {
            return fd;
        }
        int err = errno;
        close(fd);
        if (wait_seconds <= 0.0 || now_s() >= deadline) {
            set_err("connect(%s) failed: %s", path, strerror(err));
            return -1;
        }
        struct timespec req = {.tv_sec = 0, .tv_nsec = 100000000L};
        nanosleep(&req, NULL);
    }
}

SENDER_API void vkinterop_obs_sender_destroy(vkinterop_obs_sender_t *s) {
    if (!s) {
        return;
    }
    if (s->sock_fd >= 0) {
        close(s->sock_fd);
    }
    if (s->device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(s->device);
        for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
            if (s->fences[i] != VK_NULL_HANDLE) vkDestroyFence(s->device, s->fences[i], NULL);
            if (s->staging_mapped[i] && s->staging_mem[i] != VK_NULL_HANDLE) {
                vkUnmapMemory(s->device, s->staging_mem[i]);
            }
            if (s->staging_buf[i] != VK_NULL_HANDLE) vkDestroyBuffer(s->device, s->staging_buf[i], NULL);
            if (s->staging_mem[i] != VK_NULL_HANDLE) vkFreeMemory(s->device, s->staging_mem[i], NULL);
        }
        if (s->cmd_pool != VK_NULL_HANDLE) vkDestroyCommandPool(s->device, s->cmd_pool, NULL);
    }
    if (s->share) {
        if (s->timeline_sem.semaphore != VK_NULL_HANDLE) {
            vkinterop_semaphore_destroy(s->share, &s->timeline_sem);
        }
        for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
            if (s->slots[i].image != VK_NULL_HANDLE || s->slots[i].memory != VK_NULL_HANDLE) {
                vkinterop_image_destroy(s->share, &s->slots[i]);
            }
        }
        vkinterop_device_destroy(s->share);
    }
    if (s->device != VK_NULL_HANDLE) vkDestroyDevice(s->device, NULL);
    if (s->instance != VK_NULL_HANDLE) vkDestroyInstance(s->instance, NULL);
    free(s);
}

SENDER_API vkinterop_obs_sender_t *vkinterop_obs_sender_create_channel(uint32_t width,
                                                                   uint32_t height,
                                                                   const char *channel,
                                                                   const char *custom_socket_path,
                                                                   double wait_seconds) {
    g_err[0] = '\0';
    if (width == 0 || height == 0) {
        set_err("width and height must be non-zero");
        return NULL;
    }

    char resolved[108];
    const char *socket_path = custom_socket_path;
    if (!socket_path || socket_path[0] == '\0') {
        if (!obs_vkinterop_channel_socket_path(channel, resolved, sizeof(resolved))) {
            set_err("invalid channel name '%s'", channel ? channel : "");
            return NULL;
        }
        socket_path = resolved;
    }

    vkinterop_obs_sender_t *s = (vkinterop_obs_sender_t *)calloc(1, sizeof(*s));
    if (!s) {
        set_err("out of host memory");
        return NULL;
    }
    s->width = width;
    s->height = height;
    s->frame_bytes = (size_t)width * (size_t)height * 4u;
    s->sock_fd = -1;

    int send_fds[OBS_VKINTEROP_MAX_FDS];
    for (uint32_t i = 0; i < OBS_VKINTEROP_MAX_FDS; ++i) {
        send_fds[i] = -1;
    }
    size_t send_fd_count = 0;

    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vkinterop-obs-sender",
        .pEngineName = "vkinterop",
        .apiVersion = VK_API_VERSION_1_2,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
    };
    if (vkCreateInstance(&ici, NULL, &s->instance) != VK_SUCCESS) {
        set_err("vkCreateInstance failed");
        goto fail;
    }

    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(s->instance, &count, NULL) != VK_SUCCESS || count == 0) {
        set_err("no Vulkan physical devices found");
        goto fail;
    }
    VkPhysicalDevice *devs = (VkPhysicalDevice *)calloc(count, sizeof(*devs));
    vkEnumeratePhysicalDevices(s->instance, &count, devs);
    s->queue_family = UINT32_MAX;
    for (uint32_t i = 0; i < count && s->phys == VK_NULL_HANDLE; ++i) {
        uint32_t qcount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcount, NULL);
        VkQueueFamilyProperties *qprops = (VkQueueFamilyProperties *)calloc(qcount, sizeof(*qprops));
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcount, qprops);
        for (uint32_t q = 0; q < qcount; ++q) {
            if ((qprops[q].queueFlags & (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) != 0) {
                s->phys = devs[i];
                s->queue_family = q;
                break;
            }
        }
        free(qprops);
    }
    free(devs);
    if (s->phys == VK_NULL_HANDLE) {
        set_err("no usable Vulkan queue family found");
        goto fail;
    }

    const char *wanted[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    };
    const char *enabled[4];
    uint32_t ext_count = 0;
    for (size_t i = 0; i < 4; ++i) {
        if (device_has_ext(s->phys, wanted[i])) {
            enabled[ext_count++] = wanted[i];
        }
    }

    VkPhysicalDeviceTimelineSemaphoreFeatures tl_supported = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &tl_supported,
    };
    vkGetPhysicalDeviceFeatures2(s->phys, &f2);
    VkPhysicalDeviceTimelineSemaphoreFeatures tl_enable = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = tl_supported.timelineSemaphore,
    };

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = s->queue_family,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = tl_supported.timelineSemaphore ? &tl_enable : NULL,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = ext_count,
        .ppEnabledExtensionNames = enabled,
    };
    if (vkCreateDevice(s->phys, &dci, NULL, &s->device) != VK_SUCCESS) {
        set_err("vkCreateDevice failed");
        goto fail;
    }
    vkGetDeviceQueue(s->device, s->queue_family, 0, &s->queue);

    if (vkinterop_device_create(s->instance, s->phys, s->device, &s->share) != VK_SUCCESS) {
        set_err("vkinterop_device_create failed: %s", vkinterop_last_error());
        goto fail;
    }

    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    uint64_t mod = VKINTEROP_DRM_MODIFIER_LINEAR;
    VkImageTiling tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    if (vkinterop_find_drm_modifier(s->share, VK_FORMAT_R8G8B8A8_UNORM, usage, VKINTEROP_HANDLE_DMA_BUF,
                                  VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, VK_TRUE, &mod) != VK_SUCCESS) {
        tiling = VK_IMAGE_TILING_LINEAR;
        mod = 0;
    }
    vkinterop_image_info_t info = {
        .width = width,
        .height = height,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .usage = usage,
        .tiling = tiling,
        .drm_modifier = tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT ? mod : 0,
        .handle_type = VKINTEROP_HANDLE_DMA_BUF,
        .memory_type_index = VKINTEROP_INVALID_MEMORY_TYPE,
        .flags = 0,
    };
    for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
        if (vkinterop_export_image(s->share, &info, &s->slots[i], &send_fds[i]) != VK_SUCCESS) {
            set_err("vkinterop_export_image[%u] failed: %s", i, vkinterop_last_error());
            goto fail;
        }
    }
    send_fd_count = NUM_SLOTS;

    /* Export a timeline semaphore (Linux DRM syncobj fd) for explicit GPU sync when available. */
    vkinterop_caps_t caps = {0};
    if (vkinterop_device_caps(s->share, &caps) == VK_SUCCESS &&
        caps.semaphore_opaque_fd_export && caps.timeline_semaphore) {
        vkinterop_semaphore_info_t sem_info = {
            .handle_type = VKINTEROP_HANDLE_OPAQUE_FD,
            .timeline = VK_TRUE,
            .initial_value = 0,
        };
        int sem_fd = -1;
        if (vkinterop_export_semaphore(s->share, &sem_info, &s->timeline_sem, &sem_fd) == VK_SUCCESS) {
            send_fds[send_fd_count++] = sem_fd;
            s->explicit_sync = true;
        }
    }

    /* Per-slot persistent host-visible staging buffers for 1-frame pipelining. */
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(s->phys, &mp);
    for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = s->frame_bytes,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        if (vkCreateBuffer(s->device, &bci, NULL, &s->staging_buf[i]) != VK_SUCCESS) {
            set_err("vkCreateBuffer(staging) failed");
            goto fail;
        }
        VkMemoryRequirements reqs;
        vkGetBufferMemoryRequirements(s->device, s->staging_buf[i], &reqs);
        uint32_t mtype = find_mem_type(&mp, reqs.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mtype == UINT32_MAX) {
            set_err("no host-visible memory type for staging buffer");
            goto fail;
        }
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = reqs.size,
            .memoryTypeIndex = mtype,
        };
        if (vkAllocateMemory(s->device, &mai, NULL, &s->staging_mem[i]) != VK_SUCCESS ||
            vkBindBufferMemory(s->device, s->staging_buf[i], s->staging_mem[i], 0) != VK_SUCCESS ||
            vkMapMemory(s->device, s->staging_mem[i], 0, s->frame_bytes, 0, &s->staging_mapped[i]) != VK_SUCCESS) {
            set_err("staging memory alloc/bind/map failed");
            goto fail;
        }
    }

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = s->queue_family,
    };
    if (vkCreateCommandPool(s->device, &cpci, NULL, &s->cmd_pool) != VK_SUCCESS) {
        set_err("vkCreateCommandPool failed");
        goto fail;
    }
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = s->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = NUM_SLOTS,
    };
    if (vkAllocateCommandBuffers(s->device, &cbai, s->cmds) != VK_SUCCESS) {
        set_err("vkAllocateCommandBuffers failed");
        goto fail;
    }
    VkFenceCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
        if (vkCreateFence(s->device, &fci, NULL, &s->fences[i]) != VK_SUCCESS) {
            set_err("vkCreateFence failed");
            goto fail;
        }
    }

    s->sock_fd = connect_socket(socket_path, wait_seconds);
    if (s->sock_fd < 0) {
        goto fail;
    }

    obs_vkinterop_msg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = OBS_VKINTEROP_MAGIC;
    cfg.version = OBS_VKINTEROP_VERSION;
    cfg.type = OBS_VKINTEROP_MSG_CONFIG;
    cfg.flags = s->explicit_sync ? OBS_VKINTEROP_FLAG_EXPLICIT_SYNC : OBS_VKINTEROP_FLAG_NONE;
    cfg.width = width;
    cfg.height = height;
    cfg.drm_format = OBS_VKINTEROP_DRM_FORMAT_ABGR8888;
    cfg.num_slots = NUM_SLOTS;
    for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
        cfg.strides[i] = (uint32_t)s->slots[i].row_pitch;
        cfg.offsets[i] = (uint32_t)s->slots[i].offset;
        cfg.modifiers[i] = s->slots[i].drm_modifier;
    }
    if (obs_vkinterop_send_msg(s->sock_fd, &cfg, send_fds, send_fd_count) != 0) {
        set_err("failed sending CONFIG to OBS: %s", strerror(errno));
        goto fail;
    }
    for (size_t i = 0; i < send_fd_count; ++i) {
        close(send_fds[i]);
        send_fds[i] = -1;
    }
    return s;

fail:
    for (uint32_t i = 0; i < OBS_VKINTEROP_MAX_FDS; ++i) {
        if (send_fds[i] >= 0) close(send_fds[i]);
    }
    vkinterop_obs_sender_destroy(s);
    return NULL;
}

SENDER_API vkinterop_obs_sender_t *vkinterop_obs_sender_create(uint32_t width,
                                                           uint32_t height,
                                                           const char *socket_path,
                                                           double wait_seconds) {
    return vkinterop_obs_sender_create_channel(width, height, OBS_VKINTEROP_DEFAULT_CHANNEL,
                                             socket_path, wait_seconds);
}

SENDER_API int vkinterop_obs_sender_is_explicit_sync(const vkinterop_obs_sender_t *s) {
    return (s && s->explicit_sync) ? 1 : 0;
}

SENDER_API int vkinterop_obs_sender_send_rgba(vkinterop_obs_sender_t *s,
                                            const void *rgba_bytes,
                                            size_t byte_len) {
    if (!s || !rgba_bytes || byte_len < s->frame_bytes) {
        set_err("invalid arguments to vkinterop_obs_sender_send_rgba");
        return -1;
    }

    uint32_t slot = (uint32_t)(s->frame_id % NUM_SLOTS);
    if (vkWaitForFences(s->device, 1, &s->fences[slot], VK_TRUE, 2000000000ULL) != VK_SUCCESS) {
        set_err("vkWaitForFences(slot %u) failed", slot);
        return -1;
    }
    vkResetFences(s->device, 1, &s->fences[slot]);

    memcpy(s->staging_mapped[slot], rgba_bytes, s->frame_bytes);
    VkMappedMemoryRange range = {
        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory = s->staging_mem[slot],
        .offset = 0,
        .size = VK_WHOLE_SIZE,
    };
    vkFlushMappedMemoryRanges(s->device, 1, &range);

    VkCommandBuffer cmd = s->cmds[slot];
    vkResetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cmd, &bi);

    VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier to_dst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s->slots[slot].image,
        .subresourceRange = sub,
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &to_dst);

    VkBufferImageCopy copy = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageOffset = {0, 0, 0},
        .imageExtent = {s->width, s->height, 1},
    };
    vkCmdCopyBufferToImage(cmd, s->staging_buf[slot], s->slots[slot].image,
                           VK_IMAGE_LAYOUT_GENERAL, 1, &copy);

    VkImageMemoryBarrier flush_out = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s->slots[slot].image,
        .subresourceRange = sub,
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &flush_out);
    vkEndCommandBuffer(cmd);

    uint64_t signal_point = s->explicit_sync ? (s->frame_id + 1u) : 0u;
    VkTimelineSemaphoreSubmitInfo tl_submit = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &signal_point,
    };
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = s->explicit_sync ? &tl_submit : NULL,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = s->explicit_sync ? 1u : 0u,
        .pSignalSemaphores = s->explicit_sync ? &s->timeline_sem.semaphore : NULL,
    };
    if (vkQueueSubmit(s->queue, 1, &submit, s->fences[slot]) != VK_SUCCESS) {
        set_err("vkQueueSubmit failed on frame %llu", (unsigned long long)s->frame_id);
        return -1;
    }

    if (!s->explicit_sync) {
        if (vkWaitForFences(s->device, 1, &s->fences[slot], VK_TRUE, 2000000000ULL) != VK_SUCCESS) {
            set_err("vkWaitForFences failed on frame %llu", (unsigned long long)s->frame_id);
            return -1;
        }
    }

    obs_vkinterop_msg_t fmsg;
    memset(&fmsg, 0, sizeof(fmsg));
    fmsg.magic = OBS_VKINTEROP_MAGIC;
    fmsg.version = OBS_VKINTEROP_VERSION;
    fmsg.type = OBS_VKINTEROP_MSG_FRAME;
    fmsg.slot = slot;
    fmsg.frame_id = s->frame_id;
    fmsg.sync_point = signal_point;
    if (obs_vkinterop_send_msg(s->sock_fd, &fmsg, NULL, 0) != 0) {
        set_err("OBS disconnected: %s", strerror(errno));
        return -1;
    }
    s->frame_id++;
    return 0;
}


SENDER_API vkinterop_obs_sender_t *vkinterop_obs_sender_connect_external(uint32_t width,
                                                                        uint32_t height,
                                                                        uint32_t drm_format,
                                                                        uint32_t num_slots,
                                                                        const vkinterop_obs_external_slot_t *slots,
                                                                        int syncobj_fd,
                                                                        const char *channel,
                                                                        const char *custom_socket_path,
                                                                        double wait_seconds) {
    g_err[0] = '\0';
    if (width == 0 || height == 0 || drm_format == 0 ||
        num_slots == 0 || num_slots > OBS_VKINTEROP_MAX_SLOTS || !slots) {
        set_err("invalid external slot configuration");
        return NULL;
    }
    for (uint32_t i = 0; i < num_slots; ++i) {
        if (slots[i].fd < 0 || slots[i].stride == 0) {
            set_err("external slot %u has invalid fd/stride", i);
            return NULL;
        }
    }
    if (syncobj_fd < -1) {
        set_err("invalid syncobj_fd %d", syncobj_fd);
        return NULL;
    }

    char resolved[108];
    const char *socket_path = custom_socket_path;
    if (!socket_path || socket_path[0] == '\0') {
        if (!obs_vkinterop_channel_socket_path(channel, resolved, sizeof(resolved))) {
            set_err("invalid channel name '%s'", channel ? channel : "");
            return NULL;
        }
        socket_path = resolved;
    }

    vkinterop_obs_sender_t *s = (vkinterop_obs_sender_t *)calloc(1, sizeof(*s));
    if (!s) {
        set_err("out of host memory");
        return NULL;
    }
    s->width = width;
    s->height = height;
    s->frame_bytes = (size_t)width * (size_t)height * 4u;
    s->sock_fd = -1;
    s->external = true;
    s->num_slots = num_slots;
    s->explicit_sync = syncobj_fd >= 0;

    int send_fds[OBS_VKINTEROP_MAX_FDS];
    for (uint32_t i = 0; i < OBS_VKINTEROP_MAX_FDS; ++i) {
        send_fds[i] = -1;
    }
    for (uint32_t i = 0; i < num_slots; ++i) {
        send_fds[i] = slots[i].fd;
    }
    size_t send_fd_count = num_slots;
    if (syncobj_fd >= 0) {
        send_fds[send_fd_count++] = syncobj_fd;
    }

    s->sock_fd = connect_socket(socket_path, wait_seconds);
    if (s->sock_fd < 0) {
        vkinterop_obs_sender_destroy(s);
        return NULL;
    }

    obs_vkinterop_msg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = OBS_VKINTEROP_MAGIC;
    cfg.version = OBS_VKINTEROP_VERSION;
    cfg.type = OBS_VKINTEROP_MSG_CONFIG;
    cfg.flags = s->explicit_sync ? OBS_VKINTEROP_FLAG_EXPLICIT_SYNC : OBS_VKINTEROP_FLAG_NONE;
    cfg.width = width;
    cfg.height = height;
    cfg.drm_format = drm_format;
    cfg.num_slots = num_slots;
    for (uint32_t i = 0; i < num_slots; ++i) {
        cfg.strides[i] = slots[i].stride;
        cfg.offsets[i] = slots[i].offset;
        cfg.modifiers[i] = slots[i].modifier;
    }
    if (obs_vkinterop_send_msg(s->sock_fd, &cfg, send_fds, send_fd_count) != 0) {
        set_err("failed sending external CONFIG to OBS: %s", strerror(errno));
        vkinterop_obs_sender_destroy(s);
        return NULL;
    }
    return s;
}

SENDER_API int vkinterop_obs_sender_send_external(vkinterop_obs_sender_t *s,
                                                  uint32_t slot,
                                                  uint64_t sync_point) {
    if (!s || !s->external) {
        set_err("sender is not an external-slot connection");
        return -1;
    }
    if (slot >= s->num_slots) {
        set_err("external slot %u out of range (%u slots)", slot, s->num_slots);
        return -1;
    }
    if (s->explicit_sync) {
        if (sync_point == 0 || sync_point <= s->last_sync_point) {
            set_err("sync_point must increase monotonically above %llu (got %llu)",
                    (unsigned long long)s->last_sync_point, (unsigned long long)sync_point);
            return -1;
        }
    } else {
        sync_point = 0;
    }

    obs_vkinterop_msg_t fmsg;
    memset(&fmsg, 0, sizeof(fmsg));
    fmsg.magic = OBS_VKINTEROP_MAGIC;
    fmsg.version = OBS_VKINTEROP_VERSION;
    fmsg.type = OBS_VKINTEROP_MSG_FRAME;
    fmsg.slot = slot;
    fmsg.frame_id = s->frame_id;
    fmsg.sync_point = sync_point;
    if (obs_vkinterop_send_msg(s->sock_fd, &fmsg, NULL, 0) != 0) {
        set_err("OBS disconnected: %s", strerror(errno));
        return -1;
    }
    s->last_sync_point = sync_point;
    s->frame_id++;
    return 0;
}
