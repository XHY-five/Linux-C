#ifndef MINISWITCH_DATAPLANE_VLAN_H
#define MINISWITCH_DATAPLANE_VLAN_H

#include "dataplane/port.h"
#include <stdint.h>
#include <stdbool.h>

#define MAX_VLAN_ID         4094
#define VLAN_BITMAP_WORDS   64      /* 64 * 64 bits = 4096 bits，覆盖 0..4095 所有 VLAN */

/*
 * [C 语言笔试高频技巧] 位图数组 (Bitmap) 操作宏：
 * 用 64 个 uint64_t (共 512 字节) 高效表示 4096 个 VLAN 的布尔集合，空间比 bool[4096] 省 8 倍！
 * vid >> 6 等价于 vid / 64，vid & 63 等价于 vid % 64。
 */
#define VLAN_BMP_SET(bmp, vid) \
    ((bmp)[((uint16_t)(vid)) >> 6] |= (1ULL << (((uint16_t)(vid)) & 63U)))
#define VLAN_BMP_CLR(bmp, vid) \
    ((bmp)[((uint16_t)(vid)) >> 6] &= ~(1ULL << (((uint16_t)(vid)) & 63U)))
#define VLAN_BMP_TEST(bmp, vid) \
    (((bmp)[((uint16_t)(vid)) >> 6] & (1ULL << (((uint16_t)(vid)) & 63U))) != 0)

typedef struct sw_vlan_entry {
    bool     valid;
    uint16_t vlan_id;
    uint32_t member_port_mask;      /* bit i (1 << port_id) 为 1 表示端口属于该 VLAN */
} sw_vlan_entry_t;

typedef struct sw_vlan_table {
    sw_vlan_entry_t vlans[MAX_VLAN_ID + 1];
    /* 每个端口的 Trunk 允许通过 VLAN 位图 (索引为 port_id 1..MAX_SW_PORTS) */
    uint64_t        trunk_allowed_bmp[MAX_SW_PORTS + 1][VLAN_BITMAP_WORDS];
} sw_vlan_table_t;

void sw_vlan_init(sw_vlan_table_t *vt, sw_port_t *ports, size_t num_ports);
int  sw_vlan_create(sw_vlan_table_t *vt, uint16_t vid);
int  sw_vlan_delete(sw_vlan_table_t *vt, uint16_t vid);
bool sw_vlan_exists(const sw_vlan_table_t *vt, uint16_t vid);

/* 配置端口为 Access 模式并加入指定 VLAN */
int  sw_vlan_set_port_access(sw_vlan_table_t *vt, sw_port_t *port, uint16_t pvid);

/* 配置端口为 Trunk 模式，设置 Native PVID 及允许通过的 VLAN 位图 */
int  sw_vlan_set_port_trunk(sw_vlan_table_t *vt, sw_port_t *port,
                            uint16_t native_pvid,
                            const uint64_t allowed_bmp[VLAN_BITMAP_WORDS]);

/*
 * 入向 (Ingress) VLAN 判定与剥标统一化：
 * 1. 输入原始二层帧 pkt (可能带 802.1Q Tag 也可能不带)；
 * 2. 根据入端口是 Access 还是 Trunk 决定该帧所属的内部转发 VLAN (*out_vid)，若违规返回 -1 丢弃；
 * 3. 将帧内存统一规范化为【不带 802.1Q Tag 的纯以太网帧】以便后续 L2/L3 统一解析，返回新长度。
 */
ssize_t sw_vlan_ingress_process(const sw_vlan_table_t *vt, const sw_port_t *in_port,
                                uint8_t *pkt, size_t len, uint16_t *out_vid);

/*
 * 出向 (Egress) VLAN 准入检查与打标封装：
 * 1. 检查出端口 out_port 是否属于 vid；若不属于返回 -1；
 * 2. Access 口或 Trunk 口且 vid == out_port->pvid：直接发送不带 Tag 的帧；
 * 3. Trunk 口且 vid != out_port->pvid：在以太网头 src_mac 后插入 4 字节 802.1Q Tag，返回新长度。
 */
ssize_t sw_vlan_egress_prepare(const sw_vlan_table_t *vt, const sw_port_t *out_port,
                               uint16_t vid, const uint8_t *untagged_pkt, size_t len,
                               uint8_t *out_buf, size_t max_out_len);

#endif /* MINISWITCH_DATAPLANE_VLAN_H */
