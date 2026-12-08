#!/usr/bin/env bash
# 搭建完整的 L2 VLAN (Access + Trunk) 与 L3 跨网段路由实验拓扑
#
# 实验拓扑:
#   h1 (192.168.10.1/24, gw .254) --- (swp1: Access VLAN 10) +--------------------+
#   h2 (192.168.10.2/24, gw .254) --- (swp2: Access VLAN 10) |                    |
#   h3 (192.168.20.1/24, gw .254) --- (swp3: Access VLAN 20) |  sw (MiniSwitch-C) |
#   h4 (Trunk 802.1Q subif .20:       (swp4: Trunk 1,10,20)  |                    |
#       192.168.20.2/24, gw .254) ---                        +--------------------+

set -e

if [ "$(id -u)" -ne 0 ]; then
    echo "请使用 sudo 运行此脚本: sudo $0"
    exit 1
fi

"$(dirname "$0")/topo_clean.sh" >/dev/null 2>&1 || true

echo "[1/3] 创建交换机命名空间 (sw) 与 4 台测试主机命名空间 (h1..h4)..."
for ns in sw h1 h2 h3 h4; do
    ip netns add "$ns"
    ip netns exec "$ns" sysctl -qw net.ipv6.conf.all.disable_ipv6=1
    ip netns exec "$ns" ip link set lo up
done
ip netns exec sw sysctl -qw net.ipv4.ip_forward=0

echo "[2/3] 连接 4 对 veth 虚拟网线到交换机端口 swp1..swp4..."
for i in 1 2 3 4; do
    ip link add "h${i}-eth0" type veth peer name "swp${i}"
    ip link set "h${i}-eth0" netns "h${i}"
    ip link set "swp${i}" netns sw
    ip netns exec "h${i}" ip link set "h${i}-eth0" up
    ip netns exec sw ip link set "swp${i}" up
done

# 配置 VLAN 10 内的两台 Access 主机 h1, h2
ip netns exec h1 ip addr add 192.168.10.1/24 dev h1-eth0
ip netns exec h1 ip route add default via 192.168.10.254

ip netns exec h2 ip addr add 192.168.10.2/24 dev h2-eth0
ip netns exec h2 ip route add default via 192.168.10.254

# 配置 VLAN 20 内的 Access 主机 h3
ip netns exec h3 ip addr add 192.168.20.1/24 dev h3-eth0
ip netns exec h3 ip route add default via 192.168.20.254

# 配置带 IEEE 802.1Q VLAN 20 标签子接口的 Trunk 主机 h4（用于实测 Trunk 打标与剥标！）
ip netns exec h4 ip link add link h4-eth0 name h4-eth0.20 type vlan id 20
ip netns exec h4 ip link set h4-eth0.20 up
ip netns exec h4 ip addr add 192.168.20.2/24 dev h4-eth0.20
ip netns exec h4 ip route add default via 192.168.20.254

echo "[3/3] 4 端口 L2/L3 拓扑创建成功！"
echo "提示: 可直接运行 'sudo ./scripts/demo_full_switch.sh' 一键完成交换机启动、SAI CLI 配置与跨 VLAN 路由实测！"
