#ifndef MINISWITCH_DATAPLANE_L3_H
#define MINISWITCH_DATAPLANE_L3_H

#include "common/list.h"
#include "common/net_hdr.h"
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <pthread.h>

#define MAX_SVI_INTERFACES      32
#define MAX_STATIC_ROUTES       128
#define MAX_PENDING_PKTS        16
#define ARP_DEFAULT_AGING_SEC   120

/* 三层交换机向指定 VLAN 发送二层帧的函数指针回调（解耦 L3 与底层端口发送，便于独立单元测试） */
typedef void (*sw_l2_tx_vlan_fn)(void *ctx, uint16_t vlan_id,
                                 const uint8_t *untagged_pkt, size_t len);

/* SVI (Switch Virtual Interface, 如 Vlanif10: 192.168.10.254/24) */
typedef struct sw_svi {
    bool     valid;
    uint16_t vlan_id;
    uint32_t ip_addr;               /* 网络字节序 */
    uint32_t netmask;               /* 网络字节序 */
    uint8_t  prefix_len;
    uint8_t  mac[MAC_ADDR_LEN];     /* 该 SVI 的网关虚拟 MAC 地址 */
} sw_svi_t;

/* ARP 缓存表项 */
typedef struct sw_arp_entry {
    uint32_t    ip_addr;            /* 网络字节序 */
    uint8_t     mac[MAC_ADDR_LEN];
    uint16_t    vlan_id;
    time_t      last_seen;
    list_head_t node;
} sw_arp_entry_t;

/* IPv4 路由表项 (RIB/FIB) */
typedef struct sw_route_entry {
    bool     valid;
    uint32_t prefix;                /* 网络字节序 (已与 netmask 按位与) */
    uint32_t netmask;               /* 网络字节序 */
    uint8_t  prefix_len;            /* 0..32，用于最长前缀匹配 (LPM) */
    bool     is_connected;          /* true: 直连网段路由; false: 静态下一跳路由 */
    uint32_t next_hop_ip;           /* 网络字节序 (直连时为 0) */
    uint16_t egress_vlan;           /* 出接口对应的 SVI VLAN */
} sw_route_entry_t;

/* 等待 ARP 解析完成的暂存 IPv4 报文（保证跨网段第一包 Ping 不丢包） */
typedef struct sw_pending_pkt {
    bool     valid;
    uint32_t target_ip;             /* 等待解析的下一跳/目标 IP (网络字节序) */
    uint16_t egress_vlan;
    time_t   created_at;
    size_t   len;
    uint8_t  buf[1600];
} sw_pending_pkt_t;

typedef struct sw_l3_engine {
    sw_svi_t         svis[MAX_SVI_INTERFACES];
    sw_route_entry_t routes[MAX_STATIC_ROUTES];
    list_head_t      arp_list;
    size_t           arp_count;
    uint32_t         arp_aging_sec;
    sw_pending_pkt_t pending[MAX_PENDING_PKTS];
    pthread_rwlock_t rwlock;        /* 保护 SVI、路由表与 ARP 缓存并发读写 */
    sw_l2_tx_vlan_fn tx_fn;
    void            *tx_ctx;
} sw_l3_engine_t;

/* 前缀长度 (0..32) 转网络字节序子网掩码 */
uint32_t sw_prefix_len_to_mask(uint8_t prefix_len);

int  sw_l3_init(sw_l3_engine_t *l3, sw_l2_tx_vlan_fn tx_fn, void *tx_ctx);
void sw_l3_destroy(sw_l3_engine_t *l3);

/* 配置/删除 SVI 三层网关接口（自动生成/移除直连网段路由） */
int  sw_l3_add_svi(sw_l3_engine_t *l3, uint16_t vlan_id, uint32_t ip_net, uint8_t prefix_len);
int  sw_l3_del_svi(sw_l3_engine_t *l3, uint16_t vlan_id);

/* 添加/删除静态路由 */
int  sw_l3_add_static_route(sw_l3_engine_t *l3, uint32_t prefix_net,
                            uint8_t prefix_len, uint32_t next_hop_net);
int  sw_l3_del_static_route(sw_l3_engine_t *l3, uint32_t prefix_net, uint8_t prefix_len);

/* 最长前缀匹配 (Longest Prefix Match, LPM) 路由查表 */
bool sw_l3_route_lookup(sw_l3_engine_t *l3, uint32_t dst_ip_net, sw_route_entry_t *out_route);

/* 判断目的 MAC 是否命中当前 VLAN 的 SVI 网关 MAC（决定走二层交换还是上送三层路由引擎） */
bool sw_l3_is_svi_mac(sw_l3_engine_t *l3, uint16_t vlan_id, const uint8_t dst_mac[MAC_ADDR_LEN]);

/* 处理收到的 ARP 报文（学习发送者 ARP、触发暂存包发送、对请求本机网关 IP 的 ARP 进行单播代答） */
void sw_l3_handle_arp(sw_l3_engine_t *l3, uint16_t vlan_id, const uint8_t *pkt, size_t len);

/* 处理发往本机 SVI MAC 的 IPv4 报文（本机 ICMP Ping 应答 或 跨 VLAN 三层路由转发） */
void sw_l3_handle_ipv4(sw_l3_engine_t *l3, uint16_t ingress_vlan, uint8_t *pkt, size_t len);

/* 定时老化过期 ARP 表项与超时未决缓存报文 */
size_t sw_l3_age_sweep(sw_l3_engine_t *l3);

#endif /* MINISWITCH_DATAPLANE_L3_H */
