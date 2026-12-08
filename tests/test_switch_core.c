#include "dataplane/vlan.h"
#include "dataplane/fdb.h"
#include "dataplane/l3.h"
#include "common/ipc_proto.h"
#include "sai/sai.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>

/* 捕获三层引擎发出的二层报文以便断言验证 */
typedef struct mock_tx_capture {
    size_t   tx_count;
    uint16_t last_vlan;
    size_t   last_len;
    uint8_t  last_pkt[2048];
} mock_tx_capture_t;

static void mock_l2_tx_cb(void *ctx, uint16_t vlan_id, const uint8_t *pkt, size_t len)
{
    mock_tx_capture_t *cap = (mock_tx_capture_t *)ctx;
    cap->tx_count++;
    cap->last_vlan = vlan_id;
    cap->last_len  = len;
    memcpy(cap->last_pkt, pkt, len);
}

/* 测试 1: IEEE 802.1Q Access 与 Trunk 端口入向剥标、隔离与出向打标 */
static void test_vlan_access_and_trunk(void)
{
    sw_port_t ports[3];
    memset(ports, 0, sizeof(ports));
    for (int i = 0; i < 3; i++) {
        ports[i].port_id = (uint32_t)(i + 1);
    }

    sw_vlan_table_t vt;
    sw_vlan_init(&vt, ports, 3);
    assert(sw_vlan_create(&vt, 10) == 0);
    assert(sw_vlan_create(&vt, 20) == 0);

    /* Port 1: Access VLAN 10; Port 2: Access VLAN 20; Port 3: Trunk (Native 1, Allowed 1,10,20) */
    assert(sw_vlan_set_port_access(&vt, &ports[0], 10) == 0);
    assert(sw_vlan_set_port_access(&vt, &ports[1], 20) == 0);

    uint64_t bmp[VLAN_BITMAP_WORDS];
    memset(bmp, 0, sizeof(bmp));
    VLAN_BMP_SET(bmp, 1);
    VLAN_BMP_SET(bmp, 10);
    VLAN_BMP_SET(bmp, 20);
    assert(sw_vlan_set_port_trunk(&vt, &ports[2], 1, bmp) == 0);

    /* 构造一帧 60 字节的 Untagged 报文从 Port 1 (Access VLAN 10) 进入 */
    uint8_t pkt[128];
    memset(pkt, 0xAA, 60);
    eth_hdr_t *eth = (eth_hdr_t *)pkt;
    eth->ether_type = htons(ETH_TYPE_IPV4);

    uint16_t vid = 0;
    ssize_t n = sw_vlan_ingress_process(&vt, &ports[0], pkt, 60, &vid);
    assert(n == 60 && vid == 10);

    /* 出向检查 1: 发往 Port 2 (Access VLAN 20) 必须被 VLAN 隔离拦截 (<0) */
    uint8_t out_buf[128];
    assert(sw_vlan_egress_prepare(&vt, &ports[1], 10, pkt, 60, out_buf, sizeof(out_buf)) < 0);

    /* 出向检查 2: 发往 Port 3 (Trunk, Native=1 != 10) 必须自动插入 4 字节 802.1Q VLAN 10 标签！ */
    ssize_t trunk_len = sw_vlan_egress_prepare(&vt, &ports[2], 10, pkt, 60, out_buf, sizeof(out_buf));
    assert(trunk_len == 64);
    const eth_hdr_t *t_eth = (const eth_hdr_t *)out_buf;
    assert(ntohs(t_eth->ether_type) == ETH_TYPE_8021Q);
    const vlan_hdr_t *t_vh = (const vlan_hdr_t *)(out_buf + ETH_HDR_LEN);
    assert(VLAN_TCI_GET_VID(ntohs(t_vh->tci)) == 10);
    assert(ntohs(t_vh->inner_ether_type) == ETH_TYPE_IPV4);

    /* 再将该 64 字节 Tagged 帧喂回 Trunk Port 3 入向：必须还原为 60 字节 Untagged 且识别 VID=10 */
    uint16_t vid2 = 0;
    ssize_t in_len = sw_vlan_ingress_process(&vt, &ports[2], out_buf, 64, &vid2);
    assert(in_len == 60 && vid2 == 10);

    printf("[PASS] 1. IEEE 802.1Q VLAN Access/Trunk 入向剥标、隔离与出向打标测试通过\n");
}

