/*
 * obs_vkinterop_proto.h — Linux AF_UNIX (SOCK_SEQPACKET + SCM_RIGHTS) zero-copy
 * DMA-BUF + DRM syncobj explicit-sync transport between vkinterop Vulkan
 * producers and the obs-vkinterop OBS Studio input source plugin.
 *
 * Protocol v2:
 *   1. Producer connects to the OBS source's named channel socket
 *      ($HOME/.cache/obs-vkinterop/<channel>.sock, or custom/abstract path).
 *   2. Producer sends OBS_VKINTEROP_MSG_CONFIG with num_slots DMA-BUF fds
 *      (imported once by OBS via gs_texture_create_from_dmabuf). If
 *      OBS_VKINTEROP_FLAG_EXPLICIT_SYNC is set in flags, one extra fd
 *      (fds[num_slots]) is attached carrying an exported Vulkan OPAQUE_FD
 *      timeline semaphore (Linux DRM syncobj).
 *   3. For each frame, producer submits GPU work into slot i (optionally
 *      signaling timeline point sync_point >= 1) and sends
 *      OBS_VKINTEROP_MSG_FRAME { slot = i, frame_id, sync_point } with zero fds.
 */
#ifndef OBS_VKINTEROP_PROTO_H
#define OBS_VKINTEROP_PROTO_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#define OBS_VKINTEROP_DEFAULT_CHANNEL "default"
#define OBS_VKINTEROP_CHANNEL_MAX_LEN 48u
#define OBS_VKINTEROP_MAGIC 0x564B4F42u /* "VKOB" */
#define OBS_VKINTEROP_VERSION 2u
#define OBS_VKINTEROP_MAX_SLOTS 3u
#define OBS_VKINTEROP_MAX_FDS (OBS_VKINTEROP_MAX_SLOTS + 1u) /* DMA-BUFs + optional timeline syncobj */

/* Standard DRM fourcc codes (little-endian byte order). */
#define OBS_VKINTEROP_DRM_FORMAT_ABGR8888 0x34324241u /* 'A','B','2','4' -> VK_FORMAT_R8G8B8A8_UNORM -> GS_RGBA */
#define OBS_VKINTEROP_DRM_FORMAT_ARGB8888 0x34325241u /* 'A','R','2','4' -> VK_FORMAT_B8G8R8A8_UNORM -> GS_BGRA */
#define OBS_VKINTEROP_DRM_FORMAT_XBGR8888 0x34324258u /* 'X','B','2','4' -> GS_RGBA (opaque) */
#define OBS_VKINTEROP_DRM_FORMAT_XRGB8888 0x34325258u /* 'X','R','2','4' -> GS_BGRX */

enum obs_vkinterop_msg_type {
    OBS_VKINTEROP_MSG_CONFIG = 1,
    OBS_VKINTEROP_MSG_FRAME = 2,
};

enum obs_vkinterop_flags {
    OBS_VKINTEROP_FLAG_NONE = 0,
    OBS_VKINTEROP_FLAG_FLIP_Y = (1u << 0),
    OBS_VKINTEROP_FLAG_EXPLICIT_SYNC = (1u << 1),
};

typedef struct obs_vkinterop_msg {
    uint32_t magic;
    uint32_t version;
    uint32_t type;
    uint32_t flags;

    /* Valid when type == OBS_VKINTEROP_MSG_CONFIG: */
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t num_slots;
    uint32_t strides[OBS_VKINTEROP_MAX_SLOTS];
    uint32_t offsets[OBS_VKINTEROP_MAX_SLOTS];
    uint64_t modifiers[OBS_VKINTEROP_MAX_SLOTS];

    /* Valid when type == OBS_VKINTEROP_MSG_FRAME: */
    uint32_t slot;
    uint32_t reserved;
    uint64_t frame_id;
    uint64_t sync_point; /* timeline semaphore point >= 1 when EXPLICIT_SYNC is active, else 0 */
} obs_vkinterop_msg_t;

/*
 * Sanitize a channel name into [A-Za-z0-9._-] and reject path traversal.
 * Returns true on success; NULL or empty input selects OBS_VKINTEROP_DEFAULT_CHANNEL.
 */
static inline bool obs_vkinterop_sanitize_channel(const char *channel, char *out, size_t out_size) {
    if (!out || out_size < 2) {
        return false;
    }
    if (!channel || channel[0] == '\0') {
        channel = OBS_VKINTEROP_DEFAULT_CHANNEL;
    }
    size_t len = strlen(channel);
    if (len > OBS_VKINTEROP_CHANNEL_MAX_LEN || len >= out_size) {
        return false;
    }
    if (strcmp(channel, ".") == 0 || strcmp(channel, "..") == 0) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)channel[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) {
            return false;
        }
        out[i] = (char)c;
    }
    out[len] = '\0';
    return true;
}

/*
 * Resolve a named channel to $HOME/.cache/obs-vkinterop/<channel>.sock
 * (shared between host Vulkan apps and Flatpak OBS, since Flatpak isolates /tmp).
 * Creates $HOME/.cache and $HOME/.cache/obs-vkinterop with 0700 if needed.
 */
