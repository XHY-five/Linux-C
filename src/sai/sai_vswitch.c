#include "sai/sai.h"
#include "common/ipc_proto.h"

#include <stdio.h>
#include <string.h>

static char g_dp_sock_path[108] = SW_DP_SOCK_PATH;
/* 缓存每个端口最近设置的 PVID 与模式，方便分步 set_port_attribute 调用 */
static uint16_t g_port_pvid[MAX_SW_PORTS + 1];

static const sai_attribute_t *find_attr(uint32_t count, const sai_attribute_t *list, sai_attr_id_t id)
{
    for (uint32_t i = 0; i < count; i++) {
        if (list[i].id == id) {
            return &list[i];
        }
    }
    return NULL;
}

/* -------------------- 1. VLAN 实现 -------------------- */
static sai_status_t vsw_create_vlan(sai_object_id_t *vlan_oid,
                                    sai_object_id_t switch_id,
                                    uint32_t attr_count,
                                    const sai_attribute_t *attr_list)
{
    (void)switch_id;
    if (!vlan_oid || !attr_list) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    const sai_attribute_t *vid_attr = find_attr(attr_count, attr_list, SAI_VLAN_ATTR_VLAN_ID);
    if (!vid_attr) {
        return SAI_STATUS_INVALID_PARAMETER;
    }

    sw_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.cmd     = SW_IPC_CMD_VLAN_CREATE;
    req.vlan_id = vid_attr->value.u16;

    if (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) < 0) {
        return SAI_STATUS_FAILURE;
    }
    *vlan_oid = SAI_OID_MAKE(SAI_OBJECT_TYPE_VLAN, req.vlan_id);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t vsw_remove_vlan(sai_object_id_t vlan_oid)
{
    if (SAI_OID_GET_TYPE(vlan_oid) != SAI_OBJECT_TYPE_VLAN) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    sw_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.cmd     = SW_IPC_CMD_VLAN_DELETE;
    req.vlan_id = (uint16_t)SAI_OID_GET_VAL(vlan_oid);

    return (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) == 0)
           ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
}

static const sai_vlan_api_t g_vlan_api = {
    .create_vlan = vsw_create_vlan,
    .remove_vlan = vsw_remove_vlan
};

/* -------------------- 2. PORT 实现 -------------------- */
static sai_status_t vsw_set_port_attribute(sai_object_id_t port_oid,
                                           const sai_attribute_t *attr)
{
    if (SAI_OID_GET_TYPE(port_oid) != SAI_OBJECT_TYPE_PORT || !attr) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    uint32_t port_id = (uint32_t)SAI_OID_GET_VAL(port_oid);
    if (port_id < 1 || port_id > MAX_SW_PORTS) {
        return SAI_STATUS_INVALID_PARAMETER;
    }

    sw_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.port_id = port_id;

    if (attr->id == SAI_PORT_ATTR_PORT_VLAN_ID) {
        g_port_pvid[port_id] = attr->value.u16;
        req.cmd     = SW_IPC_CMD_PORT_SET_ACCESS;
        req.vlan_id = attr->value.u16;
        return (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) == 0)
               ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
    } else if (attr->id == SAI_PORT_ATTR_TRUNK_VLAN_LIST) {
        req.cmd     = SW_IPC_CMD_PORT_SET_TRUNK;
        req.vlan_id = (g_port_pvid[port_id] > 0) ? g_port_pvid[port_id] : 1;
        for (uint32_t i = 0; i < attr->value.vlanlist.count; i++) {
            uint16_t v = attr->value.vlanlist.list[i];
            if (v >= 1 && v <= MAX_VLAN_ID) {
                VLAN_BMP_SET(req.vlan_bmp, v);
            }
        }
        return (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) == 0)
               ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
    }
    return SAI_STATUS_INVALID_PARAMETER;
}

static const sai_port_api_t g_port_api = {
    .set_port_attribute = vsw_set_port_attribute
};

/* -------------------- 3. FDB 实现 -------------------- */
static sai_status_t vsw_create_fdb_entry(const sai_fdb_entry_t *fdb_entry,
                                         uint32_t attr_count,
                                         const sai_attribute_t *attr_list)
{
    if (!fdb_entry || !attr_list) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    const sai_attribute_t *p_attr = find_attr(attr_count, attr_list, SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID);
    if (!p_attr || SAI_OID_GET_TYPE(p_attr->value.oid) != SAI_OBJECT_TYPE_PORT) {
        return SAI_STATUS_INVALID_PARAMETER;
    }

    sw_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.cmd     = SW_IPC_CMD_FDB_ADD_STATIC;
    req.vlan_id = fdb_entry->bv_id;
    req.port_id = (uint32_t)SAI_OID_GET_VAL(p_attr->value.oid);
    memcpy(req.mac, fdb_entry->mac_address, MAC_ADDR_LEN);

    return (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) == 0)
           ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
}

