#include "sai/sai.h"
#include "common/ipc_proto.h"
#include "common/net_hdr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

/*
 * ============================================================================
 * sw_ctrlplane: 交换机控制面守护进程 (对标 SONiC orchagent + syncd + portsyncd)
 *
 * [Linux 系统编程核心综合实战]
 * 使用单个原生 epoll Reactor 事件循环，同时驱动 3 类 Linux 内核文件描述符：
 *   1. Unix Domain Socket (/tmp/miniswitch_ctrl.sock): 接收 sw_cli 配置与查询指令；
 *   2. Linux Netlink Socket (NETLINK_ROUTE / RTMGRP_LINK): 实时监听内核网卡 UP/DOWN 事件；
 *   3. Linux timerfd (CLOCK_MONOTONIC): 无信号安全的周期性定时器 fd！
 * 所有下发操作均严格通过纯 C 函数指针表 (libsai_vswitch.so) 调用，所有 show 查询零拷贝读共享内存！
 * ============================================================================
 */

static volatile sig_atomic_t g_ctrl_running = 1;

typedef struct ctrl_ctx {
    int                             cli_listen_fd;
    int                             netlink_fd;
    int                             timer_fd;
    const sw_shm_state_t           *shm;
    const sai_vlan_api_t           *vlan_api;
    const sai_port_api_t           *port_api;
    const sai_fdb_api_t            *fdb_api;
    const sai_router_interface_api_t *rif_api;
    const sai_route_api_t          *route_api;
} ctrl_ctx_t;

static void on_sig(int sig)
{
    (void)sig;
    g_ctrl_running = 0;
}

/* 创建监听内核网卡链路事件 (RTMGRP_LINK) 的非阻塞 Netlink Socket */
static int open_netlink_link_monitor(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) {
        perror("socket(AF_NETLINK)");
        return -1;
    }

    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    sa.nl_groups = RTMGRP_LINK; /* 订阅网卡创建/删除/UP/DOWN 内核组播组 */

    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        perror("bind(AF_NETLINK)");
        close(fd);
        return -1;
    }
    return fd;
}

/* 解析 Linux 内核发来的 rtnetlink 网卡状态变更通知 */
static void handle_netlink_events(int nl_fd)
{
    uint8_t buf[4096];
    while (1) {
        ssize_t len = recv(nl_fd, buf, sizeof(buf), 0);
        if (len <= 0) {
            break;
        }
        for (struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
             NLMSG_OK(nlh, (uint32_t)len);
             nlh = NLMSG_NEXT(nlh, len)) {
            if (nlh->nlmsg_type == NLMSG_DONE || nlh->nlmsg_type == NLMSG_ERROR) {
                break;
            }
            if (nlh->nlmsg_type == RTM_NEWLINK || nlh->nlmsg_type == RTM_DELLINK) {
                struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(nlh);
                struct rtattr *rta = IFLA_RTA(ifi);
                int rta_len = (int)IFLA_PAYLOAD(nlh);
                const char *ifname = "unknown";

                for (; RTA_OK(rta, rta_len); rta = RTA_NEXT(rta, rta_len)) {
                    if (rta->rta_type == IFLA_IFNAME) {
                        ifname = (const char *)RTA_DATA(rta);
                    }
                }
                bool is_up = (ifi->ifi_flags & IFF_RUNNING) != 0;
                printf("[Netlink] 内核网卡事件: %-8s (index=%d) -> %s\n",
                       ifname, ifi->ifi_index,
                       (nlh->nlmsg_type == RTM_DELLINK) ? "REMOVED" : (is_up ? "LINK_UP" : "LINK_DOWN"));
                fflush(stdout);
            }
        }
    }
}

/* 创建每 5 秒触发一次的 timerfd */
static int create_periodic_timerfd(int interval_sec)
{
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0) {
        perror("timerfd_create");
        return -1;
    }
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec    = interval_sec;
    its.it_interval.tv_sec = interval_sec;
    if (timerfd_settime(tfd, 0, &its, NULL) < 0) {
        perror("timerfd_settime");
        close(tfd);
        return -1;
    }
    return tfd;
}

/* 安全追加格式化字符串到输出缓冲区 */
static void buf_append(char *out, size_t max_len, size_t *off, const char *fmt, ...)
{
    if (*off >= max_len) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *off, max_len - *off, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t added = (size_t)n;
        *off = (*off + added < max_len) ? (*off + added) : (max_len - 1);
    }
}

