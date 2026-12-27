/*
 * vkinterop_obs_demo.c — Animated 60 FPS zero-copy Vulkan DMA-BUF producer for
 * obs-vkinterop with named channels and explicit DRM syncobj GPU synchronization.
 *
 * Allocates two shareable DMA-BUF 2D images via vkinterop_export_image() and an
 * external OPAQUE_FD timeline semaphore via vkinterop_export_semaphore(), renders
 * a GPU compute shader with true alpha transparency directly on the GPU, and
 * streams slot + timeline sync points to OBS with zero CPU pixel copies and
 * zero post-submit CPU stalls.
 */
#include "obs_vkinterop_proto.h"
#include "demo_comp_spv.h"

#include <vkinterop.h>
#include <vulkan/vulkan.h>

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define NUM_SLOTS 2u

static volatile sig_atomic_t g_stop = 0;

static void handle_sigint(int sig) {
    (void)sig;
    g_stop = 1;
}

static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

typedef struct push_params {
    uint32_t width;
    uint32_t height;
    float time;
    uint32_t frame;
} push_params_t;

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

static uint32_t find_memory_type(const VkPhysicalDeviceMemoryProperties *props,
                                 uint32_t bits,
                                 VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < props->memoryTypeCount; ++i) {
        if ((bits & (1u << i)) != 0 && (props->memoryTypes[i].propertyFlags & req) == req) {
            return i;
        }
    }
    for (uint32_t i = 0; i < props->memoryTypeCount; ++i) {
        if ((bits & (1u << i)) != 0) {
            return i;
        }
    }
    return UINT32_MAX;
}

static int connect_obs_socket(const char *path, double wait_seconds) {
    double deadline = now_seconds() + wait_seconds;
    bool printed_wait = false;
    while (!g_stop) {
        int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            fprintf(stderr, "socket() failed: %s\n", strerror(errno));
            return -1;
        }
        struct sockaddr_un addr;
        socklen_t addr_len = obs_vkinterop_fill_sockaddr(&addr, path);
        if (connect(fd, (struct sockaddr *)&addr, addr_len) == 0) {
            return fd;
        }
        int err = errno;
        close(fd);
        if (wait_seconds <= 0.0 || now_seconds() >= deadline) {
            fprintf(stderr, "connect(%s) failed: %s\n", path, strerror(err));
            return -1;
        }
        if (!printed_wait) {
            printf("[info] waiting for OBS source on %s ...\n", path);
            fflush(stdout);
            printed_wait = true;
        }
        struct timespec req = {.tv_sec = 0, .tv_nsec = 200000000L};
        nanosleep(&req, NULL);
    }
    return -1;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--channel NAME] [--socket PATH] [--width W] [--height H] "
            "[--fps FPS] [--seconds SEC] [--wait SEC] [--no-explicit-sync]\n"
            "Defaults: --channel %s --width 1280 --height 720 --fps 60 --seconds 0 --wait 30\n",
            prog, OBS_VKINTEROP_DEFAULT_CHANNEL);
}

