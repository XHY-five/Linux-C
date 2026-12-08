#include "dataplane/vlan.h"
#include <string.h>

static bool vid_is_valid(uint16_t vid)
{
    return vid >= 1 && vid <= MAX_VLAN_ID;
}

void sw_vlan_init(sw_vlan_table_t *vt, sw_port_t *ports, size_t num_ports)
{
    memset(vt, 0, sizeof(*vt));
    /* 默认创建 VLAN 1，并将所有端口作为 Access VLAN 1 加入 (符合真实交换机出厂默认配置) */
    sw_vlan_create(vt, 1);
    for (size_t i = 0; i < num_ports; i++) {
        sw_vlan_set_port_access(vt, &ports[i], 1);
    }
}

int sw_vlan_create(sw_vlan_table_t *vt, uint16_t vid)
{
    if (!vid_is_valid(vid)) {
        return -1;
    }
    vt->vlans[vid].valid   = true;
    vt->vlans[vid].vlan_id = vid;
    return 0;
}

int sw_vlan_delete(sw_vlan_table_t *vt, uint16_t vid)
{
    if (!vid_is_valid(vid) || vid == 1) {
        return -1; /* 默认 VLAN 1 不允许删除 */
    }
    memset(&vt->vlans[vid], 0, sizeof(vt->vlans[vid]));
    return 0;
}

bool sw_vlan_exists(const sw_vlan_table_t *vt, uint16_t vid)
{
    return vid_is_valid(vid) && vt->vlans[vid].valid;
}

static void remove_port_from_all_vlans(sw_vlan_table_t *vt, uint32_t port_id)
{
    uint32_t bit = (1U << port_id);
    for (uint16_t v = 1; v <= MAX_VLAN_ID; v++) {
        vt->vlans[v].member_port_mask &= ~bit;
    }
    memset(vt->trunk_allowed_bmp[port_id], 0, sizeof(vt->trunk_allowed_bmp[port_id]));
}

int sw_vlan_set_port_access(sw_vlan_table_t *vt, sw_port_t *port, uint16_t pvid)
{
    if (!sw_vlan_exists(vt, pvid) || port->port_id > MAX_SW_PORTS) {
        return -1;
    }
    remove_port_from_all_vlans(vt, port->port_id);

    port->mode = SW_PORT_MODE_ACCESS;
    port->pvid = pvid;
    vt->vlans[pvid].member_port_mask |= (1U << port->port_id);
    return 0;
}

int sw_vlan_set_port_trunk(sw_vlan_table_t *vt, sw_port_t *port,
                           uint16_t native_pvid,
                           const uint64_t allowed_bmp[VLAN_BITMAP_WORDS])
{
    if (!sw_vlan_exists(vt, native_pvid) || port->port_id > MAX_SW_PORTS) {
        return -1;
    }
    remove_port_from_all_vlans(vt, port->port_id);

    port->mode = SW_PORT_MODE_TRUNK;
    port->pvid = native_pvid;
    memcpy(vt->trunk_allowed_bmp[port->port_id], allowed_bmp,
           sizeof(vt->trunk_allowed_bmp[port->port_id]));
    /* 确保 Native VLAN 也在允许列表中 */
    VLAN_BMP_SET(vt->trunk_allowed_bmp[port->port_id], native_pvid);

    for (uint16_t v = 1; v <= MAX_VLAN_ID; v++) {
        if (VLAN_BMP_TEST(vt->trunk_allowed_bmp[port->port_id], v) && vt->vlans[v].valid) {
            vt->vlans[v].member_port_mask |= (1U << port->port_id);
        }
    }
    return 0;
}

/*
 * [网络协议笔试必考：IEEE 802.1Q Access 与 Trunk 收包规则]
 * - Access 口收到 Untagged 帧 -> 打上端口 PVID；收到 Tagged 帧 -> 若 VID == PVID 则接受，否则丢弃。
 * - Trunk  口收到 Untagged 帧 -> 归入端口 Native PVID；收到 Tagged 帧 -> 检查是否在 Allowed VLAN 列表中。
 */
