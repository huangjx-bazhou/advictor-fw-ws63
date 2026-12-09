#include <app_init.h>
#include <common_def.h>
#include <securec.h>
#include <sle_connection_manager.h>
#include <sle_device_discovery.h>
#include <sle_errcode.h>
#include <sle_ssap_client.h>
#include <soc_osal.h>

#define SLE_CLIENT_LOG(fmt, ...) osal_printk("[sle client] " fmt "\r\n", ##__VA_ARGS__)

static sle_announce_seek_callbacks_t g_seek_cbk = {0};
static sle_connection_callbacks_t g_connect_cbk = {0};
static ssapc_callbacks_t g_ssapc_cbk = {0};

/** 应用 UUID：作为入参传给 ssapc_register_client，标识本客户端（多连接共用一个）。
 *  当前全 0 也能注册成功；若后续要与服务端做 UUID 匹配，按协议填成约定值 */
static sle_uuid_t g_client_uuid = {0};

/** SSAP 客户端 ID：SLE 使能后由 ssapc_register_client 回填（出参），
 *  后续 ssapc_exchange_info_req / write / read 都用它作为客户端标识 */
static uint8_t g_client_id = 0;

/** 最大连接数量 */
#define SLE_MAX_CONNECT_NUM 64

/** 服务端设备信息 */
typedef struct sle_remote_info {
    sle_addr_t addr;
} sle_remote_info_t;

/** 服务端设备信息数组 */
static sle_remote_info_t g_remote_info[SLE_MAX_CONNECT_NUM] = {0};

/** 服务端数量 */
static uint16_t g_remote_count = 0;

/**
 * @brief 设置 SLE 默认连接参数，在发起连接前由 sle_enable_cb 调用
 * @return ERRCODE_SLE_SUCCESS 设置成功；否则为错误码
 * @note 本函数配置的是"建链阶段"参数，与 sle_start_scan 里"发现设备阶段"的
 *       seek_interval/seek_window 是两套独立参数，不要混淆。
 *       单位：scan_interval/scan_window/min_interval/max_interval 均为 125us（1 slot），
 *       timeout 为 10ms。取值范围见各字段注释。
 *       关键约束 timeout 必须显著大于连接间隔（建议 >= 2 倍），否则一次丢包后
 *       下一次调度机会到来前就被判失联，触发 0x07 连接超时断链。
 *       当前 max_interval=200ms、timeout=500ms（2.5 倍），可容忍连续丢 1 个包。
 */
static errcode_t sle_set_default_connection_param(void)
{
    /* SLE 默认连接参数 */
    sle_default_connect_param_t param = {0};

    /* 是否打开链路过滤 0:不打开 1:打开 */
    param.enable_filter_policy = 0;

    /* 链路扫描带宽 SLE_SEEK_PHY_1M(1):1M SLE_SEEK_PHY_2M(2):2M */
    param.initiate_phys = SLE_SEEK_PHY_1M;

    /* 链路建立时是否进行G和T交互
      SLE_ANNOUNCE_ROLE_T_CAN_NEGO(0):期望做T可协商
      SLE_ANNOUNCE_ROLE_G_CAN_NEGO(1):期望做G可协商
      SLE_ANNOUNCE_ROLE_T_NO_NEGO(2): 期望做T不可协商
      SLE_ANNOUNCE_ROLE_G_NO_NEGO(3): 期望做G不可协商 */
    param.gt_negotiate = SLE_ANNOUNCE_ROLE_G_CAN_NEGO;

    /* 扫描对端设备的时间间隔，取值范围[0x0014, 0xFFFF]，单位：125us */
    param.scan_interval = 400;

    /* 扫描对端设备的时间窗口，取值范围[0x0014, scan_interval]，单位：125us */
    param.scan_window = 20;

    /* 链路最小调度时间间隔(2ms)，取值范围[0x0010, max_interval]，单位：125us */
    param.min_interval = 0x0010;

    /* 链路最大调度时间间隔(200ms)，取值范围[0x0010, 0x7D00]，单位：125us */
    param.max_interval = 0x0640;

    /* 链路超时时间(500ms)，取值范围[0x000A, 0x0C80]，单位：10ms */
    param.timeout = 50;

    errcode_t ret = sle_default_connection_param_set(&param);
    if (ERRCODE_SLE_SUCCESS != ret) {
        SLE_CLIENT_LOG("sle_default_connection_param_set failed, ret:0x%02X", ret);
    }
    return ret;
}