int main(int argc, char **argv) {
    const char *channel = OBS_VKINTEROP_DEFAULT_CHANNEL;
    const char *custom_socket = NULL;
    uint32_t width = 1280;
    uint32_t height = 720;
    double target_fps = 60.0;
    double run_seconds = 0.0;
    double wait_seconds = 30.0;
    bool want_explicit_sync = true;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--channel") == 0 && i + 1 < argc) {
            channel = argv[++i];
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            custom_socket = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = (uint32_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = (uint32_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            target_fps = atof(argv[++i]);
        } else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            run_seconds = atof(argv[++i]);
        } else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc) {
            wait_seconds = atof(argv[++i]);
        } else if (strcmp(argv[i], "--no-explicit-sync") == 0) {
            want_explicit_sync = false;
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (width == 0 || height == 0 || target_fps <= 0.0) {
        usage(argv[0]);
        return 2;
    }

    char resolved_socket[108];
    const char *socket_path = custom_socket;
    if (!socket_path || socket_path[0] == '\0') {
        if (!obs_vkinterop_channel_socket_path(channel, resolved_socket, sizeof(resolved_socket))) {
            fprintf(stderr, "invalid channel name: %s\n", channel);
            return 2;
        }
        socket_path = resolved_socket;
    }

    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);
    signal(SIGPIPE, SIG_IGN);

    int rc = 1;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = UINT32_MAX;
    vkinterop_device_t *share = NULL;

    vkinterop_image_t slots[NUM_SLOTS] = {0};
    vkinterop_semaphore_t timeline_sem = {0};
    bool explicit_sync = false;
    int send_fds[OBS_VKINTEROP_MAX_FDS];
    for (uint32_t i = 0; i < OBS_VKINTEROP_MAX_FDS; ++i) {
        send_fds[i] = -1;
    }
    size_t send_fd_count = 0;

    VkImageView slot_views[NUM_SLOTS] = {0};
    VkImage scratch_image = VK_NULL_HANDLE;
    VkDeviceMemory scratch_mem = VK_NULL_HANDLE;
    VkImageView scratch_view = VK_NULL_HANDLE;
    bool direct_storage = false;

    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet dsets[NUM_SLOTS] = {0};
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmds[NUM_SLOTS] = {0};
    VkFence fences[NUM_SLOTS] = {0};
    int sock_fd = -1;

    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vkinterop-obs-demo",
        .pEngineName = "vkinterop",
        .apiVersion = VK_API_VERSION_1_2,
    };
    VkInstanceCreateInfo inst_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
    };
    if (vkCreateInstance(&inst_info, NULL, &instance) != VK_SUCCESS) {
        fprintf(stderr, "vkCreateInstance failed\n");
        goto cleanup;
    }

    uint32_t dev_count = 0;
    if (vkEnumeratePhysicalDevices(instance, &dev_count, NULL) != VK_SUCCESS || dev_count == 0) {
        fprintf(stderr, "no Vulkan physical devices found\n");
        goto cleanup;
    }
    VkPhysicalDevice *devs = (VkPhysicalDevice *)calloc(dev_count, sizeof(*devs));
    vkEnumeratePhysicalDevices(instance, &dev_count, devs);
    for (uint32_t i = 0; i < dev_count; ++i) {
        uint32_t qcount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcount, NULL);
        VkQueueFamilyProperties *qprops = (VkQueueFamilyProperties *)calloc(qcount, sizeof(*qprops));
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcount, qprops);
        for (uint32_t q = 0; q < qcount; ++q) {
            if ((qprops[q].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0) {
                phys = devs[i];
                queue_family = q;
                break;
            }
        }
        free(qprops);
        if (phys != VK_NULL_HANDLE) {
            break;
        }
    }
    free(devs);
    if (phys == VK_NULL_HANDLE) {
        fprintf(stderr, "no compute-capable Vulkan GPU found\n");
        goto cleanup;
    }

    VkPhysicalDeviceProperties dev_props;
    vkGetPhysicalDeviceProperties(phys, &dev_props);
    printf("[info] GPU: %s (Vulkan %u.%u.%u)\n", dev_props.deviceName,
           VK_VERSION_MAJOR(dev_props.apiVersion),
           VK_VERSION_MINOR(dev_props.apiVersion),
           VK_VERSION_PATCH(dev_props.apiVersion));

    const char *wanted_exts[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    };
    const char *enabled_exts[4];
    uint32_t ext_count = 0;
    for (size_t i = 0; i < 4; ++i) {
        if (device_has_ext(phys, wanted_exts[i])) {
            enabled_exts[ext_count++] = wanted_exts[i];
        }
    }

    VkPhysicalDeviceTimelineSemaphoreFeatures tl_supported = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &tl_supported,
    };
    vkGetPhysicalDeviceFeatures2(phys, &f2);
    VkPhysicalDeviceTimelineSemaphoreFeatures tl_enable = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = tl_supported.timelineSemaphore,
    };

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = queue_family,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = tl_supported.timelineSemaphore ? &tl_enable : NULL,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = ext_count,
        .ppEnabledExtensionNames = enabled_exts,
    };
    if (vkCreateDevice(phys, &dci, NULL, &device) != VK_SUCCESS) {
        fprintf(stderr, "vkCreateDevice failed\n");
        goto cleanup;
    }
    vkGetDeviceQueue(device, queue_family, 0, &queue);

    if (vkinterop_device_create(instance, phys, device, &share) != VK_SUCCESS) {
        fprintf(stderr, "vkinterop_device_create failed: %s\n", vkinterop_last_error());
        goto cleanup;
    }

    const VkFormat vk_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    const uint32_t drm_fmt = OBS_VKINTEROP_DRM_FORMAT_ABGR8888;
    VkImageUsageFlags direct_usage = VK_IMAGE_USAGE_STORAGE_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImageUsageFlags copy_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                   VK_IMAGE_USAGE_SAMPLED_BIT;

    uint64_t chosen_mod = VKINTEROP_DRM_MODIFIER_LINEAR;
    VkImageTiling chosen_tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    VkImageUsageFlags export_usage = copy_usage;

    if (vkinterop_find_drm_modifier(share, vk_fmt, direct_usage, VKINTEROP_HANDLE_DMA_BUF,
                                  VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, VK_TRUE,
                                  &chosen_mod) == VK_SUCCESS) {
        direct_storage = true;
        export_usage = direct_usage;
    } else if (vkinterop_find_drm_modifier(share, vk_fmt, copy_usage, VKINTEROP_HANDLE_DMA_BUF,
                                         VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, VK_TRUE,
                                         &chosen_mod) == VK_SUCCESS) {
        direct_storage = false;
        export_usage = copy_usage;
    } else {
        chosen_tiling = VK_IMAGE_TILING_LINEAR;
        chosen_mod = 0;
        direct_storage = false;
        export_usage = copy_usage;
    }

    vkinterop_image_info_t img_info = {
        .width = width,
        .height = height,
        .format = vk_fmt,
        .usage = export_usage,
        .tiling = chosen_tiling,
        .drm_modifier = chosen_tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT ? chosen_mod : 0,
        .handle_type = VKINTEROP_HANDLE_DMA_BUF,
        .memory_type_index = VKINTEROP_INVALID_MEMORY_TYPE,
        .flags = 0,
    };

    for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
        if (vkinterop_export_image(share, &img_info, &slots[i], &send_fds[i]) != VK_SUCCESS) {
            fprintf(stderr, "vkinterop_export_image[%u] failed: %s\n", i, vkinterop_last_error());
            goto cleanup;
        }
    }
    send_fd_count = NUM_SLOTS;

    vkinterop_caps_t caps = {0};
    if (want_explicit_sync && vkinterop_device_caps(share, &caps) == VK_SUCCESS &&
        caps.semaphore_opaque_fd_export && caps.timeline_semaphore) {
        vkinterop_semaphore_info_t sem_info = {
            .handle_type = VKINTEROP_HANDLE_OPAQUE_FD,
            .timeline = VK_TRUE,
            .initial_value = 0,
        };
        int sem_fd = -1;
        if (vkinterop_export_semaphore(share, &sem_info, &timeline_sem, &sem_fd) == VK_SUCCESS) {
            send_fds[send_fd_count++] = sem_fd;
            explicit_sync = true;
        }
    }

    printf("[info] exported %u DMA-BUF slots: %ux%u format=ABGR8888 stride=%llu modifier=0x%llx "
           "direct_storage=%d sync=%s\n",
           NUM_SLOTS, width, height,
           (unsigned long long)slots[0].row_pitch,
           (unsigned long long)slots[0].drm_modifier,
           direct_storage ? 1 : 0,
           explicit_sync ? "explicit-drm-syncobj" : "implicit-fence");

    if (direct_storage) {
        for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
            VkImageViewCreateInfo ivci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = slots[i].image,
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = vk_fmt,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            };
            if (vkCreateImageView(device, &ivci, NULL, &slot_views[i]) != VK_SUCCESS) {
                fprintf(stderr, "vkCreateImageView[%u] failed\n", i);
                goto cleanup;
            }
        }
    } else {
        VkImageCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = vk_fmt,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        if (vkCreateImage(device, &sci, NULL, &scratch_image) != VK_SUCCESS) {
            fprintf(stderr, "vkCreateImage(scratch) failed\n");
            goto cleanup;
        }
        VkMemoryRequirements reqs;
        vkGetImageMemoryRequirements(device, scratch_image, &reqs);
        VkPhysicalDeviceMemoryProperties mprops;
        vkGetPhysicalDeviceMemoryProperties(phys, &mprops);
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = reqs.size,
            .memoryTypeIndex = find_memory_type(&mprops, reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
        };
        if (vkAllocateMemory(device, &mai, NULL, &scratch_mem) != VK_SUCCESS ||
            vkBindImageMemory(device, scratch_image, scratch_mem, 0) != VK_SUCCESS) {
            fprintf(stderr, "scratch image alloc/bind failed\n");
            goto cleanup;
        }
        VkImageViewCreateInfo ivci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = scratch_image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = vk_fmt,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        if (vkCreateImageView(device, &ivci, NULL, &scratch_view) != VK_SUCCESS) {
            fprintf(stderr, "vkCreateImageView(scratch) failed\n");
            goto cleanup;
        }
    }

    VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    if (vkCreateDescriptorSetLayout(device, &dslci, NULL, &dsl) != VK_SUCCESS) {
        fprintf(stderr, "vkCreateDescriptorSetLayout failed\n");
        goto cleanup;
    }

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(push_params_t),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (vkCreatePipelineLayout(device, &plci, NULL, &pipe_layout) != VK_SUCCESS) {
        fprintf(stderr, "vkCreatePipelineLayout failed\n");
        goto cleanup;
    }

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(demo_comp_spv),
        .pCode = demo_comp_spv,
    };
    if (vkCreateShaderModule(device, &smci, NULL, &shader) != VK_SUCCESS) {
        fprintf(stderr, "vkCreateShaderModule failed\n");
        goto cleanup;
    }

    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = shader,
            .pName = "main",
        },
        .layout = pipe_layout,
    };
    if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline) != VK_SUCCESS) {
        fprintf(stderr, "vkCreateComputePipelines failed\n");
        goto cleanup;
    }

    VkDescriptorPoolSize pool_size = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = NUM_SLOTS,
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = NUM_SLOTS,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    };
    if (vkCreateDescriptorPool(device, &dpci, NULL, &dpool) != VK_SUCCESS) {
        fprintf(stderr, "vkCreateDescriptorPool failed\n");
        goto cleanup;
    }

    VkDescriptorSetLayout dsls[NUM_SLOTS] = {dsl, dsl};
    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dpool,
        .descriptorSetCount = NUM_SLOTS,
        .pSetLayouts = dsls,
    };
    if (vkAllocateDescriptorSets(device, &dsai, dsets) != VK_SUCCESS) {
        fprintf(stderr, "vkAllocateDescriptorSets failed\n");
        goto cleanup;
    }

    for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
        VkDescriptorImageInfo dii = {
            .imageView = direct_storage ? slot_views[i] : scratch_view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        VkWriteDescriptorSet wds = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = dsets[i],
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &dii,
        };
        vkUpdateDescriptorSets(device, 1, &wds, 0, NULL);
    }

    VkCommandPoolCreateInfo cmd_pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = queue_family,
    };
    if (vkCreateCommandPool(device, &cmd_pool_info, NULL, &cmd_pool) != VK_SUCCESS) {
        fprintf(stderr, "vkCreateCommandPool failed\n");
        goto cleanup;
    }
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = NUM_SLOTS,
    };
    if (vkAllocateCommandBuffers(device, &cbai, cmds) != VK_SUCCESS) {
        fprintf(stderr, "vkAllocateCommandBuffers failed\n");
        goto cleanup;
    }

    VkFenceCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
        if (vkCreateFence(device, &fci, NULL, &fences[i]) != VK_SUCCESS) {
            fprintf(stderr, "vkCreateFence[%u] failed\n", i);
            goto cleanup;
        }
    }

    sock_fd = connect_obs_socket(socket_path, wait_seconds);
    if (sock_fd < 0) {
        goto cleanup;
    }

    obs_vkinterop_msg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = OBS_VKINTEROP_MAGIC;
    cfg.version = OBS_VKINTEROP_VERSION;
    cfg.type = OBS_VKINTEROP_MSG_CONFIG;
    cfg.flags = explicit_sync ? OBS_VKINTEROP_FLAG_EXPLICIT_SYNC : OBS_VKINTEROP_FLAG_NONE;
    cfg.width = width;
    cfg.height = height;
    cfg.drm_format = drm_fmt;
    cfg.num_slots = NUM_SLOTS;
    for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
        cfg.strides[i] = (uint32_t)slots[i].row_pitch;
        cfg.offsets[i] = (uint32_t)slots[i].offset;
        cfg.modifiers[i] = slots[i].drm_modifier;
    }

    if (obs_vkinterop_send_msg(sock_fd, &cfg, send_fds, send_fd_count) != 0) {
        fprintf(stderr, "failed to send CONFIG to OBS: %s\n", strerror(errno));
        goto cleanup;
    }
    for (size_t i = 0; i < send_fd_count; ++i) {
        close(send_fds[i]);
        send_fds[i] = -1;
    }
    printf("[ok] connected to OBS channel '%s' (%s) — streaming %ux%u @ %.1f FPS zero-copy\n",
           custom_socket ? "custom" : channel, socket_path, width, height, target_fps);
    fflush(stdout);

    double start_time = now_seconds();
    double last_report = start_time;
    uint64_t frame_id = 0;
    uint64_t report_frames = 0;
    double submit_time_accum = 0.0;
    const double frame_period = 1.0 / target_fps;

    while (!g_stop) {
        double t0 = now_seconds();
        double elapsed = t0 - start_time;
        if (run_seconds > 0.0 && elapsed >= run_seconds) {
            break;
        }

        uint32_t slot = (uint32_t)(frame_id % NUM_SLOTS);
        /* Only wait for this slot's previous GPU work (1-frame pipelined!). */
        if (vkWaitForFences(device, 1, &fences[slot], VK_TRUE, 2000000000ULL) != VK_SUCCESS) {
            fprintf(stderr, "vkWaitForFences failed on frame %llu\n", (unsigned long long)frame_id);
            goto cleanup;
        }
        vkResetFences(device, 1, &fences[slot]);

        VkCommandBuffer cmd = cmds[slot];
        vkResetCommandBuffer(cmd, 0);

        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        vkBeginCommandBuffer(cmd, &bi);

        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        push_params_t pc = {
            .width = width,
            .height = height,
            .time = (float)elapsed,
            .frame = (uint32_t)frame_id,
        };

        if (direct_storage) {
            VkImageMemoryBarrier to_general = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = slots[slot].image,
                .subresourceRange = range,
            };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &to_general);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout, 0, 1, &dsets[slot], 0, NULL);
            vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);

            VkImageMemoryBarrier flush_out = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = slots[slot].image,
                .subresourceRange = range,
            };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 0, 0, NULL, 0, NULL, 1, &flush_out);
        } else {
            VkImageMemoryBarrier to_compute = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = scratch_image,
                .subresourceRange = range,
            };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &to_compute);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout, 0, 1, &dsets[slot], 0, NULL);
            vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);

            VkImageMemoryBarrier copy_barriers[2] = {
                {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = scratch_image,
                    .subresourceRange = range,
                },
                {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = 0,
                    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = slots[slot].image,
                    .subresourceRange = range,
                },
            };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, NULL, 0, NULL, 2, copy_barriers);
            VkImageCopy region = {
                .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .extent = {width, height, 1},
            };
            vkCmdCopyImage(cmd, scratch_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           slots[slot].image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        }

        vkEndCommandBuffer(cmd);

        uint64_t signal_point = explicit_sync ? (frame_id + 1u) : 0u;
        VkTimelineSemaphoreSubmitInfo tl_submit = {
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &signal_point,
        };
        VkSubmitInfo submit = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = explicit_sync ? &tl_submit : NULL,
            .commandBufferCount = 1,
            .pCommandBuffers = &cmd,
            .signalSemaphoreCount = explicit_sync ? 1u : 0u,
            .pSignalSemaphores = explicit_sync ? &timeline_sem.semaphore : NULL,
        };
        if (vkQueueSubmit(queue, 1, &submit, fences[slot]) != VK_SUCCESS) {
            fprintf(stderr, "vkQueueSubmit failed on frame %llu\n", (unsigned long long)frame_id);
            goto cleanup;
        }
        if (!explicit_sync) {
            if (vkWaitForFences(device, 1, &fences[slot], VK_TRUE, 2000000000ULL) != VK_SUCCESS) {
                fprintf(stderr, "vkWaitForFences failed on frame %llu\n", (unsigned long long)frame_id);
                goto cleanup;
            }
        }
        submit_time_accum += (now_seconds() - t0);

        obs_vkinterop_msg_t fmsg;
        memset(&fmsg, 0, sizeof(fmsg));
        fmsg.magic = OBS_VKINTEROP_MAGIC;
        fmsg.version = OBS_VKINTEROP_VERSION;
        fmsg.type = OBS_VKINTEROP_MSG_FRAME;
        fmsg.slot = slot;
        fmsg.frame_id = frame_id;
        fmsg.sync_point = signal_point;
        if (obs_vkinterop_send_msg(sock_fd, &fmsg, NULL, 0) != 0) {
            fprintf(stderr, "[info] OBS disconnected (%s)\n", strerror(errno));
            break;
        }

        ++frame_id;
        ++report_frames;

        double now = now_seconds();
        if (now - last_report >= 2.0) {
            double dt = now - last_report;
            printf("[live] %.1f FPS | avg submit %.2f ms/frame | sync=%s | frames=%llu\n",
                   (double)report_frames / dt,
                   (submit_time_accum / (double)report_frames) * 1000.0,
                   explicit_sync ? "explicit" : "implicit",
                   (unsigned long long)frame_id);
            fflush(stdout);
            last_report = now;
            report_frames = 0;
            submit_time_accum = 0.0;
        }

        double next_time = start_time + (double)frame_id * frame_period;
        double sleep_s = next_time - now_seconds();
        if (sleep_s > 0.0005) {
            struct timespec req = {
                .tv_sec = (time_t)sleep_s,
                .tv_nsec = (long)((sleep_s - (double)(time_t)sleep_s) * 1e9),
            };
            nanosleep(&req, NULL);
        }
    }

    printf("[done] sent %llu zero-copy DMA-BUF frames\n", (unsigned long long)frame_id);
    rc = 0;

