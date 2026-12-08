#include "dataplane/port.h"
#include "dataplane/vlan.h"
#include "dataplane/fdb.h"
#include "dataplane/l3.h"
#include "common/ipc_proto.h"
#include "common/net_hdr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/socket.h>

static volatile sig_atomic_t g_running = 1;

typedef enum ep_source_type {
    EP_SRC_PORT = 0,
    EP_SRC_IPC  = 1
} ep_source_type_t;

typedef struct ep_source {
    ep_source_type_t type;
    sw_port_t       *port;
} ep_source_t;

/* 软交换机转发面全局上下文 */
typedef struct sw_dataplane {
    sw_port_t        ports[MAX_SW_PORTS];
    size_t           num_ports;
    sw_vlan_table_t  vlan_tbl;
    sw_fdb_table_t   fdb_tbl;
    sw_l3_engine_t   l3_eng;
    pthread_mutex_t  cfg_lock;      /* 保护端口/VLAN 配置变更与收包路径并发 */
    int              ipc_listen_fd;
    sw_shm_state_t  *shm;
    time_t           boot_mono_sec;
    bool             verbose;
} sw_dataplane_t;

static time_t dp_now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static void handle_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

static int setup_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0) {
        perror("sigaction");
        return -1;
    }
    signal(SIGPIPE, SIG_IGN);
    return 0;
}

static sw_port_t *find_port_by_id(sw_dataplane_t *dp, uint32_t port_id)
{
    for (size_t i = 0; i < dp->num_ports; i++) {
        if (dp->ports[i].port_id == port_id) {
            return &dp->ports[i];
        }
    }
    return NULL;
}

/*
 * 在指定 VLAN 内转发无标签标准以太网帧 (in_port_id == 0 表示由本机三层引擎主动发出的帧)：
 * 1. 若目的 MAC 为单播且在 FDB 中命中唯一出端口 -> 仅向该单播端口进行 Egress VLAN 封装发送；
 * 2. 若目的 MAC 为广播/组播或未知单播 -> 向该 VLAN 内除入端口外的所有成员端口泛洪！
 */
static void dp_vlan_forward_frame(sw_dataplane_t *dp, uint16_t vid,
                                  uint32_t in_port_id,
                                  const uint8_t *untagged_pkt, size_t len)
{
    if (len < ETH_HDR_LEN) {
        return;
    }
    const eth_hdr_t *eth = (const eth_hdr_t *)untagged_pkt;
    uint8_t tx_buf[MAX_PKT_SIZE];

    uint32_t dst_port_id = 0;
    if (mac_is_unicast(eth->dst_mac) &&
        sw_fdb_lookup(&dp->fdb_tbl, vid, eth->dst_mac, &dst_port_id)) {
        /* 水平分割过滤：目标设备就在入端口同一侧，无需转发 */
        if (dst_port_id == in_port_id) {
            return;
        }
        sw_port_t *out_p = find_port_by_id(dp, dst_port_id);
        if (out_p) {
            ssize_t tx_len = sw_vlan_egress_prepare(&dp->vlan_tbl, out_p, vid,
                                                    untagged_pkt, len,
                                                    tx_buf, sizeof(tx_buf));
            if (tx_len > 0) {
                sw_port_send(out_p, tx_buf, (size_t)tx_len);
            }
        }
        return;
    }

    /* 广播 / 组播 / 未知单播：在所属 VLAN 域内泛洪 */
    for (size_t i = 0; i < dp->num_ports; i++) {
        sw_port_t *out_p = &dp->ports[i];
        if (out_p->port_id == in_port_id) {
            continue;
        }
        ssize_t tx_len = sw_vlan_egress_prepare(&dp->vlan_tbl, out_p, vid,
                                                untagged_pkt, len,
                                                tx_buf, sizeof(tx_buf));
        if (tx_len > 0) {
            sw_port_send(out_p, tx_buf, (size_t)tx_len);
        }
    }
}

/* 供三层路由引擎 (l3.c) 发包使用的回调函数 */
static void l3_tx_vlan_callback(void *ctx, uint16_t vlan_id,
                                const uint8_t *untagged_pkt, size_t len)
{
    sw_dataplane_t *dp = (sw_dataplane_t *)ctx;
    dp_vlan_forward_frame(dp, vlan_id, 0, untagged_pkt, len);
}

