/*
 * test_proto.c — Unit tests for obs_vkinterop_proto.h:
 *   - Named channel sanitization & path traversal rejection
 *   - Multi-channel concurrent SOCK_SEQPACKET sockets
 *   - Protocol v2 CONFIG (DMA-BUF + explicit-sync fd via SCM_RIGHTS)
 *   - Protocol v2 FRAME (slot + frame_id + monotonic sync_point)
 *   - Abstract Unix socket (@name) roundtrip
 */
#define _GNU_SOURCE
#include "obs_vkinterop_proto.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            exit(1);                                                                          \
        }                                                                                     \
    } while (0)

static void test_channel_sanitization(void) {
    char out[64];
    CHECK(obs_vkinterop_sanitize_channel(NULL, out, sizeof(out)));
    CHECK(strcmp(out, "default") == 0);

    CHECK(obs_vkinterop_sanitize_channel("", out, sizeof(out)));
    CHECK(strcmp(out, "default") == 0);

    CHECK(obs_vkinterop_sanitize_channel("galaxy_01-main.v2", out, sizeof(out)));
    CHECK(strcmp(out, "galaxy_01-main.v2") == 0);

    /* Reject path traversal, slashes, spaces, and overly long names. */
    CHECK(!obs_vkinterop_sanitize_channel("..", out, sizeof(out)));
    CHECK(!obs_vkinterop_sanitize_channel(".", out, sizeof(out)));
    CHECK(!obs_vkinterop_sanitize_channel("../escape", out, sizeof(out)));
    CHECK(!obs_vkinterop_sanitize_channel("a/b", out, sizeof(out)));
    CHECK(!obs_vkinterop_sanitize_channel("bad space", out, sizeof(out)));
    CHECK(!obs_vkinterop_sanitize_channel("this-channel-name-is-way-too-long-for-the-maximum-allowed-limit", out, sizeof(out)));

    char sock_a[108], sock_b[108];
    CHECK(obs_vkinterop_channel_socket_path("orb", sock_a, sizeof(sock_a)));
    CHECK(obs_vkinterop_channel_socket_path("galaxy", sock_b, sizeof(sock_b)));
    CHECK(strcmp(sock_a, sock_b) != 0);
    CHECK(strstr(sock_a, "obs-vkinterop/orb.sock") != NULL);
    CHECK(strstr(sock_b, "obs-vkinterop/galaxy.sock") != NULL);
    printf("[ok] channel sanitization & multi-channel socket resolution\n");
}