/* 测试 2: FDB MAC 自学习、广播过滤、端口漂移 (Station Move) 与动态老化 */
static void test_fdb_learning_move_and_aging(void)
{
    sw_fdb_table_t fdb;
    assert(sw_fdb_init(&fdb, 1) == 0); /* 设老化时间为 1 秒以便快速验证 */

    const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const uint8_t host_mac[6] = {0x00, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e};
    const uint8_t static_mac[6] = {0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};

    /* 广播源 MAC 必须拒绝学习 */
    assert(sw_fdb_learn(&fdb, 10, bcast, 1, false) < 0);

    /* 正常单播学习与查表 */
    assert(sw_fdb_learn(&fdb, 10, host_mac, 1, false) == 0);
    uint32_t out_port = 0;
    assert(sw_fdb_lookup(&fdb, 10, host_mac, &out_port) && out_port == 1);
    /* 不同 VLAN 的相同 MAC 互不干扰 (IVL 独立 VLAN 学习) */
    assert(!sw_fdb_lookup(&fdb, 20, host_mac, &out_port));

    /* 模拟主机从端口 1 换插到端口 3 (MAC 漂移更新) */
    assert(sw_fdb_learn(&fdb, 10, host_mac, 3, false) == 0);
    assert(sw_fdb_lookup(&fdb, 10, host_mac, &out_port) && out_port == 3);

    /* 插入一条静态 MAC 表项（永不老化） */
    assert(sw_fdb_learn(&fdb, 10, static_mac, 2, true) == 0);

    /* 休眠 1.1 秒触发老化扫描：动态表项过期删除，静态表项保留 */
    usleep(1100000);
    size_t expired = sw_fdb_age_sweep(&fdb);
    assert(expired == 1);
    assert(!sw_fdb_lookup(&fdb, 10, host_mac, &out_port));
    assert(sw_fdb_lookup(&fdb, 10, static_mac, &out_port) && out_port == 2);

    sw_fdb_destroy(&fdb);
    printf("[PASS] 2. FDB 哈希表 MAC 自学习、MAC 漂移与读写锁动态老化测试通过\n");
}