/* 解析 CIDR 字符串如 "192.168.10.254/24" */
static int parse_cidr_ip4(const char *cidr, uint32_t *out_ip_net, uint8_t *out_plen)
{
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s", cidr);
    char *slash = strchr(tmp, '/');
    if (!slash) {
        return -1;
    }
    *slash = '\0';
    int plen = atoi(slash + 1);
    if (plen < 0 || plen > 32) {
        return -1;
    }
    struct in_addr addr;
    if (inet_pton(AF_INET, tmp, &addr) != 1) {
        return -1;
    }
    *out_ip_net = addr.s_addr;
    *out_plen   = (uint8_t)plen;
    return 0;
}

/* 解析 MAC 字符串如 "00:11:22:33:44:55" */
static int parse_mac_str(const char *s, uint8_t mac[6])
{
    unsigned int b[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return -1;
    }
    for (int i = 0; i < 6; i++) {
        mac[i] = (uint8_t)(b[i] & 0xFFU);
    }
    return 0;
}

/* 按端口名 (如 swp1) 或端口号 (如 1) 查找逻辑端口号 */
static uint32_t resolve_port_id(const sw_shm_state_t *snap, const char *token)
{
    for (uint32_t i = 0; i < snap->num_ports; i++) {
        if (strcmp(snap->ports[i].ifname, token) == 0) {
            return snap->ports[i].port_id;
        }
    }
    int id = atoi(token);
    return (id >= 1 && id <= MAX_SW_PORTS) ? (uint32_t)id : 0;
}

