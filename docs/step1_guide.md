# Step 1 学习与笔试特训手册：C 语言底层功底 & Linux Raw Socket 二层收发包

本阶段我们已经搭建起 `MiniSwitch-C` 的纯 C 工程骨架，并把交换机开发中最核心的 **4 个 C 语言底层基本功** 和 **4 个 Linux 系统编程机制** 写进了第一版可运行代码中。

---

## 一、 代码导读：必看文件与对应笔试考点

1. **[list.h](file:///home/five/桌面/project/include/common/list.h) —— Linux 内核侵入式双向链表**
   * **为什么要学**：脱离 C++ `std::list` 后，交换机芯片适配层、Linux 内核网络栈、FRRouting 路由软件全都在用这种“把链表节点 `list_head_t` 嵌进业务结构体”的设计。
   * **核心考点**：理解 `container_of(ptr, type, member)` 如何用 `offsetof` 字节偏移反推外层结构体指针，以及为什么删除节点遍历时**必须用 `list_for_each_entry_safe`**（防止 `free(pos)` 后发生 Use-After-Free）。
2. **[net_hdr.h](file:///home/five/桌面/project/include/common/net_hdr.h) & [net_utils.c](file:///home/five/桌面/project/src/common/net_utils.c) —— 报文内存布局、位运算与校验和**
   * **结构体对齐**：为什么要加 `__attribute__((packed))`？如果不加，编译器为了 CPU 访存对齐会在字段间插入空白 Padding，强转网卡收到的字节流就会全部错位！
   * **位域提取**：IEEE 802.1Q VLAN 的 `TCI` 字段占 16 bit（高 3 位 `PCP`、第 12 位 `DEI`、低 12 位 `VID`），重点掌握 `VLAN_TCI_GET_VID` 和 `VLAN_TCI_MAKE` 的移位与掩码写法。
   * **单播/组播/广播 MAC 判断**：目的 MAC 第 0 个字节的最低比特位（`mac[0] & 0x01`）为 `0` 是单播，为 `1` 是组播/广播（全 `0xFF` 为广播）。
   * **RFC 1071 校验和**：看懂 `net_checksum16()` 的 16 位反码折叠求和——**三层交换机转发 IP 包时每跳 `TTL - 1`，必须重新计算 IP 首部校验和**。
3. **[port.c](file:///home/five/桌面/project/src/dataplane/port.c) & [main.c](file:///home/five/桌面/project/src/dataplane/main.c) —— Linux 系统编程与原始套接字**
   * `socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL))`：直接从数据链路层收发带 14 字节以太网头的完整二层帧。
   * `ioctl(..., SIOCSIFFLAGS)` 开启 **`IFF_PROMISC`（混杂模式）**：普通主机网卡会丢弃目的 MAC 不是自己的单播帧；交换机端口必须开启混杂模式才能帮别人转发单播帧！
   * `memmove` vs `memcpy`：在 [port.c](file:///home/five/桌面/project/src/dataplane/port.c) 还原被内核剥离的 4 字节 VLAN Tag 时，源内存和目标内存重叠，**必须用 `memmove`**，用 `memcpy` 会导致未定义行为（C 笔试必考题）。
   * `volatile sig_atomic_t g_running` + `sigaction` + `epoll` + `O_NONBLOCK`：标准工业级 Linux 守护进程事件循环写法。

---

## 二、 动手实操验证（强烈建议现在打开终端跑一遍）

### 1. 运行单元测试（开启 ASAN 内存越界与泄漏检测）
```bash
make clean test ASAN=1
```

### 2. 搭建虚拟交换机拓扑并亲眼看报文穿过你的 C 程序
打开**终端 1**（搭建拓扑并启动我们的纯 C 交换机）：
```bash
sudo ./scripts/topo_setup.sh
sudo ip netns exec sw ./build/bin/sw_dataplane swp1 swp2 swp3
```
打开**终端 2**（从虚拟主机 `h1` 去 `ping` 虚拟主机 `h2`）：
```bash
sudo ip netns exec h1 ping -c 3 192.168.10.2
```
**观察现象**：
* 你会在终端 1 实时看到 `h1` 先发出广播 **ARP REQ**（`ff:ff:ff:ff:ff:ff`），`h2` 回复单播 **ARP REPLY**，紧接着双方收发 **IPv4 proto=1 (ICMP)** 报文！
* 如果你在终端 1 按 `Ctrl+C` 停掉 `sw_dataplane`，终端 2 的 `ping` 会立刻不通——因为内核转发已被我们关闭，100% 是你的纯 C 代码在承担交换机角色！
* 实验结束后清理虚拟网卡：`sudo ./scripts/topo_clean.sh`。

---

## 三、 笔试特训板块 1：网通专业英语翻译（Step 1 配套练习）

> **练习要求**：请先不看下方参考译文，尝试自己在脑海或草稿纸上将下面这段节选自 **IEEE 802.1D / 802.1Q 交换机转发规范** 的英文翻译成通顺、专业的中文。

**【英文原文】**
> A transparent bridge operates in promiscuous mode on all its ports. When an ingress frame arrives on a port, the bridge inspects the source MAC address and records the association between the source MAC address, the VLAN identifier (VID), and the ingress port in the Filtering Database (FDB). If the destination MAC address is a broadcast address, a multicast address, or an unknown unicast address not present in the FDB, the bridge floods the frame to all active ports belonging to the same VLAN except the port on which the frame was received. Entries in the FDB are removed automatically if no frames with the corresponding source MAC address are received within a configurable aging time.

<details>
<summary>点击展开【核心术语表 & 标准参考译文】</summary>

**高频网通专业词汇（必背）：**
* `transparent bridge`：透明网桥（即二层交换机）
* `promiscuous mode`：混杂模式
* `ingress / egress`：入向（入端口） / 出向（出端口）
* `Filtering Database (FDB)` / `Forwarding Database`：过滤数据库 / 转发表（即 MAC 地址表）
* `unknown unicast`：未知单播
* `flood`：泛洪（洪泛）
* `aging time`：老化时间

**标准参考译文：**
透明网桥（二层交换机）在其所有端口上均运行于混杂模式。当一帧入向报文到达某个端口时，网桥会检查其源 MAC 地址，并将该源 MAC 地址、VLAN 标识符（VID）与入端口之间的映射关系记录到过滤数据库（FDB，即 MAC 地址表）中。如果目的 MAC 地址是广播地址、组播地址，或是 FDB 中不存在的未知单播地址，网桥会将该帧泛洪至属于同一 VLAN 的、除接收该帧的入端口以外的所有活动端口。如果在可配置的老化时间内未收到带有相应源 MAC 地址的数据帧，FDB 中的对应表项将被自动移除。
</details>

---

## 四、 笔试特训板块 2：3 道网通厂 C 语言 & Linux 高频笔试题

**题目 1（结构体对齐计算 - 64 位 Linux GCC 默认对齐）：**
```c
struct pkt_meta {
    uint8_t  port;
    uint32_t vlan_tag;
    uint16_t len;
    uint8_t *payload;
};
```
请问在 64 位 Linux 系统下，`sizeof(struct pkt_meta)` 是多少？如果调整成员顺序以节省交换机内存池开销，最小可以压缩到多少字节？

**题目 2（指针与位运算）：**
请用纯 C 写一个宏 `SET_VID(tci, new_vid)`：保持 16 位无符号整数 `tci`（主机字节序）的高 4 位（`PCP` 和 `DEI`）不变，仅将其低 12 位的 VLAN ID 修改为 `new_vid`。

**题目 3（Linux 网络与交换基础）：**
在当前 Step 1 的代码里，我们的交换机做的是“无脑泛洪（Hub 模式）”：`h1` 和 `h2` 单播通信时，`h3` 也能收到她们的 ICMP 包。升级为真正的**二层交换机（Switch 模式）**后：
1. 为什么**不能**把广播帧的源/目 MAC `ff:ff:ff:ff:ff:ff` 学习进 MAC 地址表？如果学进去了会导致什么严重故障？
2. 当主机 `h1` 从交换机的 `swp1` 口拔掉网线，改插到 `swp3` 口并发送了一个数据包时，交换机的 FDB 表应该发生什么操作（专业术语叫什么）？

<details>
<summary>点击展开【笔试题答案与深度解析】</summary>

1. **答案：24 字节；重排后最小为 16 字节。**
   * 原顺序：`port`(1B) + `padding`(3B) + `vlan_tag`(4B) + `len`(2B) + `padding`(6B，因为 `uint8_t*` 在 64 位下占 8 字节，需按 8 字节对齐) + `payload`(8B) = **24 字节**。
   * 优化顺序（按成员大小降序或紧凑排列）：`uint8_t *payload`(8B) + `uint32_t vlan_tag`(4B) + `uint16_t len`(2B) + `uint8_t port`(1B) + `padding`(1B，结构体总大小需为最大成员 8B 的整数倍) = **16 字节**（内存直接节省 33%！）。
2. **答案：**
   ```c
   #define SET_VID(tci, new_vid) \
       do { (tci) = (uint16_t)(((tci) & ~0x0FFFU) | ((uint16_t)(new_vid) & 0x0FFFU)); } while (0)
   ```
   （先用 `~0x0FFFU` 即 `0xF000U` 清零低 12 位，再或上掩码保护后的 `new_vid`；注意宏参数加括号防优先级问题）。
3. **答案：**
   * (1) MAC 地址自学习**只能学习源 MAC，且源 MAC 必须是单播地址（`mac_is_unicast`）**。如果把全 F 广播地址或组播地址当作某个单播端口学进 FDB，后续全网所有发往该广播/组播地址的 ARP 请求都会被交换机当成单播只发往那一个端口，导致全网 ARP 解析瘫痪！
   * (2) 叫做 **MAC 地址漂移（MAC Flapping / Station Move）**：交换机查哈希表发现 `(VLAN, h1_MAC)` 已存在但绑定的旧端口是 `swp1`，此时立即原地将该表项的出端口更新覆盖为 `swp3`，并刷新老化时间戳（Aging Timer）。
</details>
