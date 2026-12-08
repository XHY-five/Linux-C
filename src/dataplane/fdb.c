#include "dataplane/fdb.h"
#include <stdlib.h>
#include <string.h>

/* 获取单调递增时钟秒数（不受系统管理员手动修改墙上时间影响 —— Linux 定时器最佳实践！） */
static time_t monotonic_now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/* FNV-1a 哈希函数：计算 (VLAN ID + 6字节 MAC) 的桶索引 */
static uint32_t fdb_hash(uint16_t vlan_id, const uint8_t mac[MAC_ADDR_LEN])
{
    uint32_t h = 2166136261U;
    h ^= (uint8_t)(vlan_id & 0xFFU);
    h *= 16777619U;
    h ^= (uint8_t)(vlan_id >> 8);
    h *= 16777619U;
    for (int i = 0; i < MAC_ADDR_LEN; i++) {
        h ^= mac[i];
        h *= 16777619U;
    }
    return h & (FDB_HASH_BUCKETS - 1U);
}

int sw_fdb_init(sw_fdb_table_t *fdb, uint32_t aging_time_sec)
{
    memset(fdb, 0, sizeof(*fdb));
    for (int i = 0; i < FDB_HASH_BUCKETS; i++) {
        init_list_head(&fdb->buckets[i]);
    }
    fdb->aging_time_sec = (aging_time_sec > 0) ? aging_time_sec : FDB_DEFAULT_AGING_SEC;
    return pthread_rwlock_init(&fdb->rwlock, NULL);
}

void sw_fdb_destroy(sw_fdb_table_t *fdb)
{
    pthread_rwlock_wrlock(&fdb->rwlock);
    for (int i = 0; i < FDB_HASH_BUCKETS; i++) {
        sw_fdb_entry_t *pos = NULL, *n = NULL;
        list_for_each_entry_safe(pos, n, &fdb->buckets[i], hash_node) {
            list_del(&pos->hash_node);
            free(pos);
        }
    }
    fdb->count = 0;
    pthread_rwlock_unlock(&fdb->rwlock);
    pthread_rwlock_destroy(&fdb->rwlock);
}

int sw_fdb_learn(sw_fdb_table_t *fdb, uint16_t vlan_id,
                 const uint8_t mac[MAC_ADDR_LEN], uint32_t port_id, bool is_static)
{
    /* 严禁将组播或广播地址作为源 MAC 学入转发表 */
    if (!mac_is_unicast(mac)) {
        return -1;
    }

    uint32_t idx = fdb_hash(vlan_id, mac);
    time_t now   = monotonic_now_sec();

    /* 先用读锁快速检查是否已存在且端口未变，仅需轻量刷新时间戳时再升级或直接写锁：
     * 为避免读锁升级写锁死锁，学习路径统一使用写锁保证原子性 */
    pthread_rwlock_wrlock(&fdb->rwlock);

    sw_fdb_entry_t *pos = NULL;
    list_for_each_entry(pos, &fdb->buckets[idx], hash_node) {
        if (pos->vlan_id == vlan_id && memcmp(pos->mac, mac, MAC_ADDR_LEN) == 0) {
            if (!pos->is_static || is_static) {
                pos->port_id   = port_id; /* 支持主机换端口的 MAC 漂移更新 */
                pos->is_static = is_static;
            }
            pos->last_seen = now;
            pthread_rwlock_unlock(&fdb->rwlock);
            return 0;
        }
    }

    if (fdb->count >= FDB_MAX_ENTRIES) {
        pthread_rwlock_unlock(&fdb->rwlock);
        return -1;
    }

    sw_fdb_entry_t *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        pthread_rwlock_unlock(&fdb->rwlock);
        return -1;
    }
    memcpy(entry->mac, mac, MAC_ADDR_LEN);
    entry->vlan_id   = vlan_id;
    entry->port_id   = port_id;
    entry->is_static = is_static;
    entry->last_seen = now;

    list_add(&entry->hash_node, &fdb->buckets[idx]);
    fdb->count++;

    pthread_rwlock_unlock(&fdb->rwlock);
    return 0;
}

bool sw_fdb_lookup(sw_fdb_table_t *fdb, uint16_t vlan_id,
                   const uint8_t mac[MAC_ADDR_LEN], uint32_t *out_port_id)
{
    if (!mac_is_unicast(mac)) {
        return false;
    }

    uint32_t idx = fdb_hash(vlan_id, mac);
    bool found   = false;

    pthread_rwlock_rdlock(&fdb->rwlock);
    sw_fdb_entry_t *pos = NULL;
    list_for_each_entry(pos, &fdb->buckets[idx], hash_node) {
        if (pos->vlan_id == vlan_id && memcmp(pos->mac, mac, MAC_ADDR_LEN) == 0) {
            *out_port_id = pos->port_id;
            found = true;
            break;
        }
    }
    pthread_rwlock_unlock(&fdb->rwlock);
    return found;
}

size_t sw_fdb_age_sweep(sw_fdb_table_t *fdb)
{
    time_t now     = monotonic_now_sec();
    size_t expired = 0;

    pthread_rwlock_wrlock(&fdb->rwlock);
    for (int i = 0; i < FDB_HASH_BUCKETS; i++) {
        sw_fdb_entry_t *pos = NULL, *n = NULL;
        list_for_each_entry_safe(pos, n, &fdb->buckets[i], hash_node) {
            if (!pos->is_static &&
                (now - pos->last_seen) >= (time_t)fdb->aging_time_sec) {
                list_del(&pos->hash_node);
                free(pos);
                fdb->count--;
                expired++;
            }
        }
    }
    pthread_rwlock_unlock(&fdb->rwlock);
    return expired;
}

size_t sw_fdb_flush_dynamic(sw_fdb_table_t *fdb)
{
    size_t removed = 0;
    pthread_rwlock_wrlock(&fdb->rwlock);
    for (int i = 0; i < FDB_HASH_BUCKETS; i++) {
        sw_fdb_entry_t *pos = NULL, *n = NULL;
        list_for_each_entry_safe(pos, n, &fdb->buckets[i], hash_node) {
            if (!pos->is_static) {
                list_del(&pos->hash_node);
                free(pos);
                fdb->count--;
                removed++;
            }
        }
    }
    pthread_rwlock_unlock(&fdb->rwlock);
    return removed;
}
