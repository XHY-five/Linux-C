#include "dataplane/l3.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static time_t l3_now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/*
 * [C 语言笔试高频陷阱] 32 位整数左移 32 位在 C 标准中是未定义行为 (Undefined Behavior)！
 * 当 prefix_len == 0 (默认路由 0.0.0.0/0) 时，32 - 0 == 32，必须单独判断返回 0！
 */
uint32_t sw_prefix_len_to_mask(uint8_t prefix_len)
{
    if (prefix_len == 0) {
        return 0;
    }
    if (prefix_len >= 32) {
        return 0xFFFFFFFFU;
    }
    uint32_t host_mask = 0xFFFFFFFFU << (32U - prefix_len);
    return htonl(host_mask);
}

int sw_l3_init(sw_l3_engine_t *l3, sw_l2_tx_vlan_fn tx_fn, void *tx_ctx)
{
    memset(l3, 0, sizeof(*l3));
    init_list_head(&l3->arp_list);
    l3->arp_aging_sec = ARP_DEFAULT_AGING_SEC;
    l3->tx_fn         = tx_fn;
    l3->tx_ctx        = tx_ctx;
    return pthread_rwlock_init(&l3->rwlock, NULL);
}

void sw_l3_destroy(sw_l3_engine_t *l3)
{
    pthread_rwlock_wrlock(&l3->rwlock);
    sw_arp_entry_t *pos = NULL, *n = NULL;
    list_for_each_entry_safe(pos, n, &l3->arp_list, node) {
        list_del(&pos->node);
        free(pos);
    }
    l3->arp_count = 0;
    pthread_rwlock_unlock(&l3->rwlock);
    pthread_rwlock_destroy(&l3->rwlock);
}

/* 内部辅助（调用者需已持锁）：按 VLAN 查找 SVI */
static sw_svi_t *find_svi_by_vlan_unlocked(sw_l3_engine_t *l3, uint16_t vlan_id)
{
    for (int i = 0; i < MAX_SVI_INTERFACES; i++) {
        if (l3->svis[i].valid && l3->svis[i].vlan_id == vlan_id) {
            return &l3->svis[i];
        }
    }
    return NULL;
}

/* 内部辅助（调用者需已持锁）：检查 IP 是否属于本交换机任意 SVI 自身地址 */
static sw_svi_t *find_svi_by_local_ip_unlocked(sw_l3_engine_t *l3, uint32_t ip_net)
{
    for (int i = 0; i < MAX_SVI_INTERFACES; i++) {
        if (l3->svis[i].valid && l3->svis[i].ip_addr == ip_net) {
            return &l3->svis[i];
        }
    }
    return NULL;
}

/* 内部辅助（调用者需已持锁）：根据下一跳 IP 查找其所在的直连 SVI 接口 */
static sw_svi_t *find_svi_for_nexthop_unlocked(sw_l3_engine_t *l3, uint32_t nexthop_net)
{
    for (int i = 0; i < MAX_SVI_INTERFACES; i++) {
        if (l3->svis[i].valid &&
            (nexthop_net & l3->svis[i].netmask) == (l3->svis[i].ip_addr & l3->svis[i].netmask)) {
            return &l3->svis[i];
        }
    }
    return NULL;
}