static inline bool obs_vkinterop_channel_socket_path(const char *channel, char *out, size_t out_size) {
    char safe[OBS_VKINTEROP_CHANNEL_MAX_LEN + 1];
    if (!obs_vkinterop_sanitize_channel(channel, safe, sizeof(safe))) {
        return false;
    }
    const char *home = getenv("HOME");
    int written;
    if (home && home[0] != '\0') {
        char dir[256];
        snprintf(dir, sizeof(dir), "%s/.cache", home);
        (void)mkdir(dir, 0700);
        snprintf(dir, sizeof(dir), "%s/.cache/obs-vkinterop", home);
        (void)mkdir(dir, 0700);
        written = snprintf(out, out_size, "%s/.cache/obs-vkinterop/%s.sock", home, safe);
    } else {
        (void)mkdir("/tmp/obs-vkinterop", 0700);
        written = snprintf(out, out_size, "/tmp/obs-vkinterop/%s.sock", safe);
    }
    return written > 0 && (size_t)written < out_size &&
           (size_t)written < sizeof(((struct sockaddr_un *)0)->sun_path);
}

/*
 * Populate sockaddr_un and return its socklen_t. Paths starting with '@' use
 * the Linux abstract Unix socket namespace (e.g. "@obs-vkinterop-main").
 */
static inline socklen_t obs_vkinterop_fill_sockaddr(struct sockaddr_un *addr, const char *path) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (path[0] == '@') {
        size_t len = strlen(path + 1);
        if (len >= sizeof(addr->sun_path) - 1) {
            len = sizeof(addr->sun_path) - 2;
        }
        addr->sun_path[0] = '\0';
        memcpy(addr->sun_path + 1, path + 1, len);
        return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + len);
    }
    snprintf(addr->sun_path, sizeof(addr->sun_path), "%s", path);
    return (socklen_t)sizeof(*addr);
}

static inline int obs_vkinterop_send_msg(int sock_fd,
                                       const obs_vkinterop_msg_t *msg,
                                       const int *fds,
                                       size_t fd_count) {
    if (fd_count > OBS_VKINTEROP_MAX_FDS) {
        errno = EINVAL;
        return -1;
    }
    struct msghdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    struct iovec iov = {
        .iov_base = (void *)msg,
        .iov_len = sizeof(*msg),
    };
    char control[CMSG_SPACE(sizeof(int) * OBS_VKINTEROP_MAX_FDS)];
    memset(control, 0, sizeof(control));

    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;
    if (fd_count > 0 && fds != NULL) {
        hdr.msg_control = control;
        hdr.msg_controllen = CMSG_SPACE(sizeof(int) * fd_count);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&hdr);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fd_count);
        memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * fd_count);
    }

    ssize_t sent;
    do {
        sent = sendmsg(sock_fd, &hdr, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    return sent == (ssize_t)sizeof(*msg) ? 0 : -1;
}

/*
 * Returns:
 *   1 if a valid message was received
 *   0 if the socket would block (EAGAIN/EWOULDBLOCK)
 *  -1 on EOF or fatal error
 */
static inline int obs_vkinterop_recv_msg(int sock_fd,
                                       obs_vkinterop_msg_t *msg,
                                       int *out_fds,
                                       size_t max_fds,
                                       size_t *out_fd_count,
                                       int flags) {
    if (out_fd_count) {
        *out_fd_count = 0;
    }
    struct msghdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    struct iovec iov = {
        .iov_base = msg,
        .iov_len = sizeof(*msg),
    };
    char control[CMSG_SPACE(sizeof(int) * OBS_VKINTEROP_MAX_FDS)];
    memset(control, 0, sizeof(control));

    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;
    hdr.msg_control = control;
    hdr.msg_controllen = sizeof(control);

    ssize_t n;
    do {
        n = recvmsg(sock_fd, &hdr, flags | MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
    if (n == 0) {
        return -1; /* peer disconnected */
    }

    size_t got_fds = 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&hdr); cmsg != NULL; cmsg = CMSG_NXTHDR(&hdr, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const int *rfds = (const int *)CMSG_DATA(cmsg);
        for (size_t i = 0; i < count; ++i) {
            if (out_fds && got_fds < max_fds) {
                out_fds[got_fds++] = rfds[i];
            } else {
                close(rfds[i]);
            }
        }
    }
    if (out_fd_count) {
        *out_fd_count = got_fds;
    }

    if (n != (ssize_t)sizeof(*msg) || (hdr.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 ||
        msg->magic != OBS_VKINTEROP_MAGIC || msg->version != OBS_VKINTEROP_VERSION) {
        for (size_t i = 0; i < got_fds; ++i) {
            close(out_fds[i]);
            out_fds[i] = -1;
        }
        if (out_fd_count) {
            *out_fd_count = 0;
        }
        errno = EPROTO;
        return -1;
    }
    return 1;
}

#endif /* OBS_VKINTEROP_PROTO_H */