static void test_seqpacket_config_and_frame(const char *path, bool explicit_sync) {
    int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(srv >= 0);

    struct sockaddr_un addr;
    socklen_t addr_len = obs_vkinterop_fill_sockaddr(&addr, path);
    if (path[0] != '@') {
        unlink(path);
    }
    CHECK(bind(srv, (struct sockaddr *)&addr, addr_len) == 0);
    CHECK(listen(srv, 2) == 0);

    int cli = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(cli >= 0);
    CHECK(connect(cli, (struct sockaddr *)&addr, addr_len) == 0);

    int acc = accept4(srv, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    CHECK(acc >= 0);

    /* Create dummy pipe fds to test SCM_RIGHTS fd passing (2 slots + optional syncobj). */
    int p0[2] = {-1, -1};
    int p1[2] = {-1, -1};
    int ps[2] = {-1, -1};
    CHECK(pipe2(p0, O_CLOEXEC) == 0);
    CHECK(pipe2(p1, O_CLOEXEC) == 0);
    CHECK(pipe2(ps, O_CLOEXEC) == 0);

    obs_vkinterop_msg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = OBS_VKINTEROP_MAGIC;
    cfg.version = OBS_VKINTEROP_VERSION;
    cfg.type = OBS_VKINTEROP_MSG_CONFIG;
    cfg.flags = explicit_sync ? OBS_VKINTEROP_FLAG_EXPLICIT_SYNC : OBS_VKINTEROP_FLAG_NONE;
    cfg.width = 1280;
    cfg.height = 720;
    cfg.drm_format = OBS_VKINTEROP_DRM_FORMAT_ABGR8888;
    cfg.num_slots = 2;
    cfg.strides[0] = 5120;
    cfg.strides[1] = 5120;
    cfg.modifiers[0] = 0;
    cfg.modifiers[1] = 0;

    int send_fds[3] = {p0[0], p1[0], ps[0]};
    size_t send_n = explicit_sync ? 3u : 2u;
    CHECK(obs_vkinterop_send_msg(cli, &cfg, send_fds, send_n) == 0);

    obs_vkinterop_msg_t rcfg;
    int rfds[OBS_VKINTEROP_MAX_FDS] = {-1, -1, -1, -1};
    size_t rcount = 0;
    CHECK(obs_vkinterop_recv_msg(acc, &rcfg, rfds, OBS_VKINTEROP_MAX_FDS, &rcount, 0) == 1);
    CHECK(rcfg.type == OBS_VKINTEROP_MSG_CONFIG);
    CHECK(rcfg.width == 1280 && rcfg.height == 720);
    CHECK(rcfg.num_slots == 2);
    CHECK(rcount == send_n);
    for (size_t i = 0; i < rcount; ++i) {
        int fl = fcntl(rfds[i], F_GETFD);
        CHECK(fl >= 0 && (fl & FD_CLOEXEC) != 0);
        close(rfds[i]);
    }

    /* Send 4 FRAME messages with monotonic sync points. */
    for (uint64_t f = 0; f < 4; ++f) {
        obs_vkinterop_msg_t fm;
        memset(&fm, 0, sizeof(fm));
        fm.magic = OBS_VKINTEROP_MAGIC;
        fm.version = OBS_VKINTEROP_VERSION;
        fm.type = OBS_VKINTEROP_MSG_FRAME;
        fm.slot = (uint32_t)(f % 2u);
        fm.frame_id = f;
        fm.sync_point = explicit_sync ? (f + 1u) : 0u;
        CHECK(obs_vkinterop_send_msg(cli, &fm, NULL, 0) == 0);

        obs_vkinterop_msg_t rfm;
        size_t fdc = 99;
        CHECK(obs_vkinterop_recv_msg(acc, &rfm, rfds, OBS_VKINTEROP_MAX_FDS, &fdc, 0) == 1);
        CHECK(rfm.type == OBS_VKINTEROP_MSG_FRAME);
        CHECK(rfm.slot == (uint32_t)(f % 2u));
        CHECK(rfm.frame_id == f);
        CHECK(rfm.sync_point == (explicit_sync ? (f + 1u) : 0u));
        CHECK(fdc == 0);
    }

    /* Non-blocking poll returns 0 when idle. */
    obs_vkinterop_msg_t dummy;
    CHECK(obs_vkinterop_recv_msg(acc, &dummy, NULL, 0, NULL, MSG_DONTWAIT) == 0);

    close(p0[0]); close(p0[1]);
    close(p1[0]); close(p1[1]);
    close(ps[0]); close(ps[1]);
    close(cli);
    close(acc);
    close(srv);
    if (path[0] != '@') {
        unlink(path);
    }
    printf("[ok] SEQPACKET roundtrip (%s, explicit_sync=%d)\n", path, explicit_sync ? 1 : 0);
}

int main(void) {
    test_channel_sanitization();
    char sock1[108], sock2[108];
    CHECK(obs_vkinterop_channel_socket_path("selftest-a", sock1, sizeof(sock1)));
    CHECK(obs_vkinterop_channel_socket_path("selftest-b", sock2, sizeof(sock2)));
    test_seqpacket_config_and_frame(sock1, true);
    test_seqpacket_config_and_frame(sock2, false);
    test_seqpacket_config_and_frame("@obs-vkinterop-selftest-abstract", true);
    printf("obs-vkinterop protocol tests PASSED\n");
    return 0;
}