static void format_show_command(ctrl_ctx_t *ctx, const char *target, char *out, size_t max_len)
{
    if (!ctx->shm) {
        ctx->shm = sw_shm_open_reader(SW_SHM_NAME);
    }
    sw_shm_state_t snap;
    if (!ctx->shm || sw_shm_read_snapshot(ctx->shm, &snap) < 0) {
        snprintf(out, max_len, "错误: 无法读取转发面共享内存 (%s)，请确认 sw_dataplane 已启动。\n", SW_SHM_NAME);
        return;
    }

    size_t off = 0;
    if (strcmp(target, "port") == 0) {
        buf_append(out, max_len, &off, "%-6s %-8s %-18s %-8s %-6s %-10s %-10s\n",
                   "Port", "IfName", "MAC", "Mode", "PVID", "RX_Pkts", "TX_Pkts");
        buf_append(out, max_len, &off, "----------------------------------------------------------------------\n");
        for (uint32_t i = 0; i < snap.num_ports; i++) {
            char mstr[20];
            mac_to_str(snap.ports[i].mac, mstr, sizeof(mstr));
            buf_append(out, max_len, &off, "%-6u %-8s %-18s %-8s %-6u %-10lu %-10lu\n",
                       snap.ports[i].port_id, snap.ports[i].ifname, mstr,
                       (snap.ports[i].mode == 0) ? "ACCESS" : "TRUNK",
                       snap.ports[i].pvid,
                       (unsigned long)snap.ports[i].rx_pkts,
                       (unsigned long)snap.ports[i].tx_pkts);
        }
    } else if (strcmp(target, "vlan") == 0) {
        buf_append(out, max_len, &off, "%-8s %-30s\n", "VLAN_ID", "Member_Ports");
        buf_append(out, max_len, &off, "----------------------------------------\n");
        for (uint32_t i = 0; i < snap.num_vlans; i++) {
            char plist[128] = "";
            size_t poff = 0;
            for (uint32_t p = 0; p < snap.num_ports; p++) {
                uint32_t pid = snap.ports[p].port_id;
                if (snap.vlans[i].member_port_mask & (1U << pid)) {
                    buf_append(plist, sizeof(plist), &poff, "%s ", snap.ports[p].ifname);
                }
            }
            buf_append(out, max_len, &off, "%-8u %-30s\n",
                       snap.vlans[i].vlan_id, plist[0] ? plist : "(none)");
        }
    } else if (strcmp(target, "mac") == 0) {
        buf_append(out, max_len, &off, "%-6s %-20s %-8s %-10s %-8s\n",
                   "VLAN", "MAC_Address", "Port", "Type", "Age(s)");
        buf_append(out, max_len, &off, "--------------------------------------------------------\n");
        for (uint32_t i = 0; i < snap.num_fdbs; i++) {
            char mstr[20];
            mac_to_str(snap.fdbs[i].mac, mstr, sizeof(mstr));
            buf_append(out, max_len, &off, "%-6u %-20s %-8u %-10s %-8u\n",
                       snap.fdbs[i].vlan_id, mstr, snap.fdbs[i].port_id,
                       snap.fdbs[i].is_static ? "STATIC" : "DYNAMIC",
                       snap.fdbs[i].age_sec);
        }
    } else if (strcmp(target, "intf") == 0) {
        buf_append(out, max_len, &off, "%-10s %-20s %-20s\n", "Interface", "IPv4_Address", "Router_MAC");
        buf_append(out, max_len, &off, "----------------------------------------------------\n");
        for (uint32_t i = 0; i < snap.num_svis; i++) {
            char ipstr[INET_ADDRSTRLEN], cidr[32], mstr[20];
            ip_to_str(snap.svis[i].ip_addr, ipstr, sizeof(ipstr));
            snprintf(cidr, sizeof(cidr), "%s/%u", ipstr, snap.svis[i].prefix_len);
            mac_to_str(snap.svis[i].mac, mstr, sizeof(mstr));
            buf_append(out, max_len, &off, "Vlanif%-4u %-20s %-20s\n",
                       snap.svis[i].vlan_id, cidr, mstr);
        }
    } else if (strcmp(target, "arp") == 0) {
        buf_append(out, max_len, &off, "%-18s %-20s %-8s %-8s\n", "IP_Address", "MAC_Address", "VLAN", "Age(s)");
        buf_append(out, max_len, &off, "--------------------------------------------------------\n");
        for (uint32_t i = 0; i < snap.num_arps; i++) {
            char ipstr[INET_ADDRSTRLEN], mstr[20];
            ip_to_str(snap.arps[i].ip_addr, ipstr, sizeof(ipstr));
            mac_to_str(snap.arps[i].mac, mstr, sizeof(mstr));
            buf_append(out, max_len, &off, "%-18s %-20s %-8u %-8u\n",
                       ipstr, mstr, snap.arps[i].vlan_id, snap.arps[i].age_sec);
        }
    } else if (strcmp(target, "route") == 0) {
        buf_append(out, max_len, &off, "%-20s %-10s %-18s %-10s\n", "Destination", "Proto", "Next_Hop", "Egress");
        buf_append(out, max_len, &off, "------------------------------------------------------------\n");
        for (uint32_t i = 0; i < snap.num_routes; i++) {
            char pstr[INET_ADDRSTRLEN], cidr[32], nhstr[INET_ADDRSTRLEN];
            ip_to_str(snap.routes[i].prefix, pstr, sizeof(pstr));
            snprintf(cidr, sizeof(cidr), "%s/%u", pstr, snap.routes[i].prefix_len);
            if (snap.routes[i].is_connected) {
                snprintf(nhstr, sizeof(nhstr), "Direct");
            } else {
                ip_to_str(snap.routes[i].next_hop_ip, nhstr, sizeof(nhstr));
            }
            buf_append(out, max_len, &off, "%-20s %-10s %-18s Vlanif%-4u\n",
                       cidr, snap.routes[i].is_connected ? "CONNECTED" : "STATIC",
                       nhstr, snap.routes[i].egress_vlan);
        }
    } else {
        snprintf(out, max_len, "未知的 show 子命令 '%s' (支持: port | vlan | mac | intf | arp | route)\n", target);
    }
}