/* 交换机完整入向报文处理流水线 (Ingress Pipeline) */
static void dp_process_packet(sw_dataplane_t *dp, sw_port_t *in_port,
                              uint8_t *pkt, size_t len)
{
    if (dp->verbose) {
        pkt_dump_summary(in_port->ifname, pkt, len);
    }

    pthread_mutex_lock(&dp->cfg_lock);

    /* Stage 1: Ingress VLAN 准入检查与标签剥离归一化 */
    uint16_t vid = 0;
    ssize_t norm_len = sw_vlan_ingress_process(&dp->vlan_tbl, in_port, pkt, len, &vid);
    if (norm_len < (ssize_t)ETH_HDR_LEN) {
        pthread_mutex_unlock(&dp->cfg_lock);
        return;
    }

    eth_hdr_t *eth = (eth_hdr_t *)pkt;
    uint16_t etype = ntohs(eth->ether_type);

    /* Stage 2: L2 源 MAC 地址自学习 */
    sw_fdb_learn(&dp->fdb_tbl, vid, eth->src_mac, in_port->port_id, false);

    /* Stage 3: ARP 监听与本机 SVI 网关 ARP 代答 */
    if (etype == ETH_TYPE_ARP) {
        sw_l3_handle_arp(&dp->l3_eng, vid, pkt, (size_t)norm_len);
        /* 若目的 MAC 是网关单播 MAC 则已经由三层消费；若是广播 ARP 请求，仍需在同 VLAN 内二层泛洪！ */
        if (sw_l3_is_svi_mac(&dp->l3_eng, vid, eth->dst_mac)) {
            pthread_mutex_unlock(&dp->cfg_lock);
            return;
        }
    }

    /* Stage 4: 判断是否命中当前 VLAN 的三层 SVI 网关虚拟 MAC */
    if (etype == ETH_TYPE_IPV4 && sw_l3_is_svi_mac(&dp->l3_eng, vid, eth->dst_mac)) {
        sw_l3_handle_ipv4(&dp->l3_eng, vid, pkt, (size_t)norm_len);
        pthread_mutex_unlock(&dp->cfg_lock);
        return;
    }

    /* Stage 5: 标准二层同 VLAN 查表转发或泛洪 */
    dp_vlan_forward_frame(dp, vid, in_port->port_id, pkt, (size_t)norm_len);

    pthread_mutex_unlock(&dp->cfg_lock);
}

