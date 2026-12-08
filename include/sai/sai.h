#ifndef MINISWITCH_SAI_H
#define MINISWITCH_SAI_H

#include <stdint.h>
#include <stdbool.h>

/*
 * ============================================================================
 * OCP SAI (Switch Abstraction Interface) 规范核心纯 C 子集实现
 *
 * [JD 核心考点：了解 SAI 接口规范 + C 语言函数指针表与联合体 union]
 * 在 SONiC 及现代交换机软件中，上层控制面（syncd/orchagent）绝不直接操作特定厂商芯片寄存器，
 * 而是通过统一的纯 C 语言 SAI 接口进行硬件编程：
 *   1. 所有交换机资源抽象为 64-bit Object ID (sai_object_id_t): 高 8 位存类型，低 56 位存实例 ID；
 *   2. 所有配置参数抽象为 Attribute 数组 (id + union value)，具备极强的向前/向后二进制扩展兼容性；
 *   3. 所有模块方法通过 sai_api_query(api_id, &method_table) 获取纯 C 函数指针表！
 * ============================================================================
 */

typedef int32_t  sai_status_t;
typedef uint64_t sai_object_id_t;
typedef uint32_t sai_attr_id_t;

#define SAI_NULL_OBJECT_ID              0ULL

/* SAI 标准状态返回码 */
#define SAI_STATUS_SUCCESS              0
#define SAI_STATUS_FAILURE              (-1)
#define SAI_STATUS_INVALID_PARAMETER    (-2)
#define SAI_STATUS_ITEM_NOT_FOUND       (-3)

/* SAI 对象类型枚举 */
typedef enum _sai_object_type_t {
    SAI_OBJECT_TYPE_NULL             = 0,
    SAI_OBJECT_TYPE_PORT             = 1,
    SAI_OBJECT_TYPE_VLAN             = 2,
    SAI_OBJECT_TYPE_ROUTER_INTERFACE = 3,
    SAI_OBJECT_TYPE_SWITCH           = 4
} sai_object_type_t;

/* OID 编解码位运算宏：高 8 位 Object Type，低 56 位实例编号 */
#define SAI_OID_MAKE(type, val) \
    ((((uint64_t)(type) & 0xFFULL) << 56) | ((uint64_t)(val) & 0x00FFFFFFFFFFFFFFULL))
#define SAI_OID_GET_TYPE(oid) \
    ((sai_object_type_t)(((uint64_t)(oid) >> 56) & 0xFFULL))
#define SAI_OID_GET_VAL(oid) \
    ((uint64_t)(oid) & 0x00FFFFFFFFFFFFFFULL)

/* SAI 功能模块 API ID */
typedef enum _sai_api_t {
    SAI_API_UNSPECIFIED      = 0,
    SAI_API_PORT             = 1,
    SAI_API_VLAN             = 2,
    SAI_API_FDB              = 3,
    SAI_API_ROUTER_INTERFACE = 4,
    SAI_API_ROUTE            = 5
} sai_api_t;

/* [C 语言笔试考点：union 联合体共享内存空间表示多态属性值] */
typedef union _sai_attribute_value_t {
    bool            booldata;
    uint8_t         u8;
    uint16_t        u16;
    uint32_t        u32;
    uint64_t        u64;
    uint32_t        ip4;            /* 网络字节序 IPv4 */
    uint8_t         mac[6];
    sai_object_id_t oid;
    struct {
        const uint16_t *list;
        uint32_t        count;
    } vlanlist;
} sai_attribute_value_t;

typedef struct _sai_attribute_t {
    sai_attr_id_t         id;
    sai_attribute_value_t value;
} sai_attribute_t;

/* ==================== 1. VLAN API 定义 ==================== */
typedef enum _sai_vlan_attr_t {
    SAI_VLAN_ATTR_VLAN_ID = 0x1000  /* u16: 1..4094 */
} sai_vlan_attr_t;

typedef sai_status_t (*sai_create_vlan_fn)(
    sai_object_id_t *vlan_oid,
    sai_object_id_t switch_id,
    uint32_t attr_count,
    const sai_attribute_t *attr_list);

typedef sai_status_t (*sai_remove_vlan_fn)(
    sai_object_id_t vlan_oid);

typedef struct _sai_vlan_api_t {
    sai_create_vlan_fn create_vlan;
    sai_remove_vlan_fn remove_vlan;
} sai_vlan_api_t;