/* 测试 3: 三层 LPM 最长前缀匹配、ARP 代答/学习、暂存队列与跨 VLAN 路由报文重写 */
static void test_l3_arp_lpm_and_cross_vlan_routing(void)
{
    mock_tx_capture_t cap;
    memset(&cap, 0, sizeof(cap));

    sw_l3_engine_t l3;
    assert(sw_l3_init(&l3, mock_l2_tx_cb, &cap) == 0);

    /* 创建两个 SVI 三层网关: Vlanif10 (192.168.10.254/24) 和 Vlanif20 (192.168.20.254/24) */
    assert(sw_l3_add_svi(&l3, 10, inet_addr("192.168.10.254"), 24) == 0);
    assert(sw_l3_add_svi(&l3, 20, inet_addr("192.168.20.254"), 24) == 0);

    /* 测试 LPM 路由匹配优先级: /24 明细路由 vs /16 汇总路由 vs 0.0.0.0/0 默认路由 */
    assert(sw_l3_add_static_route(&l3, inet_addr("10.1.0.0"), 16, inet_addr("192.168.10.1")) == 0);
    assert(sw_l3_add_static_route(&l3, inet_addr("10.1.2.0"), 24, inet_addr("192.168.20.1")) == 0);
    assert(sw_l3_add_static_route(&l3, inet_addr("0.0.0.0"),  0,  inet_addr("192.168.20.2")) == 0);

    sw_route_entry_t r;
    assert(sw_l3_route_lookup(&l3, inet_addr("10.1.2.88"), &r) && r.prefix_len == 24 && r.egress_vlan == 20);
    assert(sw_l3_route_lookup(&l3, inet_addr("10.1.9.88"), &r) && r.prefix_len == 16 && r.egress_vlan == 10);
    assert(sw_l3_route_lookup(&l3, inet_addr("8.8.8.8"),   &r) && r.prefix_len == 0  && r.egress_vlan == 20);

    /* 模拟 VLAN 10 主机 h1 (192.168.10.1) 向 VLAN 20 主机 h3 (192.168.20.1) 发送跨网段 IPv4 报文 */
    const uint8_t h1_mac[6]    = {0x00, 0x00, 0x00, 0x00, 0x10, 0x01};
    const uint8_t h3_mac[6]    = {0x00, 0x00, 0x00, 0x00, 0x20, 0x01};
    const uint8_t svi10_mac[6] = {0x02, 0x53, 0x57, 0x00, 0x00, 0x0a};
    const uint8_t svi20_mac[6] = {0x02, 0x53, 0x57, 0x00, 0x00, 0x14};
    assert(sw_l3_is_svi_mac(&l3, 10, svi10_mac));

    uint8_t ip_pkt[ETH_HDR_LEN + sizeof(ipv4_hdr_t) + sizeof(icmp_hdr_t)];
    memset(ip_pkt, 0, sizeof(ip_pkt));
    eth_hdr_t *eth = (eth_hdr_t *)ip_pkt;
    memcpy(eth->dst_mac, svi10_mac, 6);
    memcpy(eth->src_mac, h1_mac, 6);
    eth->ether_type = htons(ETH_TYPE_IPV4);

    ipv4_hdr_t *ip = (ipv4_hdr_t *)(ip_pkt + ETH_HDR_LEN);
    ip->ver_ihl   = (4U << 4) | 5U;
    ip->total_len = htons(sizeof(ipv4_hdr_t) + sizeof(icmp_hdr_t));
    ip->ttl       = 64;
    ip->protocol  = IP_PROTO_ICMP;
    ip->src_ip    = inet_addr("192.168.10.1");
    ip->dst_ip    = inet_addr("192.168.20.1");
    ip->hdr_checksum = net_checksum16(ip, sizeof(*ip));

    /* 此时交换机尚不知道 192.168.20.1 的 MAC：必须暂存该 IP 包，并在 VLAN 20 发出广播 ARP Request！ */
    sw_l3_handle_ipv4(&l3, 10, ip_pkt, sizeof(ip_pkt));
    assert(cap.tx_count == 1 && cap.last_vlan == 20);
    const eth_hdr_t *arp_req_eth = (const eth_hdr_t *)cap.last_pkt;
    assert(mac_is_broadcast(arp_req_eth->dst_mac) && ntohs(arp_req_eth->ether_type) == ETH_TYPE_ARP);

    /* 模拟 VLAN 20 主机 h3 回复 ARP Reply -> 交换机学习 ARP 并自动把刚才暂存的跨网段 IP 包转发出去！ */
    uint8_t arp_rep_buf[ETH_HDR_LEN + sizeof(arp_hdr_t)];
    memset(arp_rep_buf, 0, sizeof(arp_rep_buf));
    eth_hdr_t *reth = (eth_hdr_t *)arp_rep_buf;
    memcpy(reth->dst_mac, svi20_mac, 6);
    memcpy(reth->src_mac, h3_mac, 6);
    reth->ether_type = htons(ETH_TYPE_ARP);
    arp_hdr_t *rarp = (arp_hdr_t *)(arp_rep_buf + ETH_HDR_LEN);
    rarp->hw_type    = htons(1);
    rarp->proto_type = htons(ETH_TYPE_IPV4);
    rarp->hw_len     = 6;
    rarp->proto_len  = 4;
    rarp->opcode     = htons(ARP_OP_REPLY);
    memcpy(rarp->sender_mac, h3_mac, 6);
    rarp->sender_ip  = inet_addr("192.168.20.1");
    memcpy(rarp->target_mac, svi20_mac, 6);
    rarp->target_ip  = inet_addr("192.168.20.254");

    sw_l3_handle_arp(&l3, 20, arp_rep_buf, sizeof(arp_rep_buf));
    assert(cap.tx_count == 2 && cap.last_vlan == 20 && cap.last_len == sizeof(ip_pkt));

    /* 验证转发出的跨 VLAN IPv4 报文：源目 MAC 已重写，源目 IP 不变，TTL 变为 63，IP 校验和合法！ */
    const eth_hdr_t  *fwd_eth = (const eth_hdr_t *)cap.last_pkt;
    const ipv4_hdr_t *fwd_ip  = (const ipv4_hdr_t *)(cap.last_pkt + ETH_HDR_LEN);
    assert(memcmp(fwd_eth->src_mac, svi20_mac, 6) == 0);
    assert(memcmp(fwd_eth->dst_mac, h3_mac, 6) == 0);
    assert(fwd_ip->src_ip == inet_addr("192.168.10.1"));
    assert(fwd_ip->dst_ip == inet_addr("192.168.20.1"));
    assert(fwd_ip->ttl == 63);
    assert(net_checksum16(fwd_ip, sizeof(*fwd_ip)) == 0);

    sw_l3_destroy(&l3);
    printf("[PASS] 3. 三层 LPM 最长前缀匹配、ARP 暂存队列与跨 VLAN 路由重写测试通过\n");
}