/* 将当前运行状态同步导出到 POSIX 共享内存（使用 SeqLock 偶数/奇数原子序号防读撕裂） */
static void dp_sync_shm_snapshot(sw_dataplane_t *dp)
{
    if (!dp->shm) {
        return;
    }
    sw_shm_state_t *shm = dp->shm;
    time_t now = dp_now_sec();

    /* 写开始：seq 原子 +1 变为奇数 */
    __atomic_fetch_add(&shm->seq, 1ULL, __ATOMIC_ACQ_REL);

    shm->dp_pid     = (uint32_t)getpid();
    shm->uptime_sec = (uint64_t)(now - dp->boot_mono_sec);

    pthread_mutex_lock(&dp->cfg_lock);

    /* 1. 端口信息 */
    shm->num_ports = (uint32_t)dp->num_ports;
    for (size_t i = 0; i < dp->num_ports; i++) {
        shm->ports[i].port_id = dp->ports[i].port_id;
        snprintf(shm->ports[i].ifname, IFNAMSIZ, "%s", dp->ports[i].ifname);
        memcpy(shm->ports[i].mac, dp->ports[i].mac, MAC_ADDR_LEN);
        shm->ports[i].mode    = (uint8_t)dp->ports[i].mode;
        shm->ports[i].pvid    = dp->ports[i].pvid;
        shm->ports[i].rx_pkts = dp->ports[i].rx_pkts;
        shm->ports[i].tx_pkts = dp->ports[i].tx_pkts;
    }

    /* 2. VLAN 列表 */
    uint32_t vcnt = 0;
    for (uint16_t v = 1; v <= MAX_VLAN_ID && vcnt < SHM_MAX_VLAN_EXPORT; v++) {
        if (dp->vlan_tbl.vlans[v].valid) {
            shm->vlans[vcnt].vlan_id          = v;
            shm->vlans[vcnt].member_port_mask = dp->vlan_tbl.vlans[v].member_port_mask;
            vcnt++;
        }
    }
    shm->num_vlans = vcnt;

    pthread_mutex_unlock(&dp->cfg_lock);

    /* 3. FDB 转发表快照 */
    uint32_t fcnt = 0;
    pthread_rwlock_rdlock(&dp->fdb_tbl.rwlock);
    for (int b = 0; b < FDB_HASH_BUCKETS && fcnt < SHM_MAX_FDB_EXPORT; b++) {
        sw_fdb_entry_t *pos = NULL;
        list_for_each_entry(pos, &dp->fdb_tbl.buckets[b], hash_node) {
            if (fcnt >= SHM_MAX_FDB_EXPORT) {
                break;
            }
            shm->fdbs[fcnt].vlan_id   = pos->vlan_id;
            memcpy(shm->fdbs[fcnt].mac, pos->mac, MAC_ADDR_LEN);
            shm->fdbs[fcnt].port_id   = pos->port_id;
            shm->fdbs[fcnt].is_static = pos->is_static;
            shm->fdbs[fcnt].age_sec   = (uint32_t)(now - pos->last_seen);
            fcnt++;
        }
    }
    pthread_rwlock_unlock(&dp->fdb_tbl.rwlock);
    shm->num_fdbs = fcnt;

    /* 4. SVI / ARP / 路由表快照 */
    uint32_t scnt = 0, acnt = 0, rcnt = 0;
    pthread_rwlock_rdlock(&dp->l3_eng.rwlock);
    for (int i = 0; i < MAX_SVI_INTERFACES && scnt < SHM_MAX_SVI_EXPORT; i++) {
        if (dp->l3_eng.svis[i].valid) {
            shm->svis[scnt].vlan_id    = dp->l3_eng.svis[i].vlan_id;
            shm->svis[scnt].ip_addr    = dp->l3_eng.svis[i].ip_addr;
            shm->svis[scnt].prefix_len = dp->l3_eng.svis[i].prefix_len;
            memcpy(shm->svis[scnt].mac, dp->l3_eng.svis[i].mac, MAC_ADDR_LEN);
            scnt++;
        }
    }
    sw_arp_entry_t *apos = NULL;
    list_for_each_entry(apos, &dp->l3_eng.arp_list, node) {
        if (acnt >= SHM_MAX_ARP_EXPORT) {
            break;
        }
        shm->arps[acnt].ip_addr = apos->ip_addr;
        memcpy(shm->arps[acnt].mac, apos->mac, MAC_ADDR_LEN);
        shm->arps[acnt].vlan_id = apos->vlan_id;
        shm->arps[acnt].age_sec = (uint32_t)(now - apos->last_seen);
        acnt++;
    }
    for (int i = 0; i < MAX_STATIC_ROUTES && rcnt < SHM_MAX_ROUTE_EXPORT; i++) {
        if (dp->l3_eng.routes[i].valid) {
            shm->routes[rcnt].prefix       = dp->l3_eng.routes[i].prefix;
            shm->routes[rcnt].prefix_len   = dp->l3_eng.routes[i].prefix_len;
            shm->routes[rcnt].is_connected = dp->l3_eng.routes[i].is_connected;
            shm->routes[rcnt].next_hop_ip  = dp->l3_eng.routes[i].next_hop_ip;
            shm->routes[rcnt].egress_vlan  = dp->l3_eng.routes[i].egress_vlan;
            rcnt++;
        }
    }
    pthread_rwlock_unlock(&dp->l3_eng.rwlock);

    shm->num_svis   = scnt;
    shm->num_arps   = acnt;
    shm->num_routes = rcnt;

    /* 写结束：seq 再原子 +1 恢复为偶数 */
    __atomic_fetch_add(&shm->seq, 1ULL, __ATOMIC_RELEASE);
}

/*
 * [Linux 多线程考点] 独立后台老化与共享内存状态同步线程
 * 每秒唤醒一次，执行 FDB 与 ARP 表项老化清理，并将最新快照刷入共享内存。
 */
static void *dp_aging_thread_fn(void *arg)
{
    sw_dataplane_t *dp = (sw_dataplane_t *)arg;
    while (g_running) {
        sw_fdb_age_sweep(&dp->fdb_tbl);
        sw_l3_age_sweep(&dp->l3_eng);
        dp_sync_shm_snapshot(dp);

        for (int i = 0; i < 10 && g_running; i++) {
            usleep(100000); /* 100ms * 10 = 1s，细粒度检查退出标志避免 join 卡顿 */
        }
    }
    return NULL;
}