/* 解析并执行来自 sw_cli 的单条命令，通过 SAI C 接口下发到转发面 */
static void execute_cli_command(ctrl_ctx_t *ctx, char *cmdline, char *out, size_t max_len)
{
    char *toks[12];
    int ntok = 0;
    char *saveptr = NULL;
    for (char *t = strtok_r(cmdline, " \t\r\n", &saveptr);
         t != NULL && ntok < 12;
         t = strtok_r(NULL, " \t\r\n", &saveptr)) {
        toks[ntok++] = t;
    }

    if (ntok == 0) {
        snprintf(out, max_len, "空命令\n");
        return;
    }

    if (strcmp(toks[0], "show") == 0 && ntok >= 2) {
        format_show_command(ctx, toks[1], out, max_len);
        return;
    }

    /* 确保共享内存已打开（用于按网口名 swp1 解析 port_id） */
    if (!ctx->shm) {
        ctx->shm = sw_shm_open_reader(SW_SHM_NAME);
    }
    sw_shm_state_t snap;
    memset(&snap, 0, sizeof(snap));
    if (ctx->shm) {
        sw_shm_read_snapshot(ctx->shm, &snap);
    }

    /* 1. vlan add|del <vid> */
    if (strcmp(toks[0], "vlan") == 0 && ntok >= 3) {
        uint16_t vid = (uint16_t)atoi(toks[2]);
        if (strcmp(toks[1], "add") == 0) {
            sai_object_id_t oid = SAI_NULL_OBJECT_ID;
            sai_attribute_t attr = { .id = SAI_VLAN_ATTR_VLAN_ID, .value.u16 = vid };
            sai_status_t st = ctx->vlan_api->create_vlan(&oid, 0, 1, &attr);
            snprintf(out, max_len, (st == SAI_STATUS_SUCCESS)
                     ? "OK: 创建 VLAN %u 成功 (SAI OID=0x%lx)\n"
                     : "ERROR: 创建 VLAN %u 失败\n", vid, (unsigned long)oid);
            return;
        } else if (strcmp(toks[1], "del") == 0) {
            sai_object_id_t oid = SAI_OID_MAKE(SAI_OBJECT_TYPE_VLAN, vid);
            sai_status_t st = ctx->vlan_api->remove_vlan(oid);
            snprintf(out, max_len, (st == SAI_STATUS_SUCCESS)
                     ? "OK: 删除 VLAN %u 成功\n" : "ERROR: 删除 VLAN %u 失败\n", vid);
            return;
        }
    }

    /* 2. port set <ifname|id> access <pvid> | trunk <native_pvid> <v1,v2,...> */
    if (strcmp(toks[0], "port") == 0 && ntok >= 5 && strcmp(toks[1], "set") == 0) {
        uint32_t pid = resolve_port_id(&snap, toks[2]);
        if (pid == 0) {
            snprintf(out, max_len, "ERROR: 找不到交换机端口 '%s'\n", toks[2]);
            return;
        }
        sai_object_id_t port_oid = SAI_OID_MAKE(SAI_OBJECT_TYPE_PORT, pid);
        uint16_t pvid = (uint16_t)atoi(toks[4]);

        sai_attribute_t pvid_attr = { .id = SAI_PORT_ATTR_PORT_VLAN_ID, .value.u16 = pvid };
        if (strcmp(toks[3], "access") == 0) {
            sai_status_t st = ctx->port_api->set_port_attribute(port_oid, &pvid_attr);
            snprintf(out, max_len, (st == SAI_STATUS_SUCCESS)
                     ? "OK: 端口 %s 设为 ACCESS (VLAN %u)\n"
                     : "ERROR: 设置端口 %s 失败（请确认 VLAN 已创建）\n", toks[2], pvid);
            return;
        } else if (strcmp(toks[3], "trunk") == 0 && ntok >= 6) {
            ctx->port_api->set_port_attribute(port_oid, &pvid_attr);
            uint16_t vlist[64];
            uint32_t vcnt = 0;
            char *sp = NULL;
            for (char *v = strtok_r(toks[5], ",", &sp); v && vcnt < 64; v = strtok_r(NULL, ",", &sp)) {
                vlist[vcnt++] = (uint16_t)atoi(v);
            }
            sai_attribute_t tr_attr;
            tr_attr.id = SAI_PORT_ATTR_TRUNK_VLAN_LIST;
            tr_attr.value.vlanlist.list  = vlist;
            tr_attr.value.vlanlist.count = vcnt;
            sai_status_t st = ctx->port_api->set_port_attribute(port_oid, &tr_attr);
            snprintf(out, max_len, (st == SAI_STATUS_SUCCESS)
                     ? "OK: 端口 %s 设为 TRUNK (Native=%u, Allowed=%u 个 VLAN)\n"
                     : "ERROR: 设置 TRUNK 端口失败\n", toks[2], pvid, vcnt);
            return;
        }
    }

    /* 3. fdb flush | fdb add <vid> <mac> <port> */
    if (strcmp(toks[0], "fdb") == 0 && ntok >= 2) {
        if (strcmp(toks[1], "flush") == 0) {
            sai_status_t st = ctx->fdb_api->flush_fdb_entries(0, 0, NULL);
            snprintf(out, max_len, (st == SAI_STATUS_SUCCESS)
                     ? "OK: 动态 MAC 地址表已清空\n" : "ERROR: 清空 FDB 失败\n");
            return;
        } else if (strcmp(toks[1], "add") == 0 && ntok >= 5) {
            sai_fdb_entry_t fe;
            memset(&fe, 0, sizeof(fe));
            fe.bv_id = (uint16_t)atoi(toks[2]);
            uint32_t pid = resolve_port_id(&snap, toks[4]);
            if (parse_mac_str(toks[3], fe.mac_address) < 0 || pid == 0) {
                snprintf(out, max_len, "ERROR: MAC 格式或端口无效\n");
                return;
            }
            sai_attribute_t attr = {
                .id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID,
                .value.oid = SAI_OID_MAKE(SAI_OBJECT_TYPE_PORT, pid)
            };
            sai_status_t st = ctx->fdb_api->create_fdb_entry(&fe, 1, &attr);
            snprintf(out, max_len, (st == SAI_STATUS_SUCCESS)
                     ? "OK: 静态 MAC 表项添加成功\n" : "ERROR: 添加静态 MAC 失败\n");
            return;
        }
    }

    /* 4. intf add <vid> <ip/plen> | intf del <vid> */
    if (strcmp(toks[0], "intf") == 0 && ntok >= 3) {
        uint16_t vid = (uint16_t)atoi(toks[2]);
        if (strcmp(toks[1], "add") == 0 && ntok >= 4) {
            uint32_t ip_net = 0;
            uint8_t plen = 0;
            if (parse_cidr_ip4(toks[3], &ip_net, &plen) < 0) {
                snprintf(out, max_len, "ERROR: CIDR 格式错误，示例: 192.168.10.254/24\n");
                return;
            }
            sai_attribute_t attrs[3] = {
                { .id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID,    .value.u16 = vid },
                { .id = SAI_ROUTER_INTERFACE_ATTR_IP4_ADDR,   .value.ip4 = ip_net },
                { .id = SAI_ROUTER_INTERFACE_ATTR_PREFIX_LEN, .value.u8  = plen }
            };
            sai_object_id_t rif_oid = SAI_NULL_OBJECT_ID;
            sai_status_t st = ctx->rif_api->create_router_interface(&rif_oid, 0, 3, attrs);
            if (st == SAI_STATUS_SUCCESS) {
                snprintf(out, max_len, "OK: 创建三层网关接口 Vlanif%u (%s) 成功\n", vid, toks[3]);
            } else {
                snprintf(out, max_len, "ERROR: 创建 Vlanif%u 失败（请先创建对应 VLAN）\n", vid);
            }
            return;
        } else if (strcmp(toks[1], "del") == 0) {
            sai_object_id_t rif_oid = SAI_OID_MAKE(SAI_OBJECT_TYPE_ROUTER_INTERFACE, vid);
            sai_status_t st = ctx->rif_api->remove_router_interface(rif_oid);
            if (st == SAI_STATUS_SUCCESS) {
                snprintf(out, max_len, "OK: 删除 Vlanif%u 成功\n", vid);
            } else {
                snprintf(out, max_len, "ERROR: 删除 Vlanif%u 失败\n", vid);
            }
            return;
        }
    }

    /* 5. route add <prefix/plen> <nexthop_ip> | route del <prefix/plen> */
    if (strcmp(toks[0], "route") == 0 && ntok >= 3) {
        sai_route_entry_t re;
        memset(&re, 0, sizeof(re));
        if (parse_cidr_ip4(toks[2], &re.prefix_ip4, &re.prefix_len) < 0) {
            snprintf(out, max_len, "ERROR: 路由前缀格式错误，示例: 10.0.0.0/8\n");
            return;
        }
        if (strcmp(toks[1], "add") == 0 && ntok >= 4) {
            struct in_addr nh;
            if (inet_pton(AF_INET, toks[3], &nh) != 1) {
                snprintf(out, max_len, "ERROR: 下一跳 IP 格式错误\n");
                return;
            }
            sai_attribute_t attr = { .id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_IP4, .value.ip4 = nh.s_addr };
            sai_status_t st = ctx->route_api->create_route_entry(&re, 1, &attr);
            snprintf(out, max_len, (st == SAI_STATUS_SUCCESS)
                     ? "OK: 添加静态路由 %s -> %s 成功\n"
                     : "ERROR: 添加静态路由失败\n", toks[2], toks[3]);
            return;
        } else if (strcmp(toks[1], "del") == 0) {
            sai_status_t st = ctx->route_api->remove_route_entry(&re);
            snprintf(out, max_len, (st == SAI_STATUS_SUCCESS)
                     ? "OK: 删除静态路由 %s 成功\n" : "ERROR: 删除静态路由失败\n", toks[2]);
            return;
        }
    }

    snprintf(out, max_len, "未知或参数不完整的命令，请运行 `sw_cli help` 查看用法。\n");
}

