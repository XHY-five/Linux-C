#ifndef MINISWITCH_COMMON_IPC_PROTO_H
#define MINISWITCH_COMMON_IPC_PROTO_H

#include "common/net_hdr.h"
#include "dataplane/port.h"
#include "dataplane/vlan.h"
#include <stdint.h>
#include <stdbool.h>
#include <net/if.h>

/* Linux IPC 路径定义 */
#define SW_SHM_NAME             "/miniswitch_shm"
#define SW_DP_SOCK_PATH         "/tmp/miniswitch_dp.sock"
#define SW_CTRL_CLI_SOCK_PATH   "/tmp/miniswitch_ctrl.sock"

#define SHM_MAX_FDB_EXPORT      256
#define SHM_MAX_ARP_EXPORT      128
#define SHM_MAX_VLAN_EXPORT     64
#define SHM_MAX_SVI_EXPORT      32
#define SHM_MAX_ROUTE_EXPORT    128

/* ==================== 1. POSIX 共享内存状态快照结构体 ==================== */

typedef struct shm_port_info {
    uint32_t port_id;
    char     ifname[IFNAMSIZ];
    uint8_t  mac[MAC_ADDR_LEN];
    uint8_t  mode;                  /* 0: ACCESS, 1: TRUNK */
    uint16_t pvid;
    uint64_t rx_pkts;
    uint64_t tx_pkts;
} shm_port_info_t;

typedef struct shm_vlan_info {
    uint16_t vlan_id;
    uint32_t member_port_mask;
} shm_vlan_info_t;

typedef struct shm_fdb_info {
    uint16_t vlan_id;
    uint8_t  mac[MAC_ADDR_LEN];
    uint32_t port_id;
    bool     is_static;
    uint32_t age_sec;
} shm_fdb_info_t;

typedef struct shm_svi_info {
    uint16_t vlan_id;
    uint32_t ip_addr;
    uint8_t  prefix_len;
    uint8_t  mac[MAC_ADDR_LEN];
} shm_svi_info_t;

typedef struct shm_arp_info {
    uint32_t ip_addr;
    uint8_t  mac[MAC_ADDR_LEN];
    uint16_t vlan_id;
    uint32_t age_sec;
} shm_arp_info_t;

typedef struct shm_route_info {
    uint32_t prefix;
    uint8_t  prefix_len;
    bool     is_connected;
    uint32_t next_hop_ip;
    uint16_t egress_vlan;
} shm_route_info_t;

/*
 * [Linux 高性能共享内存技巧] 顺序锁 (SeqLock) 无锁读快照：
 * - 写者 (sw_dataplane) 更新前将 seq 原子加 1 变为奇数，写完再原子加 1 变为偶数；
 * - 读者 (sw_ctrlplane) 读取前后检查 seq 为相等的偶数即可确保读到一致性快照，无需跨进程互斥锁阻塞转发面！
 */
typedef struct sw_shm_state {
    uint64_t         seq;
    uint32_t         dp_pid;
    uint64_t         uptime_sec;

    uint32_t         num_ports;
    shm_port_info_t  ports[MAX_SW_PORTS];

    uint32_t         num_vlans;
    shm_vlan_info_t  vlans[SHM_MAX_VLAN_EXPORT];

    uint32_t         num_fdbs;
    shm_fdb_info_t   fdbs[SHM_MAX_FDB_EXPORT];

    uint32_t         num_svis;
    shm_svi_info_t   svis[SHM_MAX_SVI_EXPORT];

    uint32_t         num_arps;
    shm_arp_info_t   arps[SHM_MAX_ARP_EXPORT];

    uint32_t         num_routes;
    shm_route_info_t routes[SHM_MAX_ROUTE_EXPORT];
} sw_shm_state_t;

/* ==================== 2. Unix Domain Socket 控制指令协议 ==================== */

typedef enum sw_ipc_cmd {
    SW_IPC_CMD_PING = 0,
    SW_IPC_CMD_VLAN_CREATE,
    SW_IPC_CMD_VLAN_DELETE,
    SW_IPC_CMD_PORT_SET_ACCESS,
    SW_IPC_CMD_PORT_SET_TRUNK,
    SW_IPC_CMD_FDB_ADD_STATIC,
    SW_IPC_CMD_FDB_FLUSH,
    SW_IPC_CMD_SVI_ADD,
    SW_IPC_CMD_SVI_DEL,
    SW_IPC_CMD_ROUTE_ADD,
    SW_IPC_CMD_ROUTE_DEL
} sw_ipc_cmd_t;

typedef struct sw_ipc_req {
    uint32_t cmd;                   /* sw_ipc_cmd_t */
    uint32_t port_id;
    uint16_t vlan_id;
    uint8_t  prefix_len;
    uint32_t ip_addr;               /* 网络字节序 */
    uint32_t next_hop_ip;           /* 网络字节序 */
    uint8_t  mac[MAC_ADDR_LEN];
    uint64_t vlan_bmp[VLAN_BITMAP_WORDS];
} sw_ipc_req_t;

typedef struct sw_ipc_resp {
    int32_t  status;                /* 0 成功, <0 失败 */
    char     msg[128];
} sw_ipc_resp_t;

/* 共享内存与 Unix Socket 辅助 API (定义在 src/common/ipc_shm.c) */
sw_shm_state_t       *sw_shm_create_writer(const char *shm_name);
const sw_shm_state_t *sw_shm_open_reader(const char *shm_name);
void                  sw_shm_close(const void *ptr, bool unlink_name, const char *shm_name);

/* 读取共享内存的一致性副本（利用 SeqLock 重试机制） */
int                   sw_shm_read_snapshot(const sw_shm_state_t *shm, sw_shm_state_t *out_copy);

/* 创建并监听 Unix Domain Socket 服务端 */
int                   sw_unix_server_listen(const char *sock_path);

/* 客户端向转发面发送一条同步 RPC 请求 */
int                   sw_ipc_request_dp(const char *sock_path,
                                        const sw_ipc_req_t *req,
                                        sw_ipc_resp_t *resp);

#endif /* MINISWITCH_COMMON_IPC_PROTO_H */