static int upsert_route_unlocked(sw_l3_engine_t *l3, uint32_t prefix_net, uint8_t prefix_len,
                                 bool is_connected, uint32_t next_hop_net, uint16_t egress_vlan)
{
    uint32_t mask = sw_prefix_len_to_mask(prefix_len);
    uint32_t norm_prefix = prefix_net & mask;

    /* 若已存在相同前缀与掩码的路由则原地更新 */
    int free_slot = -1;
    for (int i = 0; i < MAX_STATIC_ROUTES; i++) {
        if (l3->routes[i].valid) {
            if (l3->routes[i].prefix == norm_prefix &&
                l3->routes[i].prefix_len == prefix_len &&
                l3->routes[i].is_connected == is_connected) {
                l3->routes[i].next_hop_ip = next_hop_net;
                l3->routes[i].egress_vlan = egress_vlan;
                return 0;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }

    if (free_slot < 0) {
        return -1;
    }

    l3->routes[free_slot].valid        = true;
    l3->routes[free_slot].prefix       = norm_prefix;
    l3->routes[free_slot].netmask      = mask;
    l3->routes[free_slot].prefix_len   = prefix_len;
    l3->routes[free_slot].is_connected = is_connected;
    l3->routes[free_slot].next_hop_ip  = next_hop_net;
    l3->routes[free_slot].egress_vlan  = egress_vlan;
    return 0;
}

int sw_l3_add_svi(sw_l3_engine_t *l3, uint16_t vlan_id, uint32_t ip_net, uint8_t prefix_len)
{
    if (vlan_id < 1 || vlan_id > 4094 || prefix_len > 32) {
        return -1;
    }

    pthread_rwlock_wrlock(&l3->rwlock);

    sw_svi_t *svi = find_svi_by_vlan_unlocked(l3, vlan_id);
    if (!svi) {
        for (int i = 0; i < MAX_SVI_INTERFACES; i++) {
            if (!l3->svis[i].valid) {
                svi = &l3->svis[i];
                break;
            }
        }
    }
    if (!svi) {
        pthread_rwlock_unlock(&l3->rwlock);
        return -1;
    }

    svi->valid      = true;
    svi->vlan_id    = vlan_id;
    svi->ip_addr    = ip_net;
    svi->prefix_len = prefix_len;
    svi->netmask    = sw_prefix_len_to_mask(prefix_len);
    /*
     * 构造本地管理单播虚拟路由器 MAC: 02:53:57:00:<vid_hi>:<vid_lo>
     * 首字节 0x02: bit0=0 (单播 Unicast), bit1=1 (本地管理地址 Locally Administered)
     */
    svi->mac[0] = 0x02;
    svi->mac[1] = 0x53; /* 'S' */
    svi->mac[2] = 0x57; /* 'W' */
    svi->mac[3] = 0x00;
    svi->mac[4] = (uint8_t)((vlan_id >> 8) & 0xFFU);
    svi->mac[5] = (uint8_t)(vlan_id & 0xFFU);

    /* 自动生成该 SVI 所在子网的直连路由 (Connected Route) */
    upsert_route_unlocked(l3, ip_net, prefix_len, true, 0, vlan_id);

    pthread_rwlock_unlock(&l3->rwlock);
    return 0;
}

int sw_l3_del_svi(sw_l3_engine_t *l3, uint16_t vlan_id)
{
    pthread_rwlock_wrlock(&l3->rwlock);
    sw_svi_t *svi = find_svi_by_vlan_unlocked(l3, vlan_id);
    if (!svi) {
        pthread_rwlock_unlock(&l3->rwlock);
        return -1;
    }
    for (int i = 0; i < MAX_STATIC_ROUTES; i++) {
        if (l3->routes[i].valid && l3->routes[i].is_connected &&
            l3->routes[i].egress_vlan == vlan_id) {
            memset(&l3->routes[i], 0, sizeof(l3->routes[i]));
        }
    }
    memset(svi, 0, sizeof(*svi));
    pthread_rwlock_unlock(&l3->rwlock);
    return 0;
}

int sw_l3_add_static_route(sw_l3_engine_t *l3, uint32_t prefix_net,
                           uint8_t prefix_len, uint32_t next_hop_net)
{
    if (prefix_len > 32) {
        return -1;
    }
    pthread_rwlock_wrlock(&l3->rwlock);
    sw_svi_t *nh_svi = find_svi_for_nexthop_unlocked(l3, next_hop_net);
    uint16_t egress_vid = nh_svi ? nh_svi->vlan_id : 0;
    int rc = upsert_route_unlocked(l3, prefix_net, prefix_len, false, next_hop_net, egress_vid);
    pthread_rwlock_unlock(&l3->rwlock);
    return rc;
}

int sw_l3_del_static_route(sw_l3_engine_t *l3, uint32_t prefix_net, uint8_t prefix_len)
{
    uint32_t mask = sw_prefix_len_to_mask(prefix_len);
    uint32_t norm = prefix_net & mask;
    int rc = -1;

    pthread_rwlock_wrlock(&l3->rwlock);
    for (int i = 0; i < MAX_STATIC_ROUTES; i++) {
        if (l3->routes[i].valid && !l3->routes[i].is_connected &&
            l3->routes[i].prefix == norm && l3->routes[i].prefix_len == prefix_len) {
            memset(&l3->routes[i], 0, sizeof(l3->routes[i]));
            rc = 0;
            break;
        }
    }
    pthread_rwlock_unlock(&l3->rwlock);
    return rc;
}

/*
 * [L3 网络协议核心算法] 最长前缀匹配 (Longest Prefix Match, LPM)：
 * 遍历所有匹配的路由条目 ((dst_ip & mask) == prefix)，优先选择 prefix_len 最大的最精确路由；
 * 若 prefix_len 相同，直连路由 (Connected) 优先级高于静态路由 (Static)。
 */
static bool route_lookup_unlocked(sw_l3_engine_t *l3, uint32_t dst_ip_net,
                                  sw_route_entry_t *out_route)
{
    int best_idx = -1;
    int best_plen = -1;

    for (int i = 0; i < MAX_STATIC_ROUTES; i++) {
        const sw_route_entry_t *r = &l3->routes[i];
        if (!r->valid) {
            continue;
        }
        if ((dst_ip_net & r->netmask) == r->prefix) {
            if ((int)r->prefix_len > best_plen ||
                ((int)r->prefix_len == best_plen && r->is_connected)) {
                best_plen = (int)r->prefix_len;
                best_idx  = i;
            }
        }
    }

    if (best_idx < 0) {
        return false;
    }

    *out_route = l3->routes[best_idx];
    /* 若静态路由添加时尚未绑定出接口 VLAN，动态解析下一跳所在 SVI */
    if (!out_route->is_connected && out_route->egress_vlan == 0) {
        sw_svi_t *svi = find_svi_for_nexthop_unlocked(l3, out_route->next_hop_ip);
        if (svi) {
            out_route->egress_vlan = svi->vlan_id;
        }
    }
    return out_route->egress_vlan != 0;
}

bool sw_l3_route_lookup(sw_l3_engine_t *l3, uint32_t dst_ip_net, sw_route_entry_t *out_route)
{
    pthread_rwlock_rdlock(&l3->rwlock);
    bool ok = route_lookup_unlocked(l3, dst_ip_net, out_route);
    pthread_rwlock_unlock(&l3->rwlock);
    return ok;
}

bool sw_l3_is_svi_mac(sw_l3_engine_t *l3, uint16_t vlan_id, const uint8_t dst_mac[MAC_ADDR_LEN])
{
    bool match = false;
    pthread_rwlock_rdlock(&l3->rwlock);
    sw_svi_t *svi = find_svi_by_vlan_unlocked(l3, vlan_id);
    if (svi && memcmp(svi->mac, dst_mac, MAC_ADDR_LEN) == 0) {
        match = true;
    }
    pthread_rwlock_unlock(&l3->rwlock);
    return match;
}

static void arp_learn_unlocked(sw_l3_engine_t *l3, uint32_t ip_net,
                               const uint8_t mac[MAC_ADDR_LEN], uint16_t vlan_id)
{
    if (ip_net == 0 || !mac_is_unicast(mac)) {
        return;
    }
    time_t now = l3_now_sec();
    sw_arp_entry_t *pos = NULL;
    list_for_each_entry(pos, &l3->arp_list, node) {
        if (pos->ip_addr == ip_net) {
            memcpy(pos->mac, mac, MAC_ADDR_LEN);
            pos->vlan_id   = vlan_id;
            pos->last_seen = now;
            return;
        }
    }

    sw_arp_entry_t *e = calloc(1, sizeof(*e));
    if (!e) {
        return;
    }
    e->ip_addr   = ip_net;
    memcpy(e->mac, mac, MAC_ADDR_LEN);
    e->vlan_id   = vlan_id;
    e->last_seen = now;
    list_add(&e->node, &l3->arp_list);
    l3->arp_count++;
}

static bool arp_lookup_unlocked(sw_l3_engine_t *l3, uint32_t ip_net,
                                uint8_t out_mac[MAC_ADDR_LEN])
{
    sw_arp_entry_t *pos = NULL;
    list_for_each_entry(pos, &l3->arp_list, node) {
        if (pos->ip_addr == ip_net) {
            memcpy(out_mac, pos->mac, MAC_ADDR_LEN);
            return true;
        }
    }
    return false;
}

/* 构造并在指定 SVI VLAN 内发送广播 ARP Request 探测下一跳主机 MAC */
static void send_arp_request(sw_l3_engine_t *l3, const sw_svi_t *svi, uint32_t target_ip_net)
{
    if (!l3->tx_fn) {
        return;
    }
    uint8_t frame[ETH_HDR_LEN + sizeof(arp_hdr_t)];
    memset(frame, 0, sizeof(frame));

    eth_hdr_t *eth = (eth_hdr_t *)frame;
    memset(eth->dst_mac, 0xFF, MAC_ADDR_LEN); /* 二层全 F 广播 */
    memcpy(eth->src_mac, svi->mac, MAC_ADDR_LEN);
    eth->ether_type = htons(ETH_TYPE_ARP);

    arp_hdr_t *arp = (arp_hdr_t *)(frame + ETH_HDR_LEN);
    arp->hw_type    = htons(1);
    arp->proto_type = htons(ETH_TYPE_IPV4);
    arp->hw_len     = MAC_ADDR_LEN;
    arp->proto_len  = 4;
    arp->opcode     = htons(ARP_OP_REQUEST);
    memcpy(arp->sender_mac, svi->mac, MAC_ADDR_LEN);
    arp->sender_ip  = svi->ip_addr;
    memset(arp->target_mac, 0x00, MAC_ADDR_LEN); /* ARP 请求中的 Target MAC 填全 0 */
    arp->target_ip  = target_ip_net;

    l3->tx_fn(l3->tx_ctx, svi->vlan_id, frame, sizeof(frame));
}

void sw_l3_handle_arp(sw_l3_engine_t *l3, uint16_t vlan_id, const uint8_t *pkt, size_t len)
{
    if (len < ETH_HDR_LEN + sizeof(arp_hdr_t)) {
        return;
    }
    const arp_hdr_t *arp = (const arp_hdr_t *)(pkt + ETH_HDR_LEN);
    if (ntohs(arp->hw_type) != 1 || ntohs(arp->proto_type) != ETH_TYPE_IPV4) {
        return;
    }

    uint8_t reply_frame[ETH_HDR_LEN + sizeof(arp_hdr_t)];
    bool need_reply = false;

    /* 暂存需要在解锁后发出的已完成 ARP 解析的数据包 */
    sw_pending_pkt_t ready_pkts[MAX_PENDING_PKTS];
    size_t ready_cnt = 0;

    pthread_rwlock_wrlock(&l3->rwlock);

    /* 1. 学习对端 ARP 映射 */
    arp_learn_unlocked(l3, arp->sender_ip, arp->sender_mac, vlan_id);

    /* 2. 检查是否有正在等待该 IP ARP 解析的三层转发报文 */
    sw_svi_t *egress_svi = find_svi_by_vlan_unlocked(l3, vlan_id);
    if (egress_svi) {
        for (int i = 0; i < MAX_PENDING_PKTS; i++) {
            if (l3->pending[i].valid && l3->pending[i].target_ip == arp->sender_ip) {
                ready_pkts[ready_cnt] = l3->pending[i];
                eth_hdr_t *peth = (eth_hdr_t *)ready_pkts[ready_cnt].buf;
                memcpy(peth->dst_mac, arp->sender_mac, MAC_ADDR_LEN);
                memcpy(peth->src_mac, egress_svi->mac, MAC_ADDR_LEN);
                ready_cnt++;
                l3->pending[i].valid = false;
            }
        }
    }

    /* 3. 如果是请求本 VLAN SVI 网关 IP 的 ARP Request，构造单播 ARP Reply */
    if (ntohs(arp->opcode) == ARP_OP_REQUEST && egress_svi &&
        arp->target_ip == egress_svi->ip_addr) {
        eth_hdr_t *reth = (eth_hdr_t *)reply_frame;
        memcpy(reth->dst_mac, arp->sender_mac, MAC_ADDR_LEN);
        memcpy(reth->src_mac, egress_svi->mac, MAC_ADDR_LEN);
        reth->ether_type = htons(ETH_TYPE_ARP);

        arp_hdr_t *rarp = (arp_hdr_t *)(reply_frame + ETH_HDR_LEN);
        rarp->hw_type    = htons(1);
        rarp->proto_type = htons(ETH_TYPE_IPV4);
        rarp->hw_len     = MAC_ADDR_LEN;
        rarp->proto_len  = 4;
        rarp->opcode     = htons(ARP_OP_REPLY);
        memcpy(rarp->sender_mac, egress_svi->mac, MAC_ADDR_LEN);
        rarp->sender_ip  = egress_svi->ip_addr;
        memcpy(rarp->target_mac, arp->sender_mac, MAC_ADDR_LEN);
        rarp->target_ip  = arp->sender_ip;
        need_reply = true;
    }

    pthread_rwlock_unlock(&l3->rwlock);

    /* 在锁外执行实际 I/O 发包，避免持锁期间阻塞或重入死锁（多线程锁设计黄金法则！） */
    if (need_reply && l3->tx_fn) {
        l3->tx_fn(l3->tx_ctx, vlan_id, reply_frame, sizeof(reply_frame));
    }
    for (size_t i = 0; i < ready_cnt; i++) {
        if (l3->tx_fn) {
            l3->tx_fn(l3->tx_ctx, ready_pkts[i].egress_vlan,
                      ready_pkts[i].buf, ready_pkts[i].len);
        }
    }
}

/*
 * [交换机笔试第一大题完整代码映射] 跨 VLAN 三层路由转发流程：
 * 1. 校验 IPv4 首部长度、总长度及首部校验和 (net_checksum16 == 0)；
 * 2. 若目的 IP 是交换机本机 SVI IP 且为 ICMP Echo Request -> 原地构造 ICMP Echo Reply 回复；
 * 3. 否则查路由表 (LPM)：
 *    - 检查 TTL > 1（若 TTL <= 1 则丢弃）；
 *    - TTL 减 1，并重新计算 IPv4 首部校验和（注意：源 IP 和目的 IP 全程保持不变！）；
 *    - 查下一跳 ARP 表：
 *      * 命中：重写二层帧头【源 MAC = 出接口 SVI MAC，目的 MAC = 下一跳主机/路由器 MAC】，送入出 VLAN 转发！
 *      * 未命中：暂存该报文并向出 VLAN 广播发送 ARP Request！
 */
void sw_l3_handle_ipv4(sw_l3_engine_t *l3, uint16_t ingress_vlan, uint8_t *pkt, size_t len)
{
    if (len < ETH_HDR_LEN + IPV4_MIN_HDR_LEN) {
        return;
    }

    eth_hdr_t  *eth = (eth_hdr_t *)pkt;
    ipv4_hdr_t *ip  = (ipv4_hdr_t *)(pkt + ETH_HDR_LEN);

    if (IPV4_GET_VER(ip->ver_ihl) != 4) {
        return;
    }
    size_t ip_hlen = IPV4_GET_HDR_LEN(ip->ver_ihl);
    size_t ip_tlen = (size_t)ntohs(ip->total_len);
    if (ip_hlen < IPV4_MIN_HDR_LEN || ip_tlen < ip_hlen || len < ETH_HDR_LEN + ip_tlen) {
        return;
    }

    /* 校验 IPv4 首部完整性 */
    if (net_checksum16(ip, ip_hlen) != 0) {
        return;
    }

    /* 顺便学习入向直连主机的 ARP 信息，加速反向回包 */
    pthread_rwlock_wrlock(&l3->rwlock);
    sw_svi_t *in_svi = find_svi_by_vlan_unlocked(l3, ingress_vlan);
    if (in_svi && (ip->src_ip & in_svi->netmask) == (in_svi->ip_addr & in_svi->netmask)) {
        arp_learn_unlocked(l3, ip->src_ip, eth->src_mac, ingress_vlan);
    }

    /* 情况 A：目的 IP 就是本交换机的某个 SVI 接口地址（例如主机 ping 网关 192.168.10.254） */
    sw_svi_t *local_svi = find_svi_by_local_ip_unlocked(l3, ip->dst_ip);
    if (local_svi) {
        pthread_rwlock_unlock(&l3->rwlock);
        if (ip->protocol == IP_PROTO_ICMP && ip_tlen >= ip_hlen + sizeof(icmp_hdr_t)) {
            icmp_hdr_t *icmp = (icmp_hdr_t *)((uint8_t *)ip + ip_hlen);
            size_t icmp_len  = ip_tlen - ip_hlen;
            if (icmp->type == ICMP_TYPE_ECHO_REQUEST && net_checksum16(icmp, icmp_len) == 0) {
                /* 交换二层源目 MAC */
                uint8_t tmp_mac[MAC_ADDR_LEN];
                memcpy(tmp_mac, eth->src_mac, MAC_ADDR_LEN);
                memcpy(eth->src_mac, eth->dst_mac, MAC_ADDR_LEN);
                memcpy(eth->dst_mac, tmp_mac, MAC_ADDR_LEN);

                /* 交换三层源目 IP，重置 TTL=64 并重算 IP 校验和 */
                uint32_t tmp_ip = ip->src_ip;
                ip->src_ip = ip->dst_ip;
                ip->dst_ip = tmp_ip;
                ip->ttl    = 64;
                ip->hdr_checksum = 0;
                ip->hdr_checksum = net_checksum16(ip, ip_hlen);

                /* 修改为 ICMP Echo Reply 并重算 ICMP 校验和 */
                icmp->type     = ICMP_TYPE_ECHO_REPLY;
                icmp->checksum = 0;
                icmp->checksum = net_checksum16(icmp, icmp_len);

                if (l3->tx_fn) {
                    l3->tx_fn(l3->tx_ctx, ingress_vlan, pkt, ETH_HDR_LEN + ip_tlen);
                }
            }
        }
        return;
    }

    /* 情况 B：跨网段/跨 VLAN 三层路由转发 */
    if (ip->ttl <= 1) {
        pthread_rwlock_unlock(&l3->rwlock);
        return; /* TTL 耗尽丢弃 */
    }

    sw_route_entry_t route;
    if (!route_lookup_unlocked(l3, ip->dst_ip, &route)) {
        pthread_rwlock_unlock(&l3->rwlock);
        return; /* 无匹配路由，丢弃 */
    }

    sw_svi_t *out_svi = find_svi_by_vlan_unlocked(l3, route.egress_vlan);
    if (!out_svi) {
        pthread_rwlock_unlock(&l3->rwlock);
        return;
    }

    uint32_t nexthop_ip = route.is_connected ? ip->dst_ip : route.next_hop_ip;

    /* 修改 IP 首部：TTL 减 1 并重算 IP 首部校验和 */
    ip->ttl--;
    ip->hdr_checksum = 0;
    ip->hdr_checksum = net_checksum16(ip, ip_hlen);

    uint8_t nexthop_mac[MAC_ADDR_LEN];
    bool arp_hit = arp_lookup_unlocked(l3, nexthop_ip, nexthop_mac);
    sw_svi_t out_svi_copy = *out_svi;

    if (!arp_hit) {
        /* 缓存当前待转发数据包，等待 ARP Reply 到达后自动发出 */
        if (len <= sizeof(l3->pending[0].buf)) {
            int slot = 0;
            for (int i = 0; i < MAX_PENDING_PKTS; i++) {
                if (!l3->pending[i].valid) {
                    slot = i;
                    break;
                }
            }
            l3->pending[slot].valid       = true;
            l3->pending[slot].target_ip   = nexthop_ip;
            l3->pending[slot].egress_vlan = out_svi_copy.vlan_id;
            l3->pending[slot].created_at  = l3_now_sec();
            l3->pending[slot].len         = len;
            memcpy(l3->pending[slot].buf, pkt, len);
        }
        pthread_rwlock_unlock(&l3->rwlock);
        send_arp_request(l3, &out_svi_copy, nexthop_ip);
        return;
    }

    pthread_rwlock_unlock(&l3->rwlock);

    /* ARP 命中：重写二层以太网帧头源目 MAC，切入目标 VLAN 进行二层转发！ */
    memcpy(eth->src_mac, out_svi_copy.mac, MAC_ADDR_LEN);
    memcpy(eth->dst_mac, nexthop_mac, MAC_ADDR_LEN);

    if (l3->tx_fn) {
        l3->tx_fn(l3->tx_ctx, out_svi_copy.vlan_id, pkt, len);
    }
}

size_t sw_l3_age_sweep(sw_l3_engine_t *l3)
{
    time_t now     = l3_now_sec();
    size_t expired = 0;

    pthread_rwlock_wrlock(&l3->rwlock);

    sw_arp_entry_t *pos = NULL, *n = NULL;
    list_for_each_entry_safe(pos, n, &l3->arp_list, node) {
        if ((now - pos->last_seen) >= (time_t)l3->arp_aging_sec) {
            list_del(&pos->node);
            free(pos);
            l3->arp_count--;
            expired++;
        }
    }

    /* 清理超过 3 秒仍未收到 ARP 应答的暂存报文 */
    for (int i = 0; i < MAX_PENDING_PKTS; i++) {
        if (l3->pending[i].valid && (now - l3->pending[i].created_at) >= 3) {
            l3->pending[i].valid = false;
        }
    }

    pthread_rwlock_unlock(&l3->rwlock);
    return expired;
}
