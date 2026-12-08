#ifndef MINISWITCH_DATAPLANE_FDB_H
#define MINISWITCH_DATAPLANE_FDB_H

#include "common/list.h"
#include "common/net_hdr.h"
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <pthread.h>

#define FDB_HASH_BUCKETS        256
#define FDB_MAX_ENTRIES         4096
#define FDB_DEFAULT_AGING_SEC   300     /* 标准交换机默认 MAC 老化时间 300 秒 */

typedef struct sw_fdb_entry {
    uint8_t     mac[MAC_ADDR_LEN];
    uint16_t    vlan_id;
    uint32_t    port_id;
    bool        is_static;              /* 静态 MAC 表项永不老化 */
    time_t      last_seen;              /* 最近一次收到该源 MAC 的单调时钟秒数 */
    list_head_t hash_node;              /* 挂载在对应哈希桶冲突链上的节点 */
} sw_fdb_entry_t;

/*
 * [Linux 多线程同步核心考点] 读写锁 pthread_rwlock_t 在交换机转发表中的应用：
 * 交换机收发包查表频率极高（读多），而新增 MAC 学习与定时老化频率较低（写少）。
 * 使用读写锁允许多个转发线程并发持有读锁查表，仅在插入/删除/老化时独占写锁！
 */
typedef struct sw_fdb_table {
    list_head_t      buckets[FDB_HASH_BUCKETS];
    size_t           count;
    uint32_t         aging_time_sec;
    pthread_rwlock_t rwlock;
} sw_fdb_table_t;

int  sw_fdb_init(sw_fdb_table_t *fdb, uint32_t aging_time_sec);
void sw_fdb_destroy(sw_fdb_table_t *fdb);

/*
 * 源 MAC 地址自学习 (Source MAC Learning)：
 * - 自动忽略广播/组播源 MAC（笔试必考点：绝不学习非单播源 MAC！）；
 * - 若 (vlan_id, mac) 已存在：若端口改变则执行 MAC 漂移更新 (Station Move)，并刷新 last_seen；
 * - 若不存在且未满：分配新节点头插到对应哈希桶。
 */
int  sw_fdb_learn(sw_fdb_table_t *fdb, uint16_t vlan_id,
                  const uint8_t mac[MAC_ADDR_LEN], uint32_t port_id, bool is_static);

/*
 * 目的 MAC 查表转发：
 * - 找到时将出端口写入 *out_port_id 并返回 true；
 * - 未找到（未知单播）返回 false，调用方应执行同 VLAN 泛洪。
 */
bool sw_fdb_lookup(sw_fdb_table_t *fdb, uint16_t vlan_id,
                   const uint8_t mac[MAC_ADDR_LEN], uint32_t *out_port_id);

/* 扫描所有哈希桶，清理超过 aging_time_sec 未活跃的动态表项，返回本次老化的条目数 */
size_t sw_fdb_age_sweep(sw_fdb_table_t *fdb);

/* 清空所有动态 MAC 表项（供 CLI / SAI flush 调用） */
size_t sw_fdb_flush_dynamic(sw_fdb_table_t *fdb);

#endif /* MINISWITCH_DATAPLANE_FDB_H */