/* 处理来自控制面 (libsai_vswitch.so) 的 Unix Domain Socket 配置请求 */
static void dp_handle_ipc_client(sw_dataplane_t *dp)
{
    int cfd = accept(dp->ipc_listen_fd, NULL, NULL);
    if (cfd < 0) {
        return;
    }

    sw_ipc_req_t req;
    sw_ipc_resp_t resp;
    memset(&resp, 0, sizeof(resp));

    if (recv(cfd, &req, sizeof(req), MSG_WAITALL) != (ssize_t)sizeof(req)) {
        close(cfd);
        return;
    }

    pthread_mutex_lock(&dp->cfg_lock);
    int rc = -1;

    switch ((sw_ipc_cmd_t)req.cmd) {
    case SW_IPC_CMD_PING:
        rc = 0;
        snprintf(resp.msg, sizeof(resp.msg), "PONG");
        break;
    case SW_IPC_CMD_VLAN_CREATE:
        rc = sw_vlan_create(&dp->vlan_tbl, req.vlan_id);
        break;
    case SW_IPC_CMD_VLAN_DELETE:
        rc = sw_vlan_delete(&dp->vlan_tbl, req.vlan_id);
        break;
    case SW_IPC_CMD_PORT_SET_ACCESS: {
        sw_port_t *p = find_port_by_id(dp, req.port_id);
        rc = p ? sw_vlan_set_port_access(&dp->vlan_tbl, p, req.vlan_id) : -1;
        break;
    }
    case SW_IPC_CMD_PORT_SET_TRUNK: {
        sw_port_t *p = find_port_by_id(dp, req.port_id);
        rc = p ? sw_vlan_set_port_trunk(&dp->vlan_tbl, p, req.vlan_id, req.vlan_bmp) : -1;
        break;
    }
    case SW_IPC_CMD_FDB_ADD_STATIC:
        rc = sw_fdb_learn(&dp->fdb_tbl, req.vlan_id, req.mac, req.port_id, true);
        break;
    case SW_IPC_CMD_FDB_FLUSH:
        sw_fdb_flush_dynamic(&dp->fdb_tbl);
        rc = 0;
        break;
    case SW_IPC_CMD_SVI_ADD:
        if (sw_vlan_exists(&dp->vlan_tbl, req.vlan_id)) {
            rc = sw_l3_add_svi(&dp->l3_eng, req.vlan_id, req.ip_addr, req.prefix_len);
        }
        break;
    case SW_IPC_CMD_SVI_DEL:
        rc = sw_l3_del_svi(&dp->l3_eng, req.vlan_id);
        break;
    case SW_IPC_CMD_ROUTE_ADD:
        rc = sw_l3_add_static_route(&dp->l3_eng, req.ip_addr, req.prefix_len, req.next_hop_ip);
        break;
    case SW_IPC_CMD_ROUTE_DEL:
        rc = sw_l3_del_static_route(&dp->l3_eng, req.ip_addr, req.prefix_len);
        break;
    default:
        rc = -1;
        break;
    }

    pthread_mutex_unlock(&dp->cfg_lock);

    /* 配置更新后立即刷新一次共享内存快照，让 CLI show 命令零延迟看到新状态 */
    dp_sync_shm_snapshot(dp);

    resp.status = rc;
    if (resp.msg[0] == '\0') {
        snprintf(resp.msg, sizeof(resp.msg), "%s", (rc == 0) ? "OK" : "ERROR");
    }
    (void)send(cfd, &resp, sizeof(resp), 0);
    close(cfd);
}

