#include <app_init.h>
#include <common_def.h>
#include <sle_connection_manager.h>
#include <sle_device_discovery.h>
#include <sle_errcode.h>
#include <sle_ssap_client.h>
#include <soc_osal.h>

#define SLE_CLIENT_LOG(fmt, ...) osal_printk("[sle client] " fmt "\r\n", ##__VA_ARGS__)

static sle_announce_seek_callbacks_t g_seek_cbk = {0};
static sle_connection_callbacks_t g_connect_cbk = {0};
static ssapc_callbacks_t g_ssapc_cbk = {0};

static void sle_enable_cb(errcode_t status)
{
    switch (status) {
        case ERRCODE_SLE_SUCCESS:
            SLE_CLIENT_LOG("sle_enable_cb status:0x%02X, enable success", status);
            break;
        default:
            SLE_CLIENT_LOG("sle_enable_cb status:0x%02X, enable failed", status);
            break;
    }
}

static void sle_disable_cb(errcode_t status)
{
    SLE_CLIENT_LOG("sle_disable_cb status:0x%02X", status);
}

static void sle_start_seek_cb(errcode_t status)
{
    SLE_CLIENT_LOG("sle_start_seek_cb status:0x%02X", status);
}

static void sle_seek_disable_cb(errcode_t status)
{
    SLE_CLIENT_LOG("sle_seek_disable_cb status:0x%02X", status);
}

static void sle_seek_result_cb(sle_seek_result_info_t *seek_result_data)
{
    unused(seek_result_data);
    SLE_CLIENT_LOG("sle_seek_result_cb");
}

static void sle_connect_state_changed_cb(uint16_t conn_id,
                                         const sle_addr_t *addr,
                                         sle_acb_state_t conn_state,
                                         sle_pair_state_t pair_state,
                                         sle_disc_reason_t disc_reason)
{
    unused(conn_id);
    unused(addr);
    unused(conn_state);
    unused(pair_state);
    unused(disc_reason);
}

static void sle_connect_param_update_req_cb(uint16_t conn_id,
                                            errcode_t status,
                                            const sle_connection_param_update_req_t *param)
{
    unused(conn_id);
    unused(status);
    unused(param);
}

static void sle_connect_param_update_cb(uint16_t conn_id,
                                        errcode_t status,
                                        const sle_connection_param_update_evt_t *param)
{
    unused(conn_id);
    unused(status);
    unused(param);
}

static void sle_auth_complete_cb(uint16_t conn_id,
                                 const sle_addr_t *addr,
                                 errcode_t status,
                                 const sle_auth_info_evt_t *evt)
{
    unused(conn_id);
    unused(addr);
    unused(status);
    unused(evt);
}

static void sle_pair_complete_cb(uint16_t conn_id, const sle_addr_t *addr, errcode_t status)
{
    unused(conn_id);
    unused(addr);
    unused(status);
}

static void sle_read_rssi_cb(uint16_t conn_id, int8_t rssi, errcode_t status)
{
    unused(conn_id);
    unused(rssi);
    unused(status);
}

static void sle_low_latency_cb(uint8_t status, sle_addr_t *addr, uint8_t rate)
{
    unused(status);
    unused(addr);
    unused(rate);
}

static void sle_set_phy_cb(uint16_t conn_id, errcode_t status, const sle_set_phy_t *param)
{
    unused(conn_id);
    unused(status);
    unused(param);
}

static void sle_pair_remove_cb(const sle_addr_t *addr, errcode_t status)
{
    unused(addr);
    unused(status);
}

static void ssapc_find_structure_cb(uint8_t client_id,
                                    uint16_t conn_id,
                                    ssapc_find_service_result_t *service,
                                    errcode_t status)
{
    unused(client_id);
    unused(conn_id);
    unused(service);
    unused(status);
}

static void ssapc_find_property_cb(uint8_t client_id,
                                   uint16_t conn_id,
                                   ssapc_find_property_result_t *property,
                                   errcode_t status)
{
    unused(client_id);
    unused(conn_id);
    unused(property);
    unused(status);
}

static void ssapc_find_structure_complete_cb(uint8_t client_id,
                                             uint16_t conn_id,
                                             ssapc_find_structure_result_t *structure_result,
                                             errcode_t status)
{
    unused(client_id);
    unused(conn_id);
    unused(structure_result);
    unused(status);
}

