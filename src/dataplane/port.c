#include "dataplane/port.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>

int sw_port_open(sw_port_t *port, uint32_t port_id, const char *ifname)
{
    memset(port, 0, sizeof(*port));
    port->port_id = port_id;
    port->raw_fd  = -1;
    port->mode    = SW_PORT_MODE_ACCESS;
    port->pvid    = 1;
    snprintf(port->ifname, sizeof(port->ifname), "%s", ifname);

    /*
     * 1. 创建链路层原始套接字 AF_PACKET + SOCK_RAW
     * ETH_P_ALL 表示抓取所有二层协议帧（ARP、IPv4、802.1Q VLAN 等）
     * 注意：需要 root 权限或 CAP_NET_RAW 能力
     */
    int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
    if (fd < 0) {
        perror("socket(AF_PACKET)");
        return -1;
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);

    /* 2. 通过 ioctl 获取网卡内核索引 (ifindex) */
    if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
        fprintf(stderr, "ioctl(SIOCGIFINDEX, %s) failed: %s\n", ifname, strerror(errno));
        close(fd);
        return -1;
    }
    port->ifindex = ifr.ifr_ifindex;

    /* 3. 获取网卡硬件 MAC 地址 */
    if (ioctl(fd, SIOCGIFHWADDR, &ifr) == 0) {
        memcpy(port->mac, ifr.ifr_hwaddr.sa_data, MAC_ADDR_LEN);
    }

    /*
     * 4. [交换机核心细节] 开启网卡混杂模式 (IFF_PROMISC)
     * 默认情况下网卡只接收目的 MAC 是自己或广播的帧；
     * 作为交换机端口，必须接收所有经过该端口的未知单播帧以完成二层学习与转发！
     */
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
        perror("ioctl(SIOCGIFFLAGS)");
        close(fd);
        return -1;
    }
    ifr.ifr_flags |= (IFF_UP | IFF_PROMISC);
    if (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0) {
        perror("ioctl(SIOCSIFFLAGS IFF_PROMISC)");
        close(fd);
        return -1;
    }

    /*
     * 5. 开启 PACKET_AUXDATA 辅助数据：
     * Linux 内核收到带 802.1Q VLAN Tag 的帧时，默认会将 4 字节 VLAN 头剥离到辅助控制信息中；
     * 开启该选项后，我们在 recvmsg() 中能读回 tp_vlan_tci 并无损还原原始 802.1Q 帧！
     */
    int aux_on = 1;
    if (setsockopt(fd, SOL_PACKET, PACKET_AUXDATA, &aux_on, sizeof(aux_on)) < 0) {
        perror("setsockopt(PACKET_AUXDATA)");
        close(fd);
        return -1;
    }

    /* 6. 将 Raw Socket 绑定到这一个具体的交换机端口上 */
    struct sockaddr_ll sll;
    memset(&sll, 0, sizeof(sll));
    sll.sll_family   = AF_PACKET;
    sll.sll_ifindex  = port->ifindex;
    sll.sll_protocol = htons(ETH_P_ALL);

    if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
        perror("bind(AF_PACKET)");
        close(fd);
        return -1;
    }

    /* 7. [Linux 系统编程考点] 设置非阻塞 I/O (O_NONBLOCK)，配合 epoll 使用 */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("fcntl(O_NONBLOCK)");
        close(fd);
        return -1;
    }

    port->raw_fd = fd;
    char mac_str[20];
    mac_to_str(port->mac, mac_str, sizeof(mac_str));
    printf("[PORT %u] 绑定网口 %-6s (ifindex=%d, mac=%s, fd=%d) 成功\n",
           port->port_id, port->ifname, port->ifindex, mac_str, port->raw_fd);
    return 0;
}

ssize_t sw_port_recv(sw_port_t *port, uint8_t *buf, size_t max_len)
{
    if (max_len < ETH_HDR_LEN + VLAN_TAG_LEN) {
        return -1;
    }

    struct sockaddr_ll sll;
    struct iovec iov = {
        .iov_base = buf,
        .iov_len  = max_len - VLAN_TAG_LEN /* 预留 4 字节以备还原 VLAN Tag */
    };
    uint8_t cmsg_buf[CMSG_SPACE(sizeof(struct tpacket_auxdata))];

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_name       = &sll;
    msg.msg_namelen    = sizeof(sll);
    msg.msg_iov        = &iov;
    msg.msg_iovlen     = 1;
    msg.msg_control    = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);

    ssize_t n = recvmsg(port->raw_fd, &msg, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0; /* 非阻塞套接字当前已读空 */
        }
        return -1;
    }

    /*
     * 过滤掉本端口自己发出去的报文 (PACKET_OUTGOING)，
     * 否则交换机把包发出去后又会被自己的 ETH_P_ALL 抓回来形成死循环！
     */
    if (sll.sll_pkttype == PACKET_OUTGOING) {
        return 0;
    }

    /* 检查内核是否剥离了 802.1Q VLAN Tag，若是则将其重新插回 src_mac 之后 */
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
         cmsg != NULL;
         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_PACKET &&
            cmsg->cmsg_type == PACKET_AUXDATA &&
            cmsg->cmsg_len >= CMSG_LEN(sizeof(struct tpacket_auxdata))) {
            const struct tpacket_auxdata *aux =
                (const struct tpacket_auxdata *)CMSG_DATA(cmsg);
            if ((aux->tp_status & TP_STATUS_VLAN_VALID) && n >= (ssize_t)ETH_HDR_LEN) {
                /* 注意：重叠内存区间搬移必须使用 memmove 而非 memcpy！（笔试经典考点） */
                memmove(buf + 12 + VLAN_TAG_LEN, buf + 12, (size_t)n - 12);
                uint16_t tpid = htons(ETH_TYPE_8021Q);
                uint16_t tci  = htons((uint16_t)aux->tp_vlan_tci);
                memcpy(buf + 12, &tpid, 2);
                memcpy(buf + 14, &tci, 2);
                n += VLAN_TAG_LEN;
            }
            break;
        }
    }

    port->rx_pkts++;
    return n;
}

ssize_t sw_port_send(sw_port_t *port, const uint8_t *buf, size_t len)
{
    struct sockaddr_ll sll;
    memset(&sll, 0, sizeof(sll));
    sll.sll_family  = AF_PACKET;
    sll.sll_ifindex = port->ifindex;
    sll.sll_halen   = MAC_ADDR_LEN;
    if (len >= MAC_ADDR_LEN) {
        memcpy(sll.sll_addr, buf, MAC_ADDR_LEN);
    }

    ssize_t sent = sendto(port->raw_fd, buf, len, 0,
                          (struct sockaddr *)&sll, sizeof(sll));
    if (sent > 0) {
        port->tx_pkts++;
    }
    return sent;
}

void sw_port_close(sw_port_t *port)
{
    if (port && port->raw_fd >= 0) {
        close(port->raw_fd);
        port->raw_fd = -1;
    }
}
