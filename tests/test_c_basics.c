#include "common/list.h"
#include "common/net_hdr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* 模拟一条交换机 MAC 地址表项 (FDB Entry)，嵌入 list_head_t 节点 */
typedef struct mock_fdb_entry {
    uint8_t     mac[MAC_ADDR_LEN];
    uint16_t    vlan_id;
    uint32_t    port_id;
    int         ttl_sec;        /* 剩余老化时间，<=0 表示已过期需删除 */
    list_head_t node;           /* 侵入式链表节点 (故意不放在结构体开头以测试 container_of 偏移计算) */
} mock_fdb_entry_t;

/* 测试 1：结构体对齐 vs __attribute__((packed)) 协议头 */
static void test_struct_packing_and_mac_classify(void)
{
    /* 普通未加 packed 的结构体：编译器会在 uint8_t 和 uint32_t 之间填充 3 字节！ */
    struct unaligned_demo {
        uint8_t  a;
        uint32_t b;
        uint16_t c;
    };
    assert(sizeof(struct unaligned_demo) == 12);

    /* 加了 __attribute__((packed)) 的协议头必须分毫不差 */
    assert(sizeof(eth_hdr_t)  == 14);
    assert(sizeof(vlan_hdr_t) == 4);
    assert(sizeof(arp_hdr_t)  == 28);
    assert(sizeof(ipv4_hdr_t) == 20);
    assert(sizeof(icmp_hdr_t) == 8);

    const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const uint8_t mcast[6] = {0x01, 0x80, 0xc2, 0x00, 0x00, 0x00}; /* STP BPDU 组播 MAC */
    const uint8_t ucast[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};

    assert(mac_is_broadcast(bcast) && mac_is_multicast(bcast) && !mac_is_unicast(bcast));
    assert(!mac_is_broadcast(mcast) && mac_is_multicast(mcast) && !mac_is_unicast(mcast));
    assert(mac_is_unicast(ucast) && !mac_is_multicast(ucast));

    printf("[PASS] 1. 结构体字节对齐与 MAC 单播/组播/广播位判断验证通过\n");
}

/* 测试 2：IEEE 802.1Q VLAN Tag 位域操作与网络大小端转换 */
static void test_vlan_bitops_and_endianness(void)
{
    uint16_t tci_host = VLAN_TCI_MAKE(5, 1, 100); /* PCP=5, DEI=1, VID=100 */
    uint16_t tci_net  = htons(tci_host);

    /* 模拟从网卡收到大端序报文后转主机序提取各字段 */
    uint16_t parsed = ntohs(tci_net);
    assert(VLAN_TCI_GET_PCP(parsed) == 5);
    assert(VLAN_TCI_GET_DEI(parsed) == 1);
    assert(VLAN_TCI_GET_VID(parsed) == 100);

    printf("[PASS] 2. IEEE 802.1Q VLAN 16-bit TCI 位运算与大小端转换验证通过\n");
}

/* 测试 3：内核侵入式链表 container_of 与安全遍历删除 (ASAN 内存泄漏/UAF 零容忍检验) */
static void test_intrusive_list_and_aging_delete(void)
{
    LIST_HEAD(fdb_list);

    /* 动态插入 4 条模拟 MAC 表项，其中 2 条 ttl_sec == 0 已过期 */
    int ttls[4] = { 300, 0, 120, 0 };
    for (int i = 0; i < 4; i++) {
        mock_fdb_entry_t *e = calloc(1, sizeof(*e));
        assert(e != NULL);
        e->mac[5]  = (uint8_t)(i + 1);
        e->vlan_id = 10;
        e->port_id = (uint32_t)(i + 1);
        e->ttl_sec = ttls[i];
        list_add_tail(&e->node, &fdb_list);
    }

    /* 使用 list_for_each_entry_safe 安全删除所有过期表项 */
    mock_fdb_entry_t *pos = NULL, *tmp = NULL;
    int removed = 0;
    list_for_each_entry_safe(pos, tmp, &fdb_list, node) {
        if (pos->ttl_sec <= 0) {
            list_del(&pos->node);
            free(pos);
            removed++;
        }
    }
    assert(removed == 2);

    /* 验证剩余 2 条表项顺序完好，并全部释放以通过 ASAN LeakSanitizer */
    int remain = 0;
    list_for_each_entry_safe(pos, tmp, &fdb_list, node) {
        assert(pos->ttl_sec > 0);
        list_del(&pos->node);
        free(pos);
        remain++;
    }
    assert(remain == 2);
    assert(list_empty(&fdb_list));

    printf("[PASS] 3. Linux 内核侵入式链表 container_of 与安全老化删除验证通过\n");
}

/* 测试 4：RFC 1071 IPv4 首部校验和计算与三层路由 TTL 递减重算 */
static void test_ipv4_checksum_and_ttl_decrement(void)
{
    ipv4_hdr_t ip;
    memset(&ip, 0, sizeof(ip));
    ip.ver_ihl   = (4U << 4) | 5U; /* IPv4, 20 bytes (5 * 4) */
    ip.tos       = 0;
    ip.total_len = htons(84);      /* 标准 Ping 包大小 */
    ip.id        = htons(0x1234);
    ip.frag_off  = htons(0x4000);  /* Don't Fragment */
    ip.ttl       = 64;
    ip.protocol  = IP_PROTO_ICMP;
    ip.src_ip    = inet_addr("192.168.10.1");
    ip.dst_ip    = inet_addr("192.168.20.2");

    /* 计算初始校验和前必须先将 hdr_checksum 置 0 */
    ip.hdr_checksum = 0;
    ip.hdr_checksum = net_checksum16(&ip, sizeof(ip));
    assert(ip.hdr_checksum != 0);

    /* 接收端校验：对完整 20 字节首部再次求校验和，结果必然为 0 */
    assert(net_checksum16(&ip, sizeof(ip)) == 0);

    /* 模拟三层交换机路由转发：TTL 减 1，若不重算校验和则必然校验失败 */
    ip.ttl--;
    assert(net_checksum16(&ip, sizeof(ip)) != 0);

    /* 重算校验和后恢复合法 */
    ip.hdr_checksum = 0;
    ip.hdr_checksum = net_checksum16(&ip, sizeof(ip));
    assert(net_checksum16(&ip, sizeof(ip)) == 0);

    printf("[PASS] 4. RFC 1071 IPv4 首部校验和与三层转发 TTL 递减重算验证通过\n");
}

int main(void)
{
    printf("=== 运行 MiniSwitch-C Step 1 底层 C 语言与协议基础单元测试 ===\n");
    test_struct_packing_and_mac_classify();
    test_vlan_bitops_and_endianness();
    test_intrusive_list_and_aging_delete();
    test_ipv4_checksum_and_ttl_decrement();
    printf("=== 所有单元测试全部通过！ ===\n");
    return 0;
}