/* 测试 4: POSIX 共享内存 SeqLock 快照读写与纯 C SAI 动态库接口表查询 */
static void test_shm_seqlock_and_sai_abi(void)
{
    const char *test_shm = "/miniswitch_test_shm";
    sw_shm_state_t *writer = sw_shm_create_writer(test_shm);
    assert(writer != NULL);

    __atomic_fetch_add(&writer->seq, 1ULL, __ATOMIC_ACQ_REL);
    writer->dp_pid    = 8888;
    writer->num_vlans = 2;
    writer->vlans[0].vlan_id = 10;
    writer->vlans[1].vlan_id = 20;
    __atomic_fetch_add(&writer->seq, 1ULL, __ATOMIC_RELEASE);

    const sw_shm_state_t *reader = sw_shm_open_reader(test_shm);
    assert(reader != NULL);
    sw_shm_state_t snap;
    assert(sw_shm_read_snapshot(reader, &snap) == 0);
    assert(snap.dp_pid == 8888 && snap.num_vlans == 2 && snap.vlans[1].vlan_id == 20);

    sw_shm_close(reader, false, NULL);
    sw_shm_close(writer, true, test_shm);

    /* 验证 SAI OID 64 位编解码与 C 函数指针表查询 */
    sai_object_id_t oid = SAI_OID_MAKE(SAI_OBJECT_TYPE_VLAN, 100);
    assert(SAI_OID_GET_TYPE(oid) == SAI_OBJECT_TYPE_VLAN);
    assert(SAI_OID_GET_VAL(oid) == 100);

    assert(sai_api_initialize("/tmp/nonexistent.sock") == SAI_STATUS_SUCCESS);
    const sai_vlan_api_t *vlan_api = NULL;
    const sai_route_api_t *route_api = NULL;
    assert(sai_api_query(SAI_API_VLAN, (void **)&vlan_api) == SAI_STATUS_SUCCESS && vlan_api->create_vlan != NULL);
    assert(sai_api_query(SAI_API_ROUTE, (void **)&route_api) == SAI_STATUS_SUCCESS && route_api->create_route_entry != NULL);
    sai_api_uninitialize();

    printf("[PASS] 4. POSIX 共享内存 SeqLock 无锁快照与 SAI 纯 C 动态库查询测试通过\n");
}

int main(void)
{
    printf("=== 运行 MiniSwitch-C 二三层核心转发与系统架构集成测试 ===\n");
    test_vlan_access_and_trunk();
    test_fdb_learning_move_and_aging();
    test_l3_arp_lpm_and_cross_vlan_routing();
    test_shm_seqlock_and_sai_abi();
    printf("=== 所有核心模块集成测试全部通过！ ===\n");
    return 0;
}