/**
 * @brief 配置并启动 SLE 扫描（被动扫描 / 1M PHY / 100% 占空比）
 * @return ERRCODE_SLE_SUCCESS 扫描已启动；否则为错误码
 * @note 由 sle_enable_cb 在 SLE 使能成功后调用。配置与启动分两步，
 *       两步的返回值都必须检查：sle_set_seek_param 对参数几乎不校验（任何值都返回成功），
 *       非法值要到 sle_start_seek 才被拒绝，返回 0x80006004 (ERRCODE_SLE_FAIL)。
 * @note seek_interval/seek_window 单位 125us（0.125ms），取值 [0x0014, 0xFFFF]，
 *       隐藏约束 window <= interval。本例 100/100 = 12.5ms/12.5ms，100% 占空比连续扫描，
 *       是官方全部 client 示例的标准值。本设备是网关（常供电）无需省电；
 *       实测回调率由服务端广播量决定，扫描再激进也不会更快。
 */
static errcode_t sle_start_scan(void)
{
    sle_seek_param_t param = {0};

    /* 本端用公共地址，官方示例全部如此 */
    param.own_addr_type = SLE_ADDRESS_TYPE_PUBLIC;

    /* 不去重：实测该开关不可靠（判重键疑似含 RSSI），client 示例也全为 0 */
    param.filter_duplicates = 0;

    /* 不过滤：白名单值 SLE_SEEK_FILTER_ALLOW_WLST 头文件标注预留，无示例使用 */
    param.seek_filter_policy = SLE_SEEK_FILTER_ALLOW_ALL;

    /* 仅 1M：实测多 PHY 组合(0x07)直接返回 0x80006004 失败 */
    param.seek_phys = SLE_SEEK_PHY_1M;

    /* 扫描类型。SLE_SEEK_PASSIVE(0)：被动扫描；SLE_SEEK_ACTIVE(1)：主动扫描 */
    param.seek_type[0] = SLE_SEEK_PASSIVE;

    /* 扫描间隔。取值范围[0x14, 0xFFFF]，单位125μs */
    param.seek_interval[0] = 100; /* 100 * 0.125ms = 12.5ms */

    /* 扫描窗口。取值范围[0x14, 0xFFFF]，单位125μs */
    param.seek_window[0] = 100; /* 100 * 0.125ms = 12.5ms */

    errcode_t ret = sle_set_seek_param(&param);
    if (ERRCODE_SLE_SUCCESS != ret) {
        SLE_CLIENT_LOG("sle_set_seek_param failed, ret:0x%02X", ret);
        return ret;
    }

    ret = sle_start_seek();
    if (ERRCODE_SLE_SUCCESS != ret) {
        SLE_CLIENT_LOG("sle_start_seek failed, ret:0x%02X", ret);
    }
    return ret;
}

/**
 * @brief SLE 使能完成回调，注册在 g_seek_cbk.sle_enable_cb，由协议栈在 enable_sle() 完成后调用
 * @param status SLE 使能结果，ERRCODE_SLE_SUCCESS 表示成功
 * @note 本回调运行于 SLE service 线程，不能阻塞或长时间等待。
 *       初始化按序做三件事，任一步失败就打日志并 return，不继续后续步骤：
 *       1) sle_set_default_connection_param：设置建链阶段的默认连接参数（建链前必须完成）；
 *       2) ssapc_register_client：注册 SSAP 客户端并取得 g_client_id，必须在扫描/连接之前完成，
 *          后续 ssapc_exchange_info_req 等所有 SSAP 请求都用它作为客户端标识；
 *       3) sle_start_scan：启动发现设备阶段的扫描，开始主动发现服务端。
 *       三步都轻量（纯配置/注册），不含阻塞操作；设备在 SLE service 线程回调中不可睡眠。
 */