int main(int argc, char *argv[])
{
    bool verbose = true;
    int arg_idx = 1;
    if (argc > 1 && strcmp(argv[1], "-q") == 0) {
        verbose = false;
        arg_idx++;
    }

    if (argc - arg_idx < 2) {
        fprintf(stderr, "用法: sudo %s [-q] <port1> <port2> [port3 ...]\n", argv[0]);
        return EXIT_FAILURE;
    }

    size_t num_ports = (size_t)(argc - arg_idx);
    if (num_ports > MAX_SW_PORTS) {
        fprintf(stderr, "端口数量超过上限 %d\n", MAX_SW_PORTS);
        return EXIT_FAILURE;
    }

    if (setup_signals() < 0) {
        return EXIT_FAILURE;
    }

    sw_dataplane_t *dp = calloc(1, sizeof(*dp));
    if (!dp) {
        return EXIT_FAILURE;
    }
    dp->verbose       = verbose;
    dp->ipc_listen_fd = -1;
    dp->boot_mono_sec = dp_now_sec();
    pthread_mutex_init(&dp->cfg_lock, NULL);

    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        perror("epoll_create1");
        free(dp);
        return EXIT_FAILURE;
    }

    ep_source_t port_srcs[MAX_SW_PORTS];
    ep_source_t ipc_src = { .type = EP_SRC_IPC, .port = NULL };

    for (size_t i = 0; i < num_ports; i++) {
        if (sw_port_open(&dp->ports[i], (uint32_t)(i + 1), argv[arg_idx + (int)i]) < 0) {
            goto cleanup;
        }
        dp->num_ports++;

        port_srcs[i].type = EP_SRC_PORT;
        port_srcs[i].port = &dp->ports[i];

        struct epoll_event ev = { .events = EPOLLIN, .data.ptr = &port_srcs[i] };
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, dp->ports[i].raw_fd, &ev) < 0) {
            perror("epoll_ctl(port)");
            goto cleanup;
        }
    }

    /* 初始化 VLAN、FDB 和 L3 路由子系统 */
    sw_vlan_init(&dp->vlan_tbl, dp->ports, dp->num_ports);
    sw_fdb_init(&dp->fdb_tbl, FDB_DEFAULT_AGING_SEC);
    sw_l3_init(&dp->l3_eng, l3_tx_vlan_callback, dp);

    /* 初始化共享内存与控制面 Unix Socket 监听 */
    dp->shm = sw_shm_create_writer(SW_SHM_NAME);
    dp->ipc_listen_fd = sw_unix_server_listen(SW_DP_SOCK_PATH);
    if (!dp->shm || dp->ipc_listen_fd < 0) {
        fprintf(stderr, "创建共享内存或 IPC Socket 失败\n");
        goto cleanup;
    }

    struct epoll_event ipc_ev = { .events = EPOLLIN, .data.ptr = &ipc_src };
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, dp->ipc_listen_fd, &ipc_ev) < 0) {
        perror("epoll_ctl(ipc)");
        goto cleanup;
    }

    dp_sync_shm_snapshot(dp);

    /* 启动后台定时老化与共享内存同步线程 */
    pthread_t aging_tid;
    if (pthread_create(&aging_tid, NULL, dp_aging_thread_fn, dp) != 0) {
        perror("pthread_create(aging)");
        goto cleanup;
    }

    printf("[sw_dataplane] L2/L3 转发引擎已就绪 (pid=%d, ports=%zu, ipc=%s, shm=%s)\n",
           getpid(), dp->num_ports, SW_DP_SOCK_PATH, SW_SHM_NAME);
    fflush(stdout);

    struct epoll_event events[MAX_SW_PORTS + 2];
    uint8_t pkt_buf[MAX_PKT_SIZE];

    while (g_running) {
        int nfds = epoll_wait(epfd, events, MAX_SW_PORTS + 2, 500);
        if (nfds < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < nfds; i++) {
            ep_source_t *src = (ep_source_t *)events[i].data.ptr;
            if (src->type == EP_SRC_IPC) {
                dp_handle_ipc_client(dp);
            } else {
                while (g_running) {
                    ssize_t pkt_len = sw_port_recv(src->port, pkt_buf, sizeof(pkt_buf));
                    if (pkt_len <= 0) {
                        break;
                    }
                    dp_process_packet(dp, src->port, pkt_buf, (size_t)pkt_len);
                }
            }
        }
    }

    pthread_join(aging_tid, NULL);

    printf("\n[sw_dataplane] 优雅退出，端口收发统计:\n");
    for (size_t i = 0; i < dp->num_ports; i++) {
        printf("  Port %u (%-6s): RX=%lu, TX=%lu\n",
               dp->ports[i].port_id, dp->ports[i].ifname,
               (unsigned long)dp->ports[i].rx_pkts,
               (unsigned long)dp->ports[i].tx_pkts);
    }

cleanup:
    if (dp->ipc_listen_fd >= 0) {
        close(dp->ipc_listen_fd);
        unlink(SW_DP_SOCK_PATH);
    }
    if (dp->shm) {
        sw_shm_close(dp->shm, true, SW_SHM_NAME);
    }
    sw_l3_destroy(&dp->l3_eng);
    sw_fdb_destroy(&dp->fdb_tbl);
    for (size_t i = 0; i < dp->num_ports; i++) {
        sw_port_close(&dp->ports[i]);
    }
    pthread_mutex_destroy(&dp->cfg_lock);
    close(epfd);
    int exit_code = (dp->num_ports == num_ports) ? EXIT_SUCCESS : EXIT_FAILURE;
    free(dp);
    return exit_code;
}