cleanup:
    if (sock_fd >= 0) close(sock_fd);
    if (device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device);
        for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
            if (fences[i] != VK_NULL_HANDLE) vkDestroyFence(device, fences[i], NULL);
            if (slot_views[i] != VK_NULL_HANDLE) vkDestroyImageView(device, slot_views[i], NULL);
        }
        if (cmd_pool != VK_NULL_HANDLE) vkDestroyCommandPool(device, cmd_pool, NULL);
        if (dpool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, dpool, NULL);
        if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, pipeline, NULL);
        if (shader != VK_NULL_HANDLE) vkDestroyShaderModule(device, shader, NULL);
        if (pipe_layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipe_layout, NULL);
        if (dsl != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, dsl, NULL);
        if (scratch_view != VK_NULL_HANDLE) vkDestroyImageView(device, scratch_view, NULL);
        if (scratch_image != VK_NULL_HANDLE) vkDestroyImage(device, scratch_image, NULL);
        if (scratch_mem != VK_NULL_HANDLE) vkFreeMemory(device, scratch_mem, NULL);
    }
    for (uint32_t i = 0; i < OBS_VKINTEROP_MAX_FDS; ++i) {
        if (send_fds[i] >= 0) close(send_fds[i]);
    }
    if (share) {
        if (timeline_sem.semaphore != VK_NULL_HANDLE) {
            vkinterop_semaphore_destroy(share, &timeline_sem);
        }
        for (uint32_t i = 0; i < NUM_SLOTS; ++i) {
            if (slots[i].image != VK_NULL_HANDLE || slots[i].memory != VK_NULL_HANDLE) {
                vkinterop_image_destroy(share, &slots[i]);
            }
        }
        vkinterop_device_destroy(share);
    }
    if (device != VK_NULL_HANDLE) vkDestroyDevice(device, NULL);
    if (instance != VK_NULL_HANDLE) vkDestroyInstance(instance, NULL);
    return rc;
}
