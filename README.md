# MiniSwitch-C：基于 Linux 多进程与 SAI 接口规范的纯 C 二三层软交换机

本项目是为备战**交换机软件开发工程师（纯 C + Linux 系统编程 + L2/L3 网络协议 + SONiC/SAI 架构）**量身定制的 **100% 纯 C 语言（C11）**实战与学习系统。

---

## 一、 工程全景与目录结构

```text
project/
├── Makefile                        # 支持动态库 (-fPIC -shared)、rpath 与 ASAN 内存检测的完整构建脚本
├── README.md                       # 工程架构总览与快速启动指南
├── docs/
│   ├── MASTER_STUDY_GUIDE.md       # 【核心】6 章系统学习路线 + 4 篇网通英语翻译 + 10 道笔试高频真题
│   └── step1_guide.md              # Step 1 底层 C 语言与 Raw Socket 专题讲义
├── include/
│   ├── common/
│   │   ├── list.h                  # Linux 内核风格侵入式双向链表 (container_of / safe 遍历)
│   │   ├── net_hdr.h               # packed 二三层协议头、802.1Q 位运算宏、校验和与 MAC 分类
│   │   └── ipc_proto.h             # POSIX 共享内存 SeqLock 无锁快照与 Unix Domain Socket 协议
│   ├── dataplane/
│   │   ├── port.h                  # AF_PACKET 原始套接字、ioctl 混杂模式与内核 VLAN 辅助数据还原
│   │   ├── vlan.h                  # 4096-bit 位图数组与 IEEE 802.1Q Access/Trunk 剥标打标引擎
│   │   ├── fdb.h                   # pthread_rwlock_t 读写锁哈希表 MAC 自学习、漂移与定时老化
│   │   └── l3.h                    # 三层 SVI 虚拟网关、ARP 协议栈/暂存队列、ICMP 与 IPv4 LPM 路由
│   └── sai/
│       └── sai.h                   # OCP SAI 规范纯 C 接口 (64-bit OID 位编码、union 属性、函数指针表)
├── src/
│   ├── common/                     # RFC 1071 校验和、报文摘要解析、shm_open/mmap 共享内存与 Unix Socket
│   ├── sai/                        # sai_vswitch.c -> 编译为 build/lib/libsai_vswitch.so 动态库
│   ├── dataplane/                  # sw_dataplane 数据转发面进程 (epoll 收包 + 多线程老化同步)
│   ├── ctrlplane/                  # sw_ctrlplane 控制面进程 (epoll + Netlink 网卡监听 + timerfd + SAI)
│   ├── cli/                        # sw_cli 北向命令行配置与状态查询工具
│   └── master/                     # sw_master 多进程主控守护进程 (fork/execv/waitpid 崩溃自动拉起)
├── tests/
│   ├── test_c_basics.c             # C 语言结构体对齐、位运算、侵入式链表与 IP 校验和单测
│   └── test_switch_core.c          # VLAN、FDB 读写锁老化、L3 跨网段路由重写、共享内存与 SAI 集成测试
└── scripts/
    ├── topo_setup.sh               # 使用 ip netns + veth 搭建 1 台 4 口交换机 + 4 台主机 (含 Trunk 子接口)
    ├── demo_full_switch.sh         # 一键全自动演示：进程拉起 -> SAI CLI 配置 -> 二三层跨网段 Ping -> 查表
    └── topo_clean.sh               # 一键清理所有虚拟网络命名空间与共享内存
```

---

## 二、 系统架构数据流（对标真实交换机与 SONiC 分层）

```text
  [ sw_cli 命令行工具 ]
           │  Unix Domain Socket (/tmp/miniswitch_ctrl.sock)
           ▼
  [ sw_ctrlplane 控制面进程 ]  ◄─── Linux Netlink (RTMGRP_LINK 监听内核网卡 UP/DOWN)
     │                 │       ◄─── Linux timerfd (CLOCK_MONOTONIC 周期性定时事件)
     │ 调用纯 C 函数表  │ SeqLock 零拷贝读共享内存 (/dev/shm/miniswitch_shm)
     ▼                 │
  [ libsai_vswitch.so (SAI C 硬件抽象层动态库) ]
     │  Unix Domain Socket RPC (/tmp/miniswitch_dp.sock)
     ▼
  [ sw_dataplane 二三层数据转发进程 ]  ◄─── [ sw_master 主控守护进程 fork/waitpid 监控拉起 ]
     ├── 主线程 epoll: AF_PACKET Raw Socket 收发包 -> VLAN 准入剥标 -> FDB 源 MAC 学习
     │                 -> SVI ARP 代答 / L3 IPv4 LPM 路由转发 (TTL-1, Checksum, MAC 重写)
     │                 -> FDB 单播查表 / 同 VLAN 泛洪 -> Egress 802.1Q 打标发送
     └── 老化线程 pthread: 每秒扫描 FDB/ARP 超时表项，并刷新 POSIX 共享内存状态快照
```

---

## 三、 快速编译、测试与实机演示

### 1. 编译全部组件并运行 ASAN 内存检测测试套件（无需 sudo）
```bash
make clean test ASAN=1
make all
```

### 2. 一键运行 4 端口 L2 VLAN + Trunk + L3 跨网段路由全流程实测
```bash
sudo ./scripts/demo_full_switch.sh
```
运行完演示后如需清理虚拟网络环境：
```bash
sudo ./scripts/topo_clean.sh
```

### 3. 开始系统学习
请直接打开 [docs/MASTER_STUDY_GUIDE.md](file:///home/five/桌面/project/docs/MASTER_STUDY_GUIDE.md)，按照第 1 章到第 6 章的阅读顺序结合源码与配套笔试题逐章攻克！
