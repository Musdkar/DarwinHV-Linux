// Live vtest AF_UNIX protocol handshake smoke test against virgl_test_server + virgl_render_server (NPT_BACKEND=dxmt)
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "vtest_protocol.h"

#define VIRTGPU_DRM_CAPSET_NEPTUNE 7

struct npt_capset {
    uint32_t wire_format_version;
    uint32_t caps_flags;
    uint32_t reserved[6];
};

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int recv_fd(int sock) {
    char dummy = 0;
    struct iovec iov = { .iov_base = &dummy, .iov_len = 1 };
    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(sock, &msg, 0);
    if (n <= 0) return -1;
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    if (!cm || cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) return -1;
    int fd = -1;
    memcpy(&fd, CMSG_DATA(cm), sizeof(int));
    return fd;
}

int main(int argc, char **argv) {
    const char *sock_path = (argc > 1) ? argv[1] : VTEST_DEFAULT_SOCKET_NAME;
    printf("=== Neptune vtest Render Server Smoke Test ===\n");
    printf("Connecting to %s ...\n", sock_path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    int connected = 0;
    for (int i = 0; i < 40; i++) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) { connected = 1; break; }
        usleep(50000);
    }
    if (!connected) { perror("connect"); close(fd); return 1; }
    printf("Connected OK\n");

    // 1. VCMD_CREATE_RENDERER("neptune")
    const char *name = "neptune";
    uint32_t name_len = (uint32_t)strlen(name) + 1;
    uint32_t hdr[2] = { name_len, VCMD_CREATE_RENDERER };
    if (write_all(fd, hdr, sizeof(hdr)) < 0 || write_all(fd, name, name_len) < 0) {
        fprintf(stderr, "VCMD_CREATE_RENDERER write failed\n"); return 1;
    }

    // 2. VCMD_PING_PROTOCOL_VERSION
    hdr[0] = 0; hdr[1] = VCMD_PING_PROTOCOL_VERSION;
    if (write_all(fd, hdr, sizeof(hdr)) < 0 || read_all(fd, hdr, sizeof(hdr)) < 0) {
        fprintf(stderr, "VCMD_PING_PROTOCOL_VERSION failed\n"); return 1;
    }

    // 3. VCMD_PROTOCOL_VERSION
    uint32_t pv = VTEST_PROTOCOL_VERSION;
    hdr[0] = 1; hdr[1] = VCMD_PROTOCOL_VERSION;
    if (write_all(fd, hdr, sizeof(hdr)) < 0 || write_all(fd, &pv, sizeof(pv)) < 0 ||
        read_all(fd, hdr, sizeof(hdr)) < 0 || read_all(fd, &pv, sizeof(pv)) < 0) {
        fprintf(stderr, "VCMD_PROTOCOL_VERSION failed\n"); return 1;
    }
    printf("vtest protocol version: %u\n", pv);

    // 4. VCMD_GET_PARAM(MAX_TIMELINE_COUNT)
    uint32_t param_id = VCMD_PARAM_MAX_TIMELINE_COUNT;
    uint32_t param_resp[2] = {0, 0};
    hdr[0] = 1; hdr[1] = VCMD_GET_PARAM;
    if (write_all(fd, hdr, sizeof(hdr)) < 0 || write_all(fd, &param_id, sizeof(param_id)) < 0 ||
        read_all(fd, hdr, sizeof(hdr)) < 0 || read_all(fd, param_resp, sizeof(param_resp)) < 0) {
        fprintf(stderr, "VCMD_GET_PARAM failed\n"); return 1;
    }
    printf("VCMD_PARAM_MAX_TIMELINE_COUNT: valid=%u val=%u\n", param_resp[0], param_resp[1]);

    // 5. VCMD_GET_CAPSET(NEPTUNE = 7)
    uint32_t cs_req[2] = { VIRTGPU_DRM_CAPSET_NEPTUNE, 0 };
    hdr[0] = 2; hdr[1] = VCMD_GET_CAPSET;
    if (write_all(fd, hdr, sizeof(hdr)) < 0 || write_all(fd, cs_req, sizeof(cs_req)) < 0 ||
        read_all(fd, hdr, sizeof(hdr)) < 0) {
        fprintf(stderr, "VCMD_GET_CAPSET failed\n"); return 1;
    }
    uint32_t valid = 0;
    struct npt_capset cs;
    memset(&cs, 0, sizeof(cs));
    if (read_all(fd, &valid, sizeof(valid)) < 0) { fprintf(stderr, "capset valid read failed\n"); return 1; }
    size_t payload_bytes = (hdr[0] > 1) ? ((size_t)(hdr[0] - 1) * 4) : 0;
    size_t to_read = payload_bytes < sizeof(cs) ? payload_bytes : sizeof(cs);
    if (to_read > 0 && read_all(fd, &cs, to_read) < 0) { fprintf(stderr, "capset body read failed\n"); return 1; }
    if (payload_bytes > to_read) {
        uint8_t sink[256];
        size_t rem = payload_bytes - to_read;
        while (rem > 0) {
            size_t ch = rem < sizeof(sink) ? rem : sizeof(sink);
            if (read_all(fd, sink, ch) < 0) return 1;
            rem -= ch;
        }
    }
    printf("VCMD_GET_CAPSET(NEPTUNE): valid=%u wire_format_version=0x%08x caps_flags=0x%08x\n",
           valid, cs.wire_format_version, cs.caps_flags);
    if (!valid || cs.wire_format_version == 0) {
        fprintf(stderr, "Invalid Neptune capset!\n"); return 1;
    }

    // 6. VCMD_CONTEXT_INIT(NEPTUNE = 7) -> spawns virgl_render_server worker & dlopens libdxmt-native.dylib!
    uint32_t cid = VIRTGPU_DRM_CAPSET_NEPTUNE;
    hdr[0] = 1; hdr[1] = VCMD_CONTEXT_INIT;
    if (write_all(fd, hdr, sizeof(hdr)) < 0 || write_all(fd, &cid, sizeof(cid)) < 0) {
        fprintf(stderr, "VCMD_CONTEXT_INIT failed\n"); return 1;
    }
    printf("VCMD_CONTEXT_INIT(NEPTUNE) sent OK\n");

    // 7. VCMD_RESOURCE_CREATE_BLOB(HOST3D_GUEST, MAPPABLE, 64 KiB) -> verifies SCM_RIGHTS shm fd round-trip!
    uint32_t blob_req[6] = {
        VCMD_BLOB_TYPE_HOST3D_GUEST,
        VCMD_BLOB_FLAG_MAPPABLE,
        65536, 0,
        0, 0
    };
    hdr[0] = 6; hdr[1] = VCMD_RESOURCE_CREATE_BLOB;
    if (write_all(fd, hdr, sizeof(hdr)) < 0 || write_all(fd, blob_req, sizeof(blob_req)) < 0 ||
        read_all(fd, hdr, sizeof(hdr)) < 0) {
        fprintf(stderr, "VCMD_RESOURCE_CREATE_BLOB failed\n"); return 1;
    }
    uint32_t res_id = 0;
    if (read_all(fd, &res_id, sizeof(res_id)) < 0) { fprintf(stderr, "res_id read failed\n"); return 1; }
    int shm_fd = recv_fd(fd);
    printf("VCMD_RESOURCE_CREATE_BLOB: res_id=%u shm_fd=%d\n", res_id, shm_fd);
    if (res_id == 0 || shm_fd < 0) {
        fprintf(stderr, "Failed to receive shm_fd via SCM_RIGHTS!\n"); return 1;
    }

    void *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (p == MAP_FAILED) { perror("mmap"); close(shm_fd); close(fd); return 1; }
    memset(p, 0x5A, 4096);
    munmap(p, 65536);
    close(shm_fd);
    printf("SHM blob mmap + write/unmap: OK!\n");

    // Unref resource
    hdr[0] = 1; hdr[1] = VCMD_RESOURCE_UNREF;
    write_all(fd, hdr, sizeof(hdr));
    write_all(fd, &res_id, sizeof(res_id));

    close(fd);
    printf("Neptune vtest handshake + worker spawn + SHM blob PASS!\n");
    return 0;
}
