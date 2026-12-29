/* Protocol test for the zero-copy external DMA-BUF slot sender API. */
#include "obs_vkinterop_proto.h"
#include "obs_vkinterop_sender.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int fail(const char *msg) {
    fprintf(stderr, "sender external test FAIL: %s\n", msg);
    return 1;
}

int main(void) {
    char path[108];
    snprintf(path, sizeof(path), "@obs-vkinterop-selftest-%ld", (long)getpid());

    int listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) return fail("socket() failed");
    struct sockaddr_un addr;
    socklen_t addr_len = obs_vkinterop_fill_sockaddr(&addr, path);
    if (bind(listen_fd, (struct sockaddr *)&addr, addr_len) != 0 || listen(listen_fd, 1) != 0) {
        close(listen_fd);
        return fail("bind/listen failed");
    }

    int slot_pipes[2][2];
    if (pipe(slot_pipes[0]) != 0 || pipe(slot_pipes[1]) != 0) return fail("pipe() failed");
    int sync_pipe[2];
    if (pipe(sync_pipe) != 0) return fail("sync pipe() failed");

    vkinterop_obs_external_slot_t slots[2] = {
        {.fd = slot_pipes[0][0], .stride = 1024, .offset = 0, .modifier = 0},
        {.fd = slot_pipes[1][0], .stride = 1024, .offset = 0, .modifier = 0x1234ULL},
    };

    vkinterop_obs_sender_t *sender = vkinterop_obs_sender_connect_external(
        256, 128, OBS_VKINTEROP_DRM_FORMAT_ABGR8888, 2, slots, sync_pipe[0],
        NULL, path, 1.0);
    if (!sender) return fail(vkinterop_obs_sender_last_error());
    if (!vkinterop_obs_sender_is_explicit_sync(sender)) return fail("expected explicit sync");

    int conn_fd = accept(listen_fd, NULL, NULL);
    if (conn_fd < 0) return fail("accept4() failed");

    obs_vkinterop_msg_t cfg;
    int fds[OBS_VKINTEROP_MAX_FDS];
    size_t fd_count = 0;
    if (obs_vkinterop_recv_msg(conn_fd, &cfg, fds, OBS_VKINTEROP_MAX_FDS, &fd_count, 0) != 1)
        return fail("CONFIG recv failed");
    if (cfg.type != OBS_VKINTEROP_MSG_CONFIG || cfg.width != 256 || cfg.height != 128 ||
        cfg.drm_format != OBS_VKINTEROP_DRM_FORMAT_ABGR8888 || cfg.num_slots != 2 ||
        (cfg.flags & OBS_VKINTEROP_FLAG_EXPLICIT_SYNC) == 0 ||
        cfg.strides[0] != 1024 || cfg.strides[1] != 1024 ||
        cfg.modifiers[0] != 0 || cfg.modifiers[1] != 0x1234ULL || fd_count != 3) {
        return fail("unexpected CONFIG contents/fd count");
    }
    for (size_t i = 0; i < fd_count; ++i) close(fds[i]);

    if (vkinterop_obs_sender_send_external(sender, 1, 7) != 0)
        return fail(vkinterop_obs_sender_last_error());
    obs_vkinterop_msg_t frame;
    fd_count = 0;
    if (obs_vkinterop_recv_msg(conn_fd, &frame, fds, OBS_VKINTEROP_MAX_FDS, &fd_count, 0) != 1 ||
        frame.type != OBS_VKINTEROP_MSG_FRAME || frame.slot != 1 || frame.frame_id != 0 ||
        frame.sync_point != 7 || fd_count != 0) {
        return fail("unexpected FRAME contents");
    }
    if (vkinterop_obs_sender_send_external(sender, 0, 7) == 0)
        return fail("non-increasing sync_point unexpectedly accepted");
    if (vkinterop_obs_sender_send_external(sender, 0, 8) != 0)
        return fail(vkinterop_obs_sender_last_error());
    if (obs_vkinterop_recv_msg(conn_fd, &frame, fds, OBS_VKINTEROP_MAX_FDS, &fd_count, 0) != 1 ||
        frame.slot != 0 || frame.frame_id != 1 || frame.sync_point != 8) {
        return fail("unexpected second FRAME");
    }
    vkinterop_obs_sender_destroy(sender);

    for (int i = 0; i < 2; ++i) {
        close(slot_pipes[i][0]);
        close(slot_pipes[i][1]);
    }
    close(sync_pipe[0]);
    close(sync_pipe[1]);
    close(conn_fd);
    close(listen_fd);
    printf("obs_vkinterop_sender_external_test OK\n");
    return 0;
}