static void sle_enable_cb(errcode_t status)
{
    /* 检查SLE使能结果 */
    if (ERRCODE_SLE_SUCCESS != status) {
        SLE_CLIENT_LOG("sle_enable_cb status:0x%02X, enable failed", status);
        return;
    }

    /* 设置默认连接参数 */
    errcode_t ret = sle_set_default_connection_param();
    if (ERRCODE_SLE_SUCCESS != ret) {
        SLE_CLIENT_LOG("sle_set_default_connection_param failed, ret:0x%02X", ret);
        return;
    }

    /* 扫描/连接之前注册 SSAP 客户端，取得 client_id（多连接场景必需） */
    ret = ssapc_register_client(&g_client_uuid, &g_client_id);
    if (ERRCODE_SLE_SUCCESS != ret) {
        SLE_CLIENT_LOG("ssapc_register_client failed, ret:0x%02X", ret);
        return;
    }

    SLE_CLIENT_LOG("ssapc_register_client ok, client_id=%u", (unsigned int)g_client_id);

    /* 开始扫描 */
    sle_start_scan();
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
    if (ERRCODE_SLE_SUCCESS == status) {
        sle_connect_remote_device(&g_remote_info[g_remote_count].addr);
    }
}

static void sle_seek_result_cb(sle_seek_result_info_t *seek_result_data)
{
    if (NULL == seek_result_data) {
        SLE_CLIENT_LOG("sle_seek_result_cb: result is NULL");
        return;
    }

    SLE_CLIENT_LOG("seek result: event_type=0x%02X, addr_type=%u, addr=%02X:%02X:%02X:%02X:%02X:%02X",
                   (unsigned int)seek_result_data->event_type, (unsigned int)seek_result_data->addr.type,
                   (unsigned int)seek_result_data->addr.addr[0], (unsigned int)seek_result_data->addr.addr[1],
                   (unsigned int)seek_result_data->addr.addr[2], (unsigned int)seek_result_data->addr.addr[3],
                   (unsigned int)seek_result_data->addr.addr[4], (unsigned int)seek_result_data->addr.addr[5]);
    SLE_CLIENT_LOG(
        "direct_addr_type=%u, direct_addr=%02X:%02X:%02X:%02X:%02X:%02X, rssi=%d dBm, "
        "data_status=0x%02X, data_length=%u",
        (unsigned int)seek_result_data->direct_addr.type, (unsigned int)seek_result_data->direct_addr.addr[0],
        (unsigned int)seek_result_data->direct_addr.addr[1], (unsigned int)seek_result_data->direct_addr.addr[2],
        (unsigned int)seek_result_data->direct_addr.addr[3], (unsigned int)seek_result_data->direct_addr.addr[4],
        (unsigned int)seek_result_data->direct_addr.addr[5], (int)(int8_t)seek_result_data->rssi,
        (unsigned int)seek_result_data->data_status, (unsigned int)seek_result_data->data_length);

    if ((seek_result_data->data_length > 0) && (seek_result_data->data != NULL)) {
        osal_printk("[sle client] data:");
        for (uint8_t i = 0; i < seek_result_data->data_length; i++) {
            osal_printk(" %02X", (unsigned int)seek_result_data->data[i]);
        }
        osal_printk("\r\n");
    } else if (seek_result_data->data_length > 0) {
        SLE_CLIENT_LOG("seek result data is NULL, length=%u", (unsigned int)seek_result_data->data_length);
    }

    memcpy_s(&g_remote_info[g_remote_count].addr, sizeof(sle_addr_t), &seek_result_data->addr, sizeof(sle_addr_t));
    sle_stop_seek();
}

