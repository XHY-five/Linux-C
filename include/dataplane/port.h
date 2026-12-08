#ifndef MINISWITCH_DATAPLANE_PORT_H
#define MINISWITCH_DATAPLANE_PORT_H

#include "common/net_hdr.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <net/if.h>

#define MAX_SW_PORTS    16
#define MAX_PKT_SIZE    2048

/* 交换机端口 VLAN 模式（为 Step 2 预留） */
typedef enum sw_port_mode {
    SW_PORT_MODE_ACCESS = 0,
    SW_PORT_MODE_TRUNK  = 1
} sw_port_mode_t;

/* 交换机物理/虚拟网口抽象结构体 */
typedef struct sw_port {
    uint32_t       port_id;                 /* 交换机内部逻辑端口号: 1..N */
    char           ifname[IFNAMSIZ];        /* Linux 网卡名，如 swp1 */
    int            ifindex;                 /* Linux 内核接口索引 */
    int            raw_fd;                  /* AF_PACKET 原始套接字 fd */
    uint8_t        mac[MAC_ADDR_LEN];       /* 端口自身 MAC 地址 */
    sw_port_mode_t mode;                    /* Access 或 Trunk */
    uint16_t       pvid;                    /* 默认 VLAN ID (默认 1) */
    uint64_t       rx_pkts;                 /* 收包计数 */
    uint64_t       tx_pkts;                 /* 发包计数 */
} sw_port_t;

/* 打开网卡的 AF_PACKET 原始套接字，开启混杂模式与非阻塞 I/O */
int     sw_port_open(sw_port_t *port, uint32_t port_id, const char *ifname);

/* 从端口读取一帧完整二层以太网报文（自动处理内核 VLAN Tag 卸载还原与过滤本机外发包）
 * 返回值: >0 报文长度; 0 当前无可读入向报文; <0 出错 */
ssize_t sw_port_recv(sw_port_t *port, uint8_t *buf, size_t max_len);

/* 从指定端口发送一帧原始二层以太网报文 */
ssize_t sw_port_send(sw_port_t *port, const uint8_t *buf, size_t len);

/* 关闭端口套接字 */
void    sw_port_close(sw_port_t *port);

#endif /* MINISWITCH_DATAPLANE_PORT_H */