static sai_status_t vsw_flush_fdb_entries(sai_object_id_t switch_id,
                                          uint32_t attr_count,
                                          const sai_attribute_t *attr_list)
{
    (void)switch_id;
    (void)attr_count;
    (void)attr_list;

    sw_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.cmd = SW_IPC_CMD_FDB_FLUSH;
    return (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) == 0)
           ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
}

static const sai_fdb_api_t g_fdb_api = {
    .create_fdb_entry  = vsw_create_fdb_entry,
    .flush_fdb_entries = vsw_flush_fdb_entries
};

/* -------------------- 4. ROUTER INTERFACE (SVI) 实现 -------------------- */
static sai_status_t vsw_create_rif(sai_object_id_t *rif_oid,
                                   sai_object_id_t switch_id,
                                   uint32_t attr_count,
                                   const sai_attribute_t *attr_list)
{
    (void)switch_id;
    if (!rif_oid || !attr_list) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    const sai_attribute_t *a_vid  = find_attr(attr_count, attr_list, SAI_ROUTER_INTERFACE_ATTR_VLAN_ID);
    const sai_attribute_t *a_ip   = find_attr(attr_count, attr_list, SAI_ROUTER_INTERFACE_ATTR_IP4_ADDR);
    const sai_attribute_t *a_plen = find_attr(attr_count, attr_list, SAI_ROUTER_INTERFACE_ATTR_PREFIX_LEN);
    if (!a_vid || !a_ip || !a_plen) {
        return SAI_STATUS_INVALID_PARAMETER;
    }

    sw_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.cmd        = SW_IPC_CMD_SVI_ADD;
    req.vlan_id    = a_vid->value.u16;
    req.ip_addr    = a_ip->value.ip4;
    req.prefix_len = a_plen->value.u8;

    if (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) < 0) {
        return SAI_STATUS_FAILURE;
    }
    *rif_oid = SAI_OID_MAKE(SAI_OBJECT_TYPE_ROUTER_INTERFACE, req.vlan_id);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t vsw_remove_rif(sai_object_id_t rif_oid)
{
    if (SAI_OID_GET_TYPE(rif_oid) != SAI_OBJECT_TYPE_ROUTER_INTERFACE) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    sw_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.cmd     = SW_IPC_CMD_SVI_DEL;
    req.vlan_id = (uint16_t)SAI_OID_GET_VAL(rif_oid);

    return (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) == 0)
           ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
}

static const sai_router_interface_api_t g_rif_api = {
    .create_router_interface = vsw_create_rif,
    .remove_router_interface = vsw_remove_rif
};

/* -------------------- 5. ROUTE 实现 -------------------- */
static sai_status_t vsw_create_route(const sai_route_entry_t *route_entry,
                                     uint32_t attr_count,
                                     const sai_attribute_t *attr_list)
{
    if (!route_entry || !attr_list) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    const sai_attribute_t *a_nh = find_attr(attr_count, attr_list, SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_IP4);
    if (!a_nh) {
        return SAI_STATUS_INVALID_PARAMETER;
    }

    sw_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.cmd         = SW_IPC_CMD_ROUTE_ADD;
    req.ip_addr     = route_entry->prefix_ip4;
    req.prefix_len  = route_entry->prefix_len;
    req.next_hop_ip = a_nh->value.ip4;

    return (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) == 0)
           ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
}

static sai_status_t vsw_remove_route(const sai_route_entry_t *route_entry)
{
    if (!route_entry) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    sw_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.cmd        = SW_IPC_CMD_ROUTE_DEL;
    req.ip_addr    = route_entry->prefix_ip4;
    req.prefix_len = route_entry->prefix_len;

    return (sw_ipc_request_dp(g_dp_sock_path, &req, NULL) == 0)
           ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
}

static const sai_route_api_t g_route_api = {
    .create_route_entry = vsw_create_route,
    .remove_route_entry = vsw_remove_route
};

/* -------------------- SAI 全局入口实现 -------------------- */
sai_status_t sai_api_initialize(const char *dp_sock_path)
{
    if (dp_sock_path && dp_sock_path[0] != '\0') {
        snprintf(g_dp_sock_path, sizeof(g_dp_sock_path), "%s", dp_sock_path);
    }
    for (int i = 0; i <= MAX_SW_PORTS; i++) {
        g_port_pvid[i] = 1;
    }
    return SAI_STATUS_SUCCESS;
}

sai_status_t sai_api_query(sai_api_t api_id, void **api_method_table)
{
    if (!api_method_table) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    switch (api_id) {
    case SAI_API_VLAN:
        *api_method_table = (void *)&g_vlan_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_PORT:
        *api_method_table = (void *)&g_port_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_FDB:
        *api_method_table = (void *)&g_fdb_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_ROUTER_INTERFACE:
        *api_method_table = (void *)&g_rif_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_ROUTE:
        *api_method_table = (void *)&g_route_api;
        return SAI_STATUS_SUCCESS;
    default:
        *api_method_table = NULL;
        return SAI_STATUS_INVALID_PARAMETER;
    }
}

sai_status_t sai_api_uninitialize(void)
{
    return SAI_STATUS_SUCCESS;
}