static void sle_connect_state_changed_cb(uint16_t conn_id,
                                         const sle_addr_t *addr,
                                         sle_acb_state_t conn_state,
                                         sle_pair_state_t pair_state,
                                         sle_disc_reason_t disc_reason)
{

    SLE_CLIENT_LOG(
        "conn state changed: conn_id=%u, addr_type=%u, addr=%02X:%02X:%02X:%02X:%02X:%02X, "
        "conn_state=0x%02X, pair_state=0x%02X, disc_reason=0x%02X",
        (unsigned int)conn_id, (unsigned int)addr->type, (unsigned int)addr->addr[0], (unsigned int)addr->addr[1],
        (unsigned int)addr->addr[2], (unsigned int)addr->addr[3], (unsigned int)addr->addr[4],
        (unsigned int)addr->addr[5], (unsigned int)conn_state, (unsigned int)pair_state, (unsigned int)disc_reason);

    switch (conn_state) {
        case SLE_ACB_STATE_CONNECTED:
            if (SLE_PAIR_NONE == pair_state) {
                sle_pair_remote_device(addr);
            }
            break;
        case SLE_ACB_STATE_DISCONNECTED:
            /* code */
            break;
        default:
            break;
    }

    /* 重启扫描 */
    sle_start_seek();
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
    SLE_CLIENT_LOG("sle_auth_complete_cb: conn_id=%u, addr_type=%u, addr=%02X:%02X:%02X:%02X:%02X:%02X, status=0x%02X",
                   (unsigned int)conn_id, (unsigned int)addr->type, (unsigned int)addr->addr[0],
                   (unsigned int)addr->addr[1], (unsigned int)addr->addr[2], (unsigned int)addr->addr[3],
                   (unsigned int)addr->addr[4], (unsigned int)addr->addr[5], (unsigned int)status);
    if (ERRCODE_SLE_SUCCESS != status) {
        sle_remove_paired_remote_device(addr);
    }

    if (NULL == evt) {
        SLE_CLIENT_LOG("sle_auth_complete_cb: evt=NULL");
        return;
    }

    SLE_CLIENT_LOG(
        "sle_auth_complete_cb evt: link_key=%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:"
        "%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X",
        (unsigned int)evt->link_key[0], (unsigned int)evt->link_key[1], (unsigned int)evt->link_key[2],
        (unsigned int)evt->link_key[3], (unsigned int)evt->link_key[4], (unsigned int)evt->link_key[5],
        (unsigned int)evt->link_key[6], (unsigned int)evt->link_key[7], (unsigned int)evt->link_key[8],
        (unsigned int)evt->link_key[9], (unsigned int)evt->link_key[10], (unsigned int)evt->link_key[11],
        (unsigned int)evt->link_key[12], (unsigned int)evt->link_key[13], (unsigned int)evt->link_key[14],
        (unsigned int)evt->link_key[15]);
    SLE_CLIENT_LOG(
        "sle_auth_complete_cb evt: crypto_algo=0x%02X, key_deriv_algo=0x%02X, "
        "integr_chk_ind=0x%02X, is_bond=0x%02X",
        (unsigned int)evt->crypto_algo, (unsigned int)evt->key_deriv_algo, (unsigned int)evt->integr_chk_ind,
        (unsigned int)evt->is_bond);
}

static void sle_pair_complete_cb(uint16_t conn_id, const sle_addr_t *addr, errcode_t status)
{
    SLE_CLIENT_LOG("sle_pair_complete_cb: conn_id=%u, addr_type=%u, addr=%02X:%02X:%02X:%02X:%02X:%02X, status=0x%02X",
                   (unsigned int)conn_id, (unsigned int)addr->type, (unsigned int)addr->addr[0],
                   (unsigned int)addr->addr[1], (unsigned int)addr->addr[2], (unsigned int)addr->addr[3],
                   (unsigned int)addr->addr[4], (unsigned int)addr->addr[5], (unsigned int)status);

    if (ERRCODE_SLE_SUCCESS != status) {
        sle_remove_paired_remote_device(addr);
        return;
    }

    ssap_exchange_info_t info = {0};
    info.mtu_size = 1500;
    info.version = 1;
    ssapc_exchange_info_req(g_client_id, conn_id, &info);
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
    SLE_CLIENT_LOG("ssapc_exchange_info_cb: client_id=%u, conn_id=%u, mtu_size=%u, version=%u, status=0x%02X",
                   (unsigned int)client_id, (unsigned int)conn_id, (unsigned int)param->mtu_size,
                   (unsigned int)param->version, (unsigned int)status);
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