ssize_t sw_vlan_ingress_process(const sw_vlan_table_t *vt, const sw_port_t *in_port,
                                uint8_t *pkt, size_t len, uint16_t *out_vid)
{
    if (len < ETH_HDR_LEN) {
        return -1;
    }

    eth_hdr_t *eth = (eth_hdr_t *)pkt;
    uint16_t etype = ntohs(eth->ether_type);
    bool is_tagged = (etype == ETH_TYPE_8021Q);
    uint16_t vid   = 0;

    if (is_tagged) {
        if (len < ETH_HDR_LEN + VLAN_TAG_LEN) {
            return -1;
        }
        const vlan_hdr_t *vh = (const vlan_hdr_t *)(pkt + ETH_HDR_LEN);
        vid = VLAN_TCI_GET_VID(ntohs(vh->tci));
        /* VID == 0 为 Priority-Tagged 帧，按端口 PVID 处理 */
        if (vid == 0) {
            vid = in_port->pvid;
        }

        if (in_port->mode == SW_PORT_MODE_ACCESS) {
            if (vid != in_port->pvid) {
                return -1; /* Access 口拒收非本端口 PVID 的 Tagged 帧 */
            }
        } else {
            if (!vid_is_valid(vid) ||
                !VLAN_BMP_TEST(vt->trunk_allowed_bmp[in_port->port_id], vid)) {
                return -1; /* Trunk 口过滤未放行的 VLAN */
            }
        }

        /* 剥离 4 字节 802.1Q Tag（把 inner_ether_type 及其后的载荷前移 4 字节覆盖 0x8100 + TCI） */
        memmove(pkt + 12, pkt + 12 + VLAN_TAG_LEN, len - (12 + VLAN_TAG_LEN));
        len -= VLAN_TAG_LEN;
    } else {
        vid = in_port->pvid;
        if (in_port->mode == SW_PORT_MODE_TRUNK &&
            !VLAN_BMP_TEST(vt->trunk_allowed_bmp[in_port->port_id], vid)) {
            return -1;
        }
    }

    if (!sw_vlan_exists(vt, vid)) {
        return -1;
    }

    *out_vid = vid;
    return (ssize_t)len;
}

/*
 * [网络协议笔试必考：IEEE 802.1Q Access 与 Trunk 发包规则]
 * - Access 口发包：必须剥掉 VLAN Tag，发出 Untagged 普通以太网帧（因为 PC 网卡通常不识别 Tag）。
 * - Trunk  口发包：若 VID == Native PVID 则发出 Untagged 帧；否则插入 4 字节 802.1Q Tag 发出！
 */
ssize_t sw_vlan_egress_prepare(const sw_vlan_table_t *vt, const sw_port_t *out_port,
                               uint16_t vid, const uint8_t *untagged_pkt, size_t len,
                               uint8_t *out_buf, size_t max_out_len)
{
    if (!sw_vlan_exists(vt, vid) || len < ETH_HDR_LEN) {
        return -1;
    }
    if ((vt->vlans[vid].member_port_mask & (1U << out_port->port_id)) == 0) {
        return -1; /* 该端口不属于此 VLAN，禁止发包（实现 VLAN 二层隔离！） */
    }

    bool need_tag = (out_port->mode == SW_PORT_MODE_TRUNK && vid != out_port->pvid);
    if (!need_tag) {
        if (max_out_len < len) {
            return -1;
        }
        memcpy(out_buf, untagged_pkt, len);
        return (ssize_t)len;
    }

    /* Trunk 非 Native VLAN：插入 4 字节 802.1Q Tag */
    if (max_out_len < len + VLAN_TAG_LEN) {
        return -1;
    }
    /* 拷贝前 12 字节 (dst_mac + src_mac) */
    memcpy(out_buf, untagged_pkt, 12);
    /* 写入 0x8100 + TCI */
    uint16_t tpid = htons(ETH_TYPE_8021Q);
    uint16_t tci  = htons(VLAN_TCI_MAKE(0, 0, vid));
    memcpy(out_buf + 12, &tpid, 2);
    memcpy(out_buf + 14, &tci, 2);
    /* 拷贝原帧第 12 字节开始的 ether_type + payload */
    memcpy(out_buf + 16, untagged_pkt + 12, len - 12);
    return (ssize_t)(len + VLAN_TAG_LEN);
}
