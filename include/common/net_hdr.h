#ifndef MINISWITCH_COMMON_NET_HDR_H
#define MINISWITCH_COMMON_NET_HDR_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <arpa/inet.h>

/*
 * ============================================================================
 * L2 / L3 网络协议头纯 C 定义
 *
 * [笔试考点 1] 结构体字节对齐：
 * 编译器默认按自然边界对齐插入填充字节 (padding)，解析网络字节流时必须使用
 * __attribute__((packed)) 取消自动填充，确保结构体内存布局与线速报文 1:1 严格对应！
 *
 * [笔试考点 2] 网络字节序 (Big-Endian 大端) vs 主机字节序 (x86_64 为 Little-Endian 小端)：
 * 所有跨字节字段（uint16_t / uint32_t）在线路上均为大端序，读取比较或运算前必须用
 * ntohs() / ntohl() 转为主机序，写回报文前必须用 htons() / htonl() 转为网络序！
 * ============================================================================
 */

#define MAC_ADDR_LEN        6
#define ETH_HDR_LEN         14
#define VLAN_TAG_LEN        4
#define IPV4_MIN_HDR_LEN    20

/* 常见 EtherType 协议号 (主机序常量，比较时配合 ntohs) */
#define ETH_TYPE_IPV4       0x0800
#define ETH_TYPE_ARP        0x0806
#define ETH_TYPE_8021Q      0x8100
#define ETH_TYPE_IPV6       0x86DD

/* ARP 操作码 */
#define ARP_OP_REQUEST      1
#define ARP_OP_REPLY        2

/* IP 协议号 */
#define IP_PROTO_ICMP       1
#define IP_PROTO_TCP        6
#define IP_PROTO_UDP        17

/* ICMP 类型 */
#define ICMP_TYPE_ECHO_REPLY    0
#define ICMP_TYPE_ECHO_REQUEST  8

/* 1. 以太网二层帧头 (14 Bytes) */
typedef struct __attribute__((packed)) eth_hdr {
    uint8_t  dst_mac[MAC_ADDR_LEN];
    uint8_t  src_mac[MAC_ADDR_LEN];
    uint16_t ether_type;            /* 网络字节序: 0x0800 IPv4, 0x0806 ARP, 0x8100 VLAN */
} eth_hdr_t;

/*
 * 2. IEEE 802.1Q VLAN 标签头 (4 Bytes，紧跟在 src_mac 之后，当外层 ether_type == 0x8100 时存在)
 * TCI (Tag Control Information, 16 bits) 位域结构:
 *   Bit [15:13] PCP (Priority Code Point, 3 bits 优先级)
 *   Bit [12]    DEI (Drop Eligible Indicator, 1 bit 丢弃优先级)
 *   Bit [11:0]  VID (VLAN Identifier, 12 bits -> 范围 0~4095，其中 0 和 4095 保留，有效 VLAN 1~4094)
 */
typedef struct __attribute__((packed)) vlan_hdr {
    uint16_t tci;                   /* 网络字节序: PCP(3b) | DEI(1b) | VID(12b) */
    uint16_t inner_ether_type;      /* 网络字节序: 真正的内层协议号，如 0x0800 / 0x0806 */
} vlan_hdr_t;

/* [笔试位运算必考宏] 从主机序 TCI 中提取/构造 VLAN 字段 */
#define VLAN_VID_MASK           0x0FFFU
#define VLAN_TCI_GET_VID(tci_h) ((uint16_t)((tci_h) & VLAN_VID_MASK))
#define VLAN_TCI_GET_PCP(tci_h) ((uint8_t)(((tci_h) >> 13) & 0x07U))
#define VLAN_TCI_GET_DEI(tci_h) ((uint8_t)(((tci_h) >> 12) & 0x01U))
#define VLAN_TCI_MAKE(pcp, dei, vid) \
    ((uint16_t)((((uint16_t)(pcp) & 0x07U) << 13) | \
                (((uint16_t)(dei) & 0x01U) << 12) | \
                ((uint16_t)(vid) & VLAN_VID_MASK)))

