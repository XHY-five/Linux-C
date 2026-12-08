#!/usr/bin/env bash
# 一键全流程演示脚本:
# 启动 sw_master (拉起 sw_dataplane + sw_ctrlplane) -> 用 sw_cli 下发 VLAN/Trunk/SVI 配置 -> 实测二三层互通 -> 查看转发表

set -e

if [ "$(id -u)" -ne 0 ]; then
    echo "请使用 sudo 运行此脚本: sudo $0"
    exit 1
fi

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
CLI="$ROOT_DIR/build/bin/sw_cli"
MASTER="$ROOT_DIR/build/bin/sw_master"

if [ ! -x "$MASTER" ] || [ ! -x "$CLI" ]; then
    echo "未找到编译产物，正在执行 make all..."
    make -C "$ROOT_DIR" all
fi

"$ROOT_DIR/scripts/topo_setup.sh"

echo ""
echo "=== 1. 在 sw 命名空间后台启动 sw_master 主控守护进程 ==="
ip netns exec sw "$MASTER" -q swp1 swp2 swp3 swp4 &
MASTER_PID=$!
trap 'kill -TERM $MASTER_PID 2>/dev/null || true; wait $MASTER_PID 2>/dev/null || true' EXIT
sleep 0.6

echo ""
echo "=== 2. 通过 sw_cli -> sw_ctrlplane -> libsai_vswitch.so 下发二三层配置 ==="
"$CLI" vlan add 10
"$CLI" vlan add 20
"$CLI" port set swp1 access 10
"$CLI" port set swp2 access 10
"$CLI" port set swp3 access 20
"$CLI" port set swp4 trunk 1 1,10,20
"$CLI" intf add 10 192.168.10.254/24
"$CLI" intf add 20 192.168.20.254/24

echo ""
echo "=== 3. 验证同 VLAN 二层交换互通: h1 (192.168.10.1) -> h2 (192.168.10.2) ==="
ip netns exec h1 ping -c 2 -W 1 192.168.10.2

echo ""
echo "=== 4. 验证三层 SVI 网关 ICMP 响应: h1 -> Vlanif10 (192.168.10.254) ==="
ip netns exec h1 ping -c 2 -W 1 192.168.10.254

echo ""
echo "=== 5. 验证跨 VLAN 三层路由转发 (Access -> Access): h1 (VLAN 10) -> h3 (VLAN 20: 192.168.20.1) ==="
ip netns exec h1 ping -c 2 -W 1 192.168.20.1

echo ""
echo "=== 6. 验证跨 VLAN 三层路由 + 802.1Q Trunk 打标剥标: h1 (VLAN 10) -> h4 (Trunk VLAN 20: 192.168.20.2) ==="
ip netns exec h1 ping -c 2 -W 1 192.168.20.2

echo ""
echo "=== 7. 通过 POSIX 共享内存零拷贝查看交换机实时状态表 ==="
echo "--- [show port] ---"
"$CLI" show port
echo "--- [show vlan] ---"
"$CLI" show vlan
echo "--- [show mac] ---"
"$CLI" show mac
echo "--- [show intf] ---"
"$CLI" show intf
echo "--- [show arp] ---"
"$CLI" show arp
echo "--- [show route] ---"
"$CLI" show route

echo ""
echo "=== 全流程二三层软交换实测圆满成功！ ==="