static void ssapc_read_cfm_cb(uint8_t client_id, uint16_t conn_id, ssapc_handle_value_t *read_data, errcode_t status)
{

    unused(client_id);
    unused(conn_id);
    unused(read_data);
    unused(status);
}

static void ssapc_read_by_uuid_complete_cb(uint8_t client_id,
                                           uint16_t conn_id,
                                           ssapc_read_by_uuid_cmp_result_t *cmp_result,
                                           errcode_t status)
{
    unused(client_id);
    unused(conn_id);
    unused(cmp_result);
    unused(status);
}

static void ssapc_write_cfm_cb(uint8_t client_id,
                               uint16_t conn_id,
                               ssapc_write_result_t *write_result,
                               errcode_t status)
{
    unused(client_id);
    unused(conn_id);
    unused(write_result);
    unused(status);
}

static void ssapc_exchange_info_cb(uint8_t client_id, uint16_t conn_id, ssap_exchange_info_t *param, errcode_t status)
{
    unused(client_id);
    unused(conn_id);
    unused(param);
    unused(status);
}

static void ssapc_notification_cb(uint8_t client_id, uint16_t conn_id, ssapc_handle_value_t *data, errcode_t status)
{
    unused(client_id);
    unused(conn_id);
    unused(data);
    unused(status);
}

static void ssapc_indication_cb(uint8_t client_id, uint16_t conn_id, ssapc_handle_value_t *data, errcode_t status)
{
    unused(client_id);
    unused(conn_id);
    unused(data);
    unused(status);
}

static int sle_client_init(void *data)
{
    unused(data);

    osal_msleep(1000);

    g_seek_cbk.sle_enable_cb = sle_enable_cb;
    g_seek_cbk.sle_disable_cb = sle_disable_cb;
    g_seek_cbk.seek_enable_cb = sle_start_seek_cb;
    g_seek_cbk.seek_disable_cb = sle_seek_disable_cb;
    g_seek_cbk.seek_result_cb = sle_seek_result_cb;

    g_connect_cbk.connect_state_changed_cb = sle_connect_state_changed_cb;
    g_connect_cbk.connect_param_update_req_cb = sle_connect_param_update_req_cb;
    g_connect_cbk.connect_param_update_cb = sle_connect_param_update_cb;
    g_connect_cbk.auth_complete_cb = sle_auth_complete_cb;
    g_connect_cbk.pair_complete_cb = sle_pair_complete_cb;
    g_connect_cbk.read_rssi_cb = sle_read_rssi_cb;
    g_connect_cbk.low_latency_cb = sle_low_latency_cb;
    g_connect_cbk.set_phy_cb = sle_set_phy_cb;
    g_connect_cbk.pair_remove_cb = sle_pair_remove_cb;

    g_ssapc_cbk.find_structure_cb = ssapc_find_structure_cb;
    g_ssapc_cbk.ssapc_find_property_cbk = ssapc_find_property_cb;
    g_ssapc_cbk.find_structure_cmp_cb = ssapc_find_structure_complete_cb;
    g_ssapc_cbk.read_cfm_cb = ssapc_read_cfm_cb;
    g_ssapc_cbk.read_by_uuid_cmp_cb = ssapc_read_by_uuid_complete_cb;
    g_ssapc_cbk.write_cfm_cb = ssapc_write_cfm_cb;
    g_ssapc_cbk.exchange_info_cb = ssapc_exchange_info_cb;
    g_ssapc_cbk.notification_cb = ssapc_notification_cb;
    g_ssapc_cbk.indication_cb = ssapc_indication_cb;

    sle_announce_seek_register_callbacks(&g_seek_cbk);
    sle_connection_register_callbacks(&g_connect_cbk);
    ssapc_register_callbacks(&g_ssapc_cbk);

    return enable_sle();
}

static void sle_client_entry(void)
{
    osal_kthread_lock();
    osal_task *task_handle = osal_kthread_create((osal_kthread_handler)sle_client_init, NULL, "sle_client_task", 8192);
    if (NULL != task_handle) {
        osal_kthread_set_priority(task_handle, 26);
        osal_kfree(task_handle);
    }
    osal_kthread_unlock();
}

app_run(sle_client_entry);