static void handle_cli_client(ctrl_ctx_t *ctx)
{
    int cfd = accept(ctx->cli_listen_fd, NULL, NULL);
    if (cfd < 0) {
        return;
    }
    char req_buf[512];
    ssize_t n = recv(cfd, req_buf, sizeof(req_buf) - 1, 0);
    if (n > 0) {
        req_buf[n] = '\0';
        char resp_buf[8192];
        execute_cli_command(ctx, req_buf, resp_buf, sizeof(resp_buf));
        (void)send(cfd, resp_buf, strlen(resp_buf), 0);
    }
    close(cfd);
}

int main(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    ctrl_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.cli_listen_fd = -1;
    ctx.netlink_fd    = -1;
    ctx.timer_fd      = -1;

    /* 初始化 SAI 纯 C 接口表 */
    sai_api_initialize(SW_DP_SOCK_PATH);
    sai_api_query(SAI_API_VLAN,             (void **)&ctx.vlan_api);
    sai_api_query(SAI_API_PORT,             (void **)&ctx.port_api);
    sai_api_query(SAI_API_FDB,              (void **)&ctx.fdb_api);
    sai_api_query(SAI_API_ROUTER_INTERFACE, (void **)&ctx.rif_api);
    sai_api_query(SAI_API_ROUTE,            (void **)&ctx.route_api);

    ctx.shm           = sw_shm_open_reader(SW_SHM_NAME);
    ctx.cli_listen_fd = sw_unix_server_listen(SW_CTRL_CLI_SOCK_PATH);
    ctx.netlink_fd    = open_netlink_link_monitor();
    ctx.timer_fd      = create_periodic_timerfd(5);

    if (ctx.cli_listen_fd < 0 || ctx.netlink_fd < 0 || ctx.timer_fd < 0) {
        fprintf(stderr, "[sw_ctrlplane] 初始化系统套接字失败\n");
        return EXIT_FAILURE;
    }

    int epfd = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev;

    ev.events  = EPOLLIN;
    ev.data.fd = ctx.cli_listen_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, ctx.cli_listen_fd, &ev);

    ev.events  = EPOLLIN;
    ev.data.fd = ctx.netlink_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, ctx.netlink_fd, &ev);

    ev.events  = EPOLLIN;
    ev.data.fd = ctx.timer_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, ctx.timer_fd, &ev);

    printf("[sw_ctrlplane] 控制面已启动 (pid=%d, cli_sock=%s, Netlink+timerfd 已挂载 epoll)\n",
           getpid(), SW_CTRL_CLI_SOCK_PATH);
    fflush(stdout);

    struct epoll_event events[8];
    while (g_ctrl_running) {
        int nfds = epoll_wait(epfd, events, 8, 500);
        if (nfds < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (int i = 0; i < nfds; i++) {
            int fd = events[i].data.fd;
            if (fd == ctx.cli_listen_fd) {
                handle_cli_client(&ctx);
            } else if (fd == ctx.netlink_fd) {
                handle_netlink_events(ctx.netlink_fd);
            } else if (fd == ctx.timer_fd) {
                uint64_t expirations = 0;
                /* timerfd 触发后必须 read 读出 8 字节计数，否则 LT 模式下会持续触发！ */
                if (read(ctx.timer_fd, &expirations, sizeof(expirations)) > 0 && !ctx.shm) {
                    ctx.shm = sw_shm_open_reader(SW_SHM_NAME);
                }
            }
        }
    }

    close(epfd);
    close(ctx.timer_fd);
    close(ctx.netlink_fd);
    close(ctx.cli_listen_fd);
    unlink(SW_CTRL_CLI_SOCK_PATH);
    if (ctx.shm) {
        sw_shm_close(ctx.shm, false, NULL);
    }
    sai_api_uninitialize();
    printf("[sw_ctrlplane] 已退出\n");
    return EXIT_SUCCESS;
}