/* 3. ARP 报文头 (28 Bytes, RFC 826) */
typedef struct __attribute__((packed)) arp_hdr {
    uint16_t hw_type;               /* 硬件类型: 以太网为 1 */
    uint16_t proto_type;            /* 协议类型: IPv4 为 0x0800 */
    uint8_t  hw_len;                /* MAC 长度: 6 */
    uint8_t  proto_len;             /* IP 长度: 4 */
    uint16_t opcode;                /* 1: ARP Request, 2: ARP Reply */
    uint8_t  sender_mac[MAC_ADDR_LEN];
    uint32_t sender_ip;             /* 网络字节序 */
    uint8_t  target_mac[MAC_ADDR_LEN];
    uint32_t target_ip;             /* 网络字节序 */
} arp_hdr_t;

/* 4. IPv4 首部 (标准 20 Bytes，不含可选字段, RFC 791) */
typedef struct __attribute__((packed)) ipv4_hdr {
    uint8_t  ver_ihl;               /* 高 4 位 Version (4)，低 4 位 IHL (首部长度，单位为 4 字节) */
    uint8_t  tos;                   /* DSCP / ECN 服务类型 */
    uint16_t total_len;             /* 首部 + 数据总字节数 */
    uint16_t id;                    /* 分片标识 */
    uint16_t frag_off;              /* 高 3 位 Flags (DF/MF) + 低 13 位片偏移 */
    uint8_t  ttl;                   /* 生存时间 Time To Live (每经过一台三层路由器/交换机减 1) */
    uint8_t  protocol;              /* 上层协议: 1 ICMP, 6 TCP, 17 UDP */
    uint16_t hdr_checksum;          /* IP 首部校验和 (仅校验 IP 首部，每跳 TTL 减 1 后必须重算！) */
    uint32_t src_ip;                /* 网络字节序 */
    uint32_t dst_ip;                /* 网络字节序 */
} ipv4_hdr_t;

#define IPV4_GET_VER(ver_ihl)       (((ver_ihl) >> 4) & 0x0FU)
#define IPV4_GET_HDR_LEN(ver_ihl)   (((ver_ihl) & 0x0FU) * 4U)

/* 5. ICMP Echo (Ping) 首部 (8 Bytes, RFC 792) */
typedef struct __attribute__((packed)) icmp_hdr {
    uint8_t  type;                  /* 8: Echo Request, 0: Echo Reply */
    uint8_t  code;                  /* 0 */
    uint16_t checksum;              /* 覆盖整个 ICMP 首部 + 载荷数据的校验和 */
    uint16_t id;
    uint16_t seq;
} icmp_hdr_t;

/* 编译期静态断言：确保所有协议头没有任何编译器填充字节 */
_Static_assert(sizeof(eth_hdr_t)  == 14, "eth_hdr_t must be 14 bytes");
_Static_assert(sizeof(vlan_hdr_t) == 4,  "vlan_hdr_t must be 4 bytes");
_Static_assert(sizeof(arp_hdr_t)  == 28, "arp_hdr_t must be 28 bytes");
_Static_assert(sizeof(ipv4_hdr_t) == 20, "ipv4_hdr_t must be 20 bytes");
_Static_assert(sizeof(icmp_hdr_t) == 8,  "icmp_hdr_t must be 8 bytes");

/* MAC 地址辅助判断（笔试常考：如何判断广播 MAC、组播 MAC？） */
static inline bool mac_is_broadcast(const uint8_t mac[MAC_ADDR_LEN])
{
    return (mac[0] & mac[1] & mac[2] & mac[3] & mac[4] & mac[5]) == 0xFF;
}

/* IEEE 802.3 规定：目的 MAC 第一个字节的最低位 (I/G bit) 为 1 代表组播/广播，为 0 代表单播 */
static inline bool mac_is_multicast(const uint8_t mac[MAC_ADDR_LEN])
{
    return (mac[0] & 0x01U) != 0;
}

static inline bool mac_is_unicast(const uint8_t mac[MAC_ADDR_LEN])
{
    return (mac[0] & 0x01U) == 0;
}

/* 通用网络工具函数声明 (定义在 src/common/net_utils.c) */
uint16_t net_checksum16(const void *data, size_t len);
void     mac_to_str(const uint8_t mac[MAC_ADDR_LEN], char *buf, size_t buf_len);
void     ip_to_str(uint32_t ip_net_order, char *buf, size_t buf_len);
void     pkt_dump_summary(const char *ifname, const uint8_t *pkt, size_t len);

#endif /* MINISWITCH_COMMON_NET_HDR_H */
