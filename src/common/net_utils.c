#include "common/net_hdr.h"
#include <stdio.h>
#include <string.h>

/*
 * [笔试高频手写代码题] RFC 1071 标准 Internet 校验和算法 (IPv4 首部 / ICMP 通用)
 * 算法步骤：
 * 1. 将数据按每 16-bit (2 字节) 为一组做无符号累加（存入 32-bit 累加器保存进位）；
 * 2. 若总长度为奇数，最后一个字节补零作为高字节（或按内存字节序直接补 1 个 0x00 字节）累加；
 * 3. 将 32-bit 累加器的高 16 位进位不断折叠加到低 16 位（反码算术求和）；
 * 4. 最后按位取反 (~sum) 得到 16-bit 校验和。
 * 特性：对带有正确 checksum 的整个 IP 首部再调用一次 net_checksum16()，返回值必然为 0！
 */
uint16_t net_checksum16(const void *data, size_t len)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t sum = 0;

    /* 按内存顺序每次取 2 字节组成 uint16_t（反码求和具有字节序无关性） */
    while (len > 1) {
        uint16_t word;
        memcpy(&word, bytes, sizeof(uint16_t));
        sum += word;
        bytes += 2;
        len -= 2;
    }

    /* 处理奇数长度尾部剩余的 1 字节 */
    if (len == 1) {
        uint16_t last = 0;
        memcpy(&last, bytes, 1);
        sum += last;
    }

    /* 将高 16 位溢出的进位循环折叠回低 16 位 (最多折叠两次即可收敛) */
    while (sum >> 16) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }

    return (uint16_t)(~sum);
}

void mac_to_str(const uint8_t mac[MAC_ADDR_LEN], char *buf, size_t buf_len)
{
    snprintf(buf, buf_len, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void ip_to_str(uint32_t ip_net_order, char *buf, size_t buf_len)
{
    struct in_addr addr = { .s_addr = ip_net_order };
    if (inet_ntop(AF_INET, &addr, buf, (socklen_t)buf_len) == NULL) {
        snprintf(buf, buf_len, "0.0.0.0");
    }
}

/* 解析并打印收到的原始以太网帧摘要（支持自动剥离 802.1Q VLAN Tag 查看内层协议） */
void pkt_dump_summary(const char *ifname, const uint8_t *pkt, size_t len)
{
    if (len < sizeof(eth_hdr_t)) {
        printf("[%s] 丢弃超短残帧 (%zu bytes)\n", ifname, len);
        return;
    }

    const eth_hdr_t *eth = (const eth_hdr_t *)pkt;
    char smac[20], dmac[20];
    mac_to_str(eth->src_mac, smac, sizeof(smac));
    mac_to_str(eth->dst_mac, dmac, sizeof(dmac));

    uint16_t etype = ntohs(eth->ether_type);
    size_t offset = sizeof(eth_hdr_t);
    uint16_t vlan_id = 0;

    /* 判断是否携带 IEEE 802.1Q VLAN Tag */
    if (etype == ETH_TYPE_8021Q) {
        if (len < offset + sizeof(vlan_hdr_t)) {
            printf("[%s] 截断的 802.1Q 帧\n", ifname);
            return;
        }
        const vlan_hdr_t *vh = (const vlan_hdr_t *)(pkt + offset);
        vlan_id = VLAN_TCI_GET_VID(ntohs(vh->tci));
        etype = ntohs(vh->inner_ether_type);
        offset += sizeof(vlan_hdr_t);
    }

    char vlan_info[24] = "untagged";
    if (vlan_id > 0) {
        snprintf(vlan_info, sizeof(vlan_info), "VLAN %u", vlan_id);
    }

    if (etype == ETH_TYPE_ARP && len >= offset + sizeof(arp_hdr_t)) {
        const arp_hdr_t *arp = (const arp_hdr_t *)(pkt + offset);
        char sip[INET_ADDRSTRLEN], tip[INET_ADDRSTRLEN];
        ip_to_str(arp->sender_ip, sip, sizeof(sip));
        ip_to_str(arp->target_ip, tip, sizeof(tip));
        uint16_t op = ntohs(arp->opcode);
        printf("[%s | %s] L2(%s -> %s) | ARP %s: who-has %s tell %s (%zuB)\n",
               ifname, vlan_info, smac, dmac,
               (op == ARP_OP_REQUEST) ? "REQ" : (op == ARP_OP_REPLY ? "REPLY" : "OTHER"),
               tip, sip, len);
    } else if (etype == ETH_TYPE_IPV4 && len >= offset + sizeof(ipv4_hdr_t)) {
        const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(pkt + offset);
        char sip[INET_ADDRSTRLEN], dip[INET_ADDRSTRLEN];
        ip_to_str(ip->src_ip, sip, sizeof(sip));
        ip_to_str(ip->dst_ip, dip, sizeof(dip));
        printf("[%s | %s] L2(%s -> %s) | IPv4 %s -> %s proto=%u ttl=%u (%zuB)\n",
               ifname, vlan_info, smac, dmac, sip, dip, ip->protocol, ip->ttl, len);
    } else {
        printf("[%s | %s] L2(%s -> %s) | EtherType=0x%04x (%zuB)\n",
               ifname, vlan_info, smac, dmac, etype, len);
    }
}
