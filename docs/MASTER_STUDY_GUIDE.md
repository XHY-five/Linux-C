# MiniSwitch-C 系统学习与交换机笔试通关总手册

本手册与当前目录下的完整纯 C 软交换机工程一一对应，专门覆盖你目标岗位的四大考察维度：
**① C 语言底层硬核功底 ｜ ② Linux 系统编程 ｜ ③ L2/L3 交换路由协议与 SAI 架构 ｜ ④ 网通专业英语翻译**。

---

## 第一部分：6 章源码精读路线（建议按此顺序学习）

### 第 1 章：C 语言底层内功（指针、内存对齐、位运算与内核链表）
* **精读源码**：
  1. [include/common/list.h](file:///home/five/桌面/project/include/common/list.h)：吃透 `container_of(ptr, type, member)` 宏如何用 `(char *)ptr - offsetof(type, member)` 反推外层结构体地址；对比 `list_for_each_entry` 与 `list_for_each_entry_safe`。
  2. [include/common/net_hdr.h](file:///home/five/桌面/project/include/common/net_hdr.h)：看懂 `__attribute__((packed))` 与 `_Static_assert`、网络大端序与主机小端序转换（`ntohs`/`htons`）、16-bit VLAN TCI 位域提取宏 `VLAN_TCI_GET_VID`。
  3. [src/common/net_utils.c](file:///home/five/桌面/project/src/common/net_utils.c)：手写背诵 `net_checksum16()`（RFC 1071 16 位反码折叠求和）。
  4. [include/dataplane/vlan.h](file:///home/five/桌面/project/include/dataplane/vlan.h)：学习 `uint64_t bmp[64]` 位图宏（`vid >> 6` 定位字、`vid & 63` 定位比特）。
* **关联单测**：[tests/test_c_basics.c](file:///home/five/桌面/project/tests/test_c_basics.c)（可在 VS Code 按 `F5` 单步跟踪指针变化）。

### 第 2 章：Linux 链路层收发包与 IEEE 802.1Q 二层交换（VLAN + FDB + 读写锁多线程）
* **精读源码**：
  1. [src/dataplane/port.c](file:///home/five/桌面/project/src/dataplane/port.c)：掌握 `socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL))`、`ioctl` 开启 `IFF_PROMISC` 混杂模式、`fcntl` 设置 `O_NONBLOCK`、过滤 `PACKET_OUTGOING` 防环，以及用 `memmove` 还原 `PACKET_AUXDATA` 中的 802.1Q 标签。
  2. [src/dataplane/vlan.c](file:///home/five/桌面/project/src/dataplane/vlan.c)：彻底分清 **Access 口与 Trunk 口在收包（Ingress）和发包（Egress）时的 4 种标签处理规则**。
  3. [src/dataplane/fdb.c](file:///home/five/桌面/project/src/dataplane/fdb.c)：掌握 FNV-1a 哈希桶 + 侵入式冲突链表、为什么用 `clock_gettime(CLOCK_MONOTONIC)` 而不是 `time(NULL)`、为什么用 **`pthread_rwlock_t` 读写锁**（转发查表加读锁 `rdlock`，源 MAC 学习与老化线程扫描加写锁 `wrlock`）。

### 第 3 章：三层交换核心（SVI 虚拟网关、ARP 协议栈与 IPv4 LPM 路由转发）
* **精读源码**：
  1. [include/dataplane/l3.h](file:///home/five/桌面/project/include/dataplane/l3.h) & [src/dataplane/l3.c](file:///home/five/桌面/project/src/dataplane/l3.c)：
     * 注意 `sw_prefix_len_to_mask()` 中 `prefix_len == 0` 时的 **C 语言 32 位移位未定义行为防护**；
     * 看懂 `route_lookup_unlocked()` 的**最长前缀匹配（LPM）**；
     * 重点精读 `sw_l3_handle_arp()` 与 `sw_l3_handle_ipv4()`：**当二层帧的目的 MAC 等于本 VLAN 的 SVI 虚拟网关 MAC 时，才会进入三层路由引擎**；若下一跳 ARP 未命中，先把包存入 `pending[]` 并发出广播 ARP Request，收到 ARP Reply 后在锁外把暂存包发出！
* **关联单测**：[tests/test_switch_core.c](file:///home/five/桌面/project/tests/test_switch_core.c)。

### 第 4 章：OCP SAI 纯 C 接口规范与 Linux 跨进程通信（共享内存 + Unix Socket + `.so` 动态库）
* **精读源码**：
  1. [include/sai/sai.h](file:///home/five/桌面/project/include/sai/sai.h) & [src/sai/sai_vswitch.c](file:///home/five/桌面/project/src/sai/sai_vswitch.c)：理解真实交换机 SDK 适配层为什么用 **`sai_object_id_t`（高 8 位类型 + 低 56 位 ID）+ `sai_attribute_t`（`id` + `union value`）+ `sai_api_query` 函数指针表**。
  2. [include/common/ipc_proto.h](file:///home/five/桌面/project/include/common/ipc_proto.h) & [src/common/ipc_shm.c](file:///home/five/桌面/project/src/common/ipc_shm.c)：学习 `shm_open` + `ftruncate` + `mmap(MAP_SHARED)`，以及利用 `__atomic_load_n` / `__atomic_fetch_add` 实现的 **SeqLock（顺序锁）无锁共享内存快照**；掌握 `AF_UNIX` 本地套接字 RPC。
  3. [Makefile](file:///home/five/桌面/project/Makefile)：看懂 `-fPIC -shared` 编译动态库 `libsai_vswitch.so` 以及 `-Wl,-rpath,'$ORIGIN/../lib'` 链接运行原理。

### 第 5 章：Linux 原生事件驱动控制面（`epoll` + `Netlink` + `timerfd`）
* **精读源码**：
  1. [src/ctrlplane/ctrl_main.c](file:///home/five/桌面/project/src/ctrlplane/ctrl_main.c)：学习如何用**单线程 `epoll`** 同时管理三种异构 fd：
     * CLI Unix Socket 连接事件；
     * **`AF_NETLINK` (`NETLINK_ROUTE` / `RTMGRP_LINK`)** 实时解析内核 `nlmsghdr` / `ifinfomsg` / `rtattr` 感知网卡插拔与 UP/DOWN（这正是 SONiC `portsyncd` 的核心实现原理！）；
     * **`timerfd_create`** 将定时事件转化为普通文件描述符纳入 `epoll` 统一调度（避免在信号处理函数里做复杂逻辑）。

### 第 6 章：Linux 多进程守护与信号安全（`fork` / `execv` / `waitpid` / `sigaction`）
* **精读源码**：
  1. [src/master/master_main.c](file:///home/five/桌面/project/src/master/master_main.c)：掌握 `fork()` 后子进程恢复默认信号并调用 `execv()`（失败时用 `_exit(127)` 而非 `exit()`）、父进程用 `waitpid(-1, &status, WNOHANG)` 非阻塞回收防僵尸进程、通过 `WIFSIGNALED(status)` 检测子进程崩溃并自动重启自愈。

---

## 第二部分：网通专业英语翻译特训（4 大高频主题真题）

> 网通交换机大厂（如明泰/明瑞、智邦、锐捷、新华三）笔试英语翻译几乎全出自 **IEEE 802.1Q、RFC 826 (ARP)、RFC 791/1812 (IP 路由) 和 OCP SAI 规范文档**。请自己先翻译一遍再核对折叠区的标准译文。

### 翻译练习 1：IEEE 802.1Q VLAN Access 与 Trunk 端口规范
> An access port belongs to and carries the traffic of only one VLAN. Frames are received and sent in native formats with no VLAN tagging whatsoever. Anything arriving on an access port is simply assumed to belong to the VLAN assigned to the port. A trunk port, by contrast, is a point-to-point link between two switches that carries the traffic of multiple VLANs, encapsulating frames with an IEEE 802.1Q 4-byte tag header unless the frame belongs to the native VLAN configured on that trunk.

<details>
<summary>点击查看【术语表与参考译文 1】</summary>

* `carry the traffic of`：承载……的流量
* `VLAN tagging`：VLAN 标签封装（打标）
* `point-to-point link`：点对点链路
* `native VLAN`：本征 VLAN（默认不打标 VLAN）

**参考译文**：Access（接入）端口仅归属于一个 VLAN 并仅承载该 VLAN 的流量；数据帧均以不携带任何 VLAN 标签的原生格式进行收发，凡是到达 Access 端口的报文均直接被认定属于该端口所分配的 VLAN。相比之下，Trunk（干道）端口是两台交换机之间的点对点链路，用于承载多个 VLAN 的流量；除非数据帧属于该 Trunk 端口上配置的本征 VLAN（Native VLAN），否则都会使用 4 字节的 IEEE 802.1Q 标签头对数据帧进行封装。
</details>

### 翻译练习 2：RFC 826 ARP 地址解析协议机制
> The Address Resolution Protocol (ARP) dynamically maps a 32-bit Internet Protocol (IPv4) address to a 48-bit Ethernet hardware address on a local broadcast domain. When a host or Layer-3 switch needs to transmit an IP packet to a next-hop IP address whose hardware address is unknown, it broadcasts an ARP Request packet on the corresponding VLAN. Only the node configured with the target IP address responds with a unicast ARP Reply containing its MAC address, allowing the sender to update its ARP cache and forward the queued packet.

<details>
<summary>点击查看【术语表与参考译文 2】</summary>

* `broadcast domain`：广播域
* `next-hop`：下一跳
* `unicast`：单播
* `ARP cache`：ARP 缓存表

**参考译文**：地址解析协议（ARP）用于在本地广播域内将 32 位 IPv4 地址动态映射为 48 位以太网硬件（MAC）地址。当主机或三层交换机需要向某个硬件地址未知的下一跳 IP 地址发送 IP 数据包时，它会在相应的 VLAN 内广播发送一个 ARP 请求报文。只有配置了该目标 IP 地址的节点才会以包含自身 MAC 地址的单播 ARP 应答报文进行回复，从而使发送方能够更新其 ARP 缓存表并转发暂存队列中的数据包。
</details>

### 翻译练习 3：RFC 1812 三层路由器/交换机 IPv4 转发要求
> Upon receiving an IPv4 datagram destined for a non-local address, the router verifies the IP header checksum and discards the datagram silently if verification fails. Next, the forwarding engine performs a Longest Prefix Match (LPM) lookup in the Forwarding Information Base (FIB). Before transmitting the packet out of the egress interface, the router MUST decrement the Time-To-Live (TTL) field by at least one; if the resulting TTL is zero, the packet MUST NOT be forwarded and an ICMP Time Exceeded message should be sent back to the source.

<details>
<summary>点击查看【术语表与参考译文 3】</summary>

* `datagram`：数据报
* `discard silently`：静默丢弃
* `Longest Prefix Match (LPM)`：最长前缀匹配
* `Forwarding Information Base (FIB)`：转发表（转发信息库，对应控制面的路由表 RIB）
* `ICMP Time Exceeded`：ICMP 超时差错报文

**参考译文**：当收到目的地址非本机地址的 IPv4 数据报时，路由器首先校验 IP 首部校验和，若校验失败则将该数据报静默丢弃。随后，转发引擎在转发信息库（FIB）中执行最长前缀匹配（LPM）查表。在将数据包从出接口发送出去之前，路由器必须将生存时间（TTL）字段至少减 1；如果递减后的 TTL 变为 0，则严禁转发该数据包，并应向源端回送一条 ICMP 超时报文。
</details>

### 翻译练习 4：OCP SAI (Switch Abstraction Interface) 设计规范
> The Switch Abstraction Interface (SAI) defines a vendor-independent C language API to control switching ASICs in a uniform manner. Each logical or physical resource inside the ASIC—such as a port, VLAN, router interface, or next-hop—is represented by a 64-bit Object Identifier (OID). Control plane applications configure hardware features by passing an array of key-value attributes to modular function pointer tables queried at runtime, decoupling the Network Operating System (NOS) like SONiC from proprietary silicon SDKs.

<details>
<summary>点击查看【术语表与参考译文 4】</summary>

* `vendor-independent`：厂商无关的
* `switching ASIC`：交换芯片（专用集成电路）
* `Object Identifier (OID)`：对象标识符
* `Network Operating System (NOS)`：网络操作系统
* `proprietary silicon SDK`：厂商私有的芯片 SDK

**参考译文**：交换抽象接口（SAI）定义了一套厂商无关的 C 语言应用程序接口，用于以统一的方式控制各类交换芯片（ASIC）。交换芯片内部的每一项逻辑或物理资源（例如端口、VLAN、路由器三层接口或下一跳）均由一个 64 位对象标识符（OID）来表示。控制面应用程序通过向运行时查询得到的模块化函数指针表传入键值对属性数组来配置硬件特性，从而将 SONiC 等网络操作系统（NOS）与芯片厂商私有的 SDK 解耦开来。
</details>

---

## 第三部分：10 道纯 C + Linux 系统编程 + 交换协议高频笔试真题

1. **【C 语言】`memcpy` 和 `memmove` 有什么本质区别？在交换机给以太网帧插入 4 字节 802.1Q VLAN Tag 时如果原地后移载荷，该用哪一个？**
   * **答**：`memcpy` 假设源内存区间和目的内存区间**绝不重叠**，如果重叠会导致数据被覆盖破坏；`memmove` 会判断源和目的地址高低，当目标地址在源地址之后且有重叠时**从后往前拷贝**，保证重叠内存搬移绝对安全。原地后移报文插入 VLAN Tag（见 [port.c](file:///home/five/桌面/project/src/dataplane/port.c#L139)）源和目的区间高度重叠，**必须使用 `memmove`**。

2. **【C 语言】为什么在 [src/dataplane/l3.c](file:///home/five/桌面/project/src/dataplane/l3.c#L16) 计算子网掩码 `0xFFFFFFFFU << (32 - prefix_len)` 时，必须先单独判断 `prefix_len == 0`？**
   * **答**：在 C99/C11 标准中，若移位位数**大于或等于左操作数的位宽**（`uint32_t` 位宽为 32，当 `prefix_len == 0` 时左移 32 位），属于 **Undefined Behavior（未定义行为）**！在 x86 CPU 上 `SHL` 指令会将移位计数对 32 取模（`32 % 32 == 0`），导致 `0xFFFFFFFFU << 32` 结果居然还是 `0xFFFFFFFFU`（`/32` 主机掩码而不是 `/0` 全 0 掩码），引发严重的默认路由匹配 Bug！

3. **【C 语言】解释 `volatile`、`static`、`const int *p` 与 `int * const p` 的作用。**
   * **答**：
     * `volatile`：防止编译器将变量优化缓存到寄存器，强制每次读写都直接访问内存（常用于硬件状态寄存器、信号处理标志 `g_running`、多线程共享标志）。注意：`volatile` **不能替代原子操作或互斥锁**！
     * `static`：① 修饰局部变量：生命周期延长至整个程序运行期（存储在 `.data`/`.bss` 段），但作用域仍在函数内；② 修饰全局变量或函数：将符号链接属性限制为**当前 `.c` 编译单元内部可见（Internal Linkage）**，防止多文件命名冲突（看本项目各个 `.c` 里的内部辅助函数全加了 `static`）。
     * “左定值，右定向”：`const int *p`（`const` 在 `*` 左边）表示**指针指向的整数内容不可改**，但指针 `p` 可以改指别处；`int * const p`（`const` 在 `*` 右边）表示**指针 `p` 自身指向的地址不可改**，但可以通过 `*p` 修改所指整数的值。

4. **【Linux 系统编程】`fork()` 之后子进程调用 `execv()` 失败时，为什么在 [master_main.c](file:///home/five/桌面/project/src/master/master_main.c#L39) 中调用的是 `_exit(127)` 而不是 `exit(127)`？如何防止僵尸进程？**
   * **答**：`fork()` 会把父进程用户态标准 I/O（`stdio` `FILE*`）缓冲区也复制一份给子进程。如果子进程调用 C 库函数 `exit()`，会刷新（flush）子进程复制来的 `stdio` 缓冲区，导致父进程尚未输出的日志被**重复打印两次**，甚至关闭相关流；而系统调用 `_exit()` 直接进入内核终止进程，不刷新用户态 `stdio` 缓冲。防止僵尸进程的方法是：父进程捕获 `SIGCHLD` 或在主循环中调用 `waitpid(-1, &status, WNOHANG)` 循环回收所有已终止子进程的 PCB 内核资源。

5. **【Linux 系统编程】`epoll` 的水平触发（LT）和边缘触发（ET）有什么区别？为什么 `ET` 模式必须搭配非阻塞 Socket（`O_NONBLOCK`）？**
   * **答**：
     * `LT`（Level Triggered，默认）：只要内核接收缓冲区里还有未读完的数据，`epoll_wait` 每次都会返回该 fd 可读。
     * `ET`（Edge Triggered，`EPOLLET`）：仅在 fd 状态**从不可读变为可读（或有新数据到达）的那一瞬间**通知一次！
     * 为什么必须配 `O_NONBLOCK`：在 ET 模式下，通知一次后必须用 `while` 循环调用 `read/recv` 直到把缓冲区彻底读空（返回 `-1` 且 `errno == EAGAIN`）。如果 fd 是阻塞模式，最后一次读空后的 `read` 会直接把整个事件循环线程永久卡死在阻塞等待上！

6. **【Linux 系统编程】交换机多进程架构中，Unix Domain Socket 和 POSIX 共享内存（`mmap`）各自适合什么场景？本项目中是如何配合的？**
   * **答**：
     * **Unix Domain Socket (`AF_UNIX`)**：内核自带消息边界/流控与阻塞唤醒，天然适合集成进 `epoll` 做**控制信令、配置下发与事件通知**（如 `libsai` 向 `sw_dataplane` 下发创建 VLAN/路由指令）。
     * **共享内存 (`shm_open` + `mmap`)**：最快（零内核拷贝），但自身不带同步通知机制，需配合互斥锁、信号量或原子顺序锁（SeqLock）。最适合**大批量表项高频读取或高吞吐报文缓冲**（如本项目 CLI 执行 `show mac/arp/route` 时直接通过 SeqLock 零拷贝读取转发面共享内存快照）。

7. **【多线程并发】为什么条件变量 `pthread_cond_wait(&cond, &mutex)` 等待条件时必须用 `while (!ready)` 循环判断，而不能用 `if (!ready)`？**
   * **答**：因为 POSIX 线程存在**虚假唤醒（Spurious Wakeup）**（即使没人发 signal，系统信号中断或多核调度也可能让 `cond_wait` 提前返回），且在多消费者竞争场景下，被唤醒的线程重新抢到 `mutex` 时，条件可能已经被另一个先抢到锁的消费者消费掉了。用 `while` 能在唤醒后再次验证条件真伪。

8. **【L2 网络协议】简述 IEEE 802.1Q 中，一台二层交换机的某个 Trunk 口（PVID=10，允许通过 VLAN 10, 20）收到和发出数据帧时的处理逻辑。**
   * **答**（对照 [src/dataplane/vlan.c](file:///home/five/桌面/project/src/dataplane/vlan.c)）：
     * **收包（Ingress）**：① 收到不带 Tag 的帧 -> 打上该端口 PVID（归入 VLAN 10）；② 收到带 Tag 的帧 -> 检查 VID 是否在允许列表 `{10, 20}` 中，若在则放行，若不在（如 VID=30）则直接丢弃。
     * **发包（Egress）**：① 要发出的帧属于 VLAN 10（等于该 Trunk 口的 Native PVID=10） -> **剥离标签，发送 Untagged 帧**；② 要发出的帧属于 VLAN 20（在允许列表中且不等于 PVID） -> **携带 4 字节 802.1Q Tag（VID=20）发送**。

9. **【L3 网络协议 —— 必考问答题】主机 A（`192.168.10.1/24`，网关 `.254`，VLAN 10）首次 `ping` 主机 C（`192.168.20.1/24`，网关 `.254`，VLAN 20），中间经过一台三层交换机，请完整描述报文交互与帧头字段变化！**
   * **答**（对照 [src/dataplane/l3.c](file:///home/five/桌面/project/src/dataplane/l3.c)）：
     1. 主机 A 用自身子网掩码与目的 IP `192.168.20.1` 相与，发现**不在同一网段**，决定把包发给默认网关 `192.168.10.254`。
     2. 主机 A 查本地 ARP 缓存没有网关 MAC，先在 VLAN 10 内广播发送 **ARP Request** 请求 `192.168.10.254` 的 MAC；交换机 `Vlanif10` 单播回复 **ARP Reply**（告知 `Vlanif10_MAC`）。
     3. 主机 A 发出 ICMP Echo Request：**源 MAC = `A_MAC`，目的 MAC = `Vlanif10_MAC`；源 IP = `192.168.10.1`，目的 IP = `192.168.20.1`，TTL = 64**。
     4. 三层交换机收到后发现目的 MAC 等于自己的 `Vlanif10_MAC`，送入三层引擎：校验 IP 首部校验和 -> LPM 查路由表命中直连出接口 `Vlanif20` -> 查 ARP 表发现尚无 `192.168.20.1` 的 MAC -> 暂存该 IP 包，并在 **VLAN 20 内广播发送 ARP Request**（源 MAC=`Vlanif20_MAC`，源 IP=`192.168.20.254`，请求 `192.168.20.1`）。
     5. 主机 C 单播回复 **ARP Reply**（告知 `C_MAC`），交换机学入 ARP 表并唤醒暂存包：
        * **二层头重写**：**源 MAC 改为 `Vlanif20_MAC`，目的 MAC 改为 `C_MAC`**；
        * **三层头变化**：**源 IP (`192.168.10.1`) 和目的 IP (`192.168.20.1`) 绝对不变！TTL 减 1 变为 `63`，重新计算 IP 首部校验和**（四层/ICMP 载荷与校验和不变）；
     6. 交换机查 VLAN 20 的 FDB 表从对应端口将该帧发出给主机 C（回程 Echo Reply 同理）。

10. **【调试与排障】Linux 下纯 C 交换机进程在运行中偶发崩溃（Segmentation Fault）或 CPU 飙到 100%，你有哪些定位手段？**
    * **答**：
      * **段错误（Segfault）定位**：① 开发期编译开启 **AddressSanitizer**（本项目 `make test ASAN=1`），直接精确定位越界/野指针/UAF 行号；② 部署期用 `ulimit -c unlimited` 开启 `coredump`，出问题后执行 `gdb ./sw_dataplane core` -> 输入 `bt`（backtrace）和 `info locals` 查看崩溃调用栈与空指针变量。
      * **CPU 100% / 死锁排查**：① `top -Hp <pid>` 找到占用最高的具体线程 TID；② `gdb -p <pid>` 附着上去执行 `thread apply all bt`，看哪个线程卡在死循环或哪两个线程在 `pthread_rwlock`/`mutex` 上交叉等待死锁；③ 或用 `strace -p <pid>` 查看是否因为 `epoll` 监听了 `timerfd`/管道却忘了 `read` 导致水平触发疯狂空转！

---

## 第四部分：可直接写进简历的项目模板（彻底吃透本项目后使用）

> **项目名称：MiniSwitch-C —— 基于 Linux 多进程与 SAI 接口规范的 L2/L3 软交换系统（纯 C11）**
> * **架构与系统底座**：参照 SONiC 控制面与转发面解耦思想，采用纯 C11 实现主控守护进程（`fork`/`execv`/`waitpid` 崩溃自愈）、控制面进程（原生 `epoll` 统一调度 `NETLINK_ROUTE` 网卡状态监听、`timerfd` 与 Unix Domain Socket）及多线程数据转发进程。
> * **SAI 抽象层与高性能 IPC**：遵循 OCP SAI 规范设计 64 位 OID 编码、`union` 多态属性与纯 C 函数指针接口表并封装为 `libsai_vswitch.so` 动态库；基于 POSIX 共享内存（`mmap`）结合原子顺序锁（SeqLock）实现 CLI 状态表项零拷贝快照查询。
> * **L2/L3 协议转发引擎**：基于 `AF_PACKET` Raw Socket 与混杂模式实现用户态转发流水线；利用内核侵入式链表、FNV 哈希表与 `pthread_rwlock_t` 读写锁实现 FDB MAC 地址自学习、漂移更新与并发定时老化，完整支持 IEEE 802.1Q Access/Trunk 标签处理、SVI 虚拟网关 ARP 代答/未决包缓存队列以及 IPv4 最长前缀匹配（LPM）跨 VLAN 路由转发；全工程通过 AddressSanitizer 内存安全检测与 `ip netns` 多主机端到端拓扑验证。