/* ==================== 2. PORT API 定义 ==================== */
typedef enum _sai_port_tagging_mode_t {
    SAI_PORT_TAGGING_MODE_ACCESS = 0,
    SAI_PORT_TAGGING_MODE_TRUNK  = 1
} sai_port_tagging_mode_t;

typedef enum _sai_port_attr_t {
    SAI_PORT_ATTR_PORT_VLAN_ID      = 0x2000,   /* u16: PVID */
    SAI_PORT_ATTR_TAGGING_MODE      = 0x2001,   /* u32: sai_port_tagging_mode_t */
    SAI_PORT_ATTR_TRUNK_VLAN_LIST   = 0x2002    /* vlanlist */
} sai_port_attr_t;

typedef sai_status_t (*sai_set_port_attribute_fn)(
    sai_object_id_t port_oid,
    const sai_attribute_t *attr);

typedef struct _sai_port_api_t {
    sai_set_port_attribute_fn set_port_attribute;
} sai_port_api_t;

/* ==================== 3. FDB API 定义 ==================== */
typedef struct _sai_fdb_entry_t {
    sai_object_id_t switch_id;
    uint8_t         mac_address[6];
    uint16_t        bv_id;          /* Bridge / VLAN ID */
} sai_fdb_entry_t;

typedef enum _sai_fdb_entry_attr_t {
    SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID = 0x3000  /* oid: PORT OID */
} sai_fdb_entry_attr_t;

typedef sai_status_t (*sai_create_fdb_entry_fn)(
    const sai_fdb_entry_t *fdb_entry,
    uint32_t attr_count,
    const sai_attribute_t *attr_list);

typedef sai_status_t (*sai_flush_fdb_entries_fn)(
    sai_object_id_t switch_id,
    uint32_t attr_count,
    const sai_attribute_t *attr_list);

typedef struct _sai_fdb_api_t {
    sai_create_fdb_entry_fn  create_fdb_entry;
    sai_flush_fdb_entries_fn flush_fdb_entries;
} sai_fdb_api_t;

/* ==================== 4. ROUTER INTERFACE (SVI) API 定义 ==================== */
typedef enum _sai_router_interface_attr_t {
    SAI_ROUTER_INTERFACE_ATTR_VLAN_ID    = 0x4000,  /* u16 */
    SAI_ROUTER_INTERFACE_ATTR_IP4_ADDR   = 0x4001,  /* ip4 (network order) */
    SAI_ROUTER_INTERFACE_ATTR_PREFIX_LEN = 0x4002   /* u8 */
} sai_router_interface_attr_t;

typedef sai_status_t (*sai_create_router_interface_fn)(
    sai_object_id_t *rif_oid,
    sai_object_id_t switch_id,
    uint32_t attr_count,
    const sai_attribute_t *attr_list);

typedef sai_status_t (*sai_remove_router_interface_fn)(
    sai_object_id_t rif_oid);

typedef struct _sai_router_interface_api_t {
    sai_create_router_interface_fn create_router_interface;
    sai_remove_router_interface_fn remove_router_interface;
} sai_router_interface_api_t;

/* ==================== 5. ROUTE API 定义 ==================== */
typedef struct _sai_route_entry_t {
    sai_object_id_t switch_id;
    uint32_t        prefix_ip4;     /* 网络字节序 */
    uint8_t         prefix_len;
} sai_route_entry_t;

typedef enum _sai_route_entry_attr_t {
    SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_IP4 = 0x5000  /* ip4 (network order) */
} sai_route_entry_attr_t;

typedef sai_status_t (*sai_create_route_entry_fn)(
    const sai_route_entry_t *route_entry,
    uint32_t attr_count,
    const sai_attribute_t *attr_list);

typedef sai_status_t (*sai_remove_route_entry_fn)(
    const sai_route_entry_t *route_entry);

typedef struct _sai_route_api_t {
    sai_create_route_entry_fn create_route_entry;
    sai_remove_route_entry_fn remove_route_entry;
} sai_route_api_t;

/* ==================== SAI 全局生命周期与函数表查询入口 ==================== */
sai_status_t sai_api_initialize(const char *dp_sock_path);
sai_status_t sai_api_query(sai_api_t api_id, void **api_method_table);
sai_status_t sai_api_uninitialize(void);

#endif /* MINISWITCH_SAI_H */
