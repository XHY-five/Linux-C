#include "common/ipc_proto.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>

sw_shm_state_t *sw_shm_create_writer(const char *shm_name)
{
    int fd = shm_open(shm_name, O_CREAT | O_RDWR, 0666);
    if (fd < 0) {
        perror("shm_open(writer)");
        return NULL;
    }

    if (ftruncate(fd, (off_t)sizeof(sw_shm_state_t)) < 0) {
        perror("ftruncate(shm)");
        close(fd);
        return NULL;
    }

    void *ptr = mmap(NULL, sizeof(sw_shm_state_t),
                     PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd); /* mmap 成功后即可安全关闭 fd，映射依然有效（Linux 系统编程常考点！） */

    if (ptr == MAP_FAILED) {
        perror("mmap(writer)");
        return NULL;
    }

    memset(ptr, 0, sizeof(sw_shm_state_t));
    return (sw_shm_state_t *)ptr;
}

const sw_shm_state_t *sw_shm_open_reader(const char *shm_name)
{
    int fd = shm_open(shm_name, O_RDONLY, 0666);
    if (fd < 0) {
        return NULL;
    }

    void *ptr = mmap(NULL, sizeof(sw_shm_state_t),
                     PROT_READ, MAP_SHARED, fd, 0);
    close(fd);

    if (ptr == MAP_FAILED) {
        return NULL;
    }
    return (const sw_shm_state_t *)ptr;
}

void sw_shm_close(const void *ptr, bool unlink_name, const char *shm_name)
{
    if (ptr) {
        munmap((void *)ptr, sizeof(sw_shm_state_t));
    }
    if (unlink_name && shm_name) {
        shm_unlink(shm_name);
    }
}

int sw_shm_read_snapshot(const sw_shm_state_t *shm, sw_shm_state_t *out_copy)
{
    if (!shm || !out_copy) {
        return -1;
    }

    for (int retry = 0; retry < 50; retry++) {
        uint64_t s1 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        if (s1 & 1ULL) {
            /* 奇数说明写者正在更新，稍作让步后重试 */
            usleep(100);
            continue;
        }
        memcpy(out_copy, shm, sizeof(*out_copy));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint64_t s2 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            return 0; /* 读前与读后序号一致且为偶数，快照完整无撕裂！ */
        }
    }
    return -1;
}

int sw_unix_server_listen(const char *sock_path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket(AF_UNIX)");
        return -1;
    }

    unlink(sock_path); /* 绑定前先清理旧残留 socket 文件 */

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind(AF_UNIX)");
        close(fd);
        return -1;
    }

    if (listen(fd, 16) < 0) {
        perror("listen(AF_UNIX)");
        close(fd);
        return -1;
    }
    return fd;
}

int sw_ipc_request_dp(const char *sock_path,
                      const sw_ipc_req_t *req,
                      sw_ipc_resp_t *resp)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    if (send(fd, req, sizeof(*req), 0) != (ssize_t)sizeof(*req)) {
        close(fd);
        return -1;
    }

    sw_ipc_resp_t local_resp;
    memset(&local_resp, 0, sizeof(local_resp));
    ssize_t n = recv(fd, &local_resp, sizeof(local_resp), MSG_WAITALL);
    close(fd);

    if (n != (ssize_t)sizeof(local_resp)) {
        return -1;
    }
    if (resp) {
        *resp = local_resp;
    }
    return local_resp.status;
}
