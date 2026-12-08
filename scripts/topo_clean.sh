#!/usr/bin/env bash
# 清理 MiniSwitch-C 虚拟网络拓扑及残留 IPC 文件

set -e

if [ "$(id -u)" -ne 0 ]; then
    echo "请使用 sudo 运行此脚本: sudo $0"
    exit 1
fi

for ns in h1 h2 h3 h4 sw; do
    ip netns del "$ns" 2>/dev/null || true
done

rm -f /tmp/miniswitch_dp.sock /tmp/miniswitch_ctrl.sock /dev/shm/miniswitch_shm
echo "已清理所有虚拟网络命名空间 (sw, h1..h4) 与共享内存文件。"
