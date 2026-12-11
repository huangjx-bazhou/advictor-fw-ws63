#include <common_def.h>
#include <sle_connection_manager.h>
#include <sle_errcode.h>
#include <sle_ssap_client.h>
#include <soc_osal.h>
#include <stdio.h>
#include <tcxo.h>

#include "sle_ssapc.h"

#define SLE_CLIENT_LOG(fmt, ...) osal_printk("[sle client] " fmt "\r\n", ##__VA_ARGS__)
#define SLE_CLIENT_FUNC_LOG(fmt, ...) osal_printk("[sle client] [%s] " fmt "\r\n", __func__, ##__VA_ARGS__)

/** SSAP 客户端回调表，注册后由协议栈在 service 线程回调 */
static ssapc_callbacks_t g_ssapc_cbk = {0};

/** 服务发现过程中缓存的结果。
 *  conn_id 取自 find_structure_cb——实测 find_structure_cmp_cb（complete 回调）带回的 conn_id
 *  可能是 0，不能用它发请求；
 *  start_hdl/end_hdl 是服务占用的句柄区间（将来接业务时存进 conn_ctx_t）；
 *  property_hdl 是服务下属性（真正可读写的数据点）的句柄——所有读写请求都必须用它，
 *  写服务起始句柄会被服务端拒绝（GATT_STATUS_INVALID_OFFSET）。 */
static uint16_t g_discover_conn_id = 0;
static uint16_t g_discover_start_hdl = 0;
static uint16_t g_discover_end_hdl = 0;
static uint16_t g_discover_property_hdl = 0;

/* 跑流触发标记：读请求只发一次。
 * 服务端收到 read 请求就创建发包线程（参照 sle_speed_server），重复发会反复销毁重建线程。 */
static bool g_read_triggered = false;

/**
 * @brief Dump an arbitrary uint8 array to the log on a single line
 * @param tag  Label prefix, used to correlate with the main log entry
 * @param data Byte array to print, may be NULL
 * @param len  Number of bytes to print (uint16_t: throughput packets can be 512 bytes,
 *             which would be truncated to 0 if this were uint8_t)
 * @note Bytes are printed verbatim in array order; no byte-order conversion is applied.
 */
static void SLE_CLIENT_LOG_DATA(const char *tag, const uint8_t *data, uint16_t len)
{
    if (NULL == data) {
        SLE_CLIENT_LOG("[%s] data=(null)", tag);
        return;
    }

    if (len == 0) {
        SLE_CLIENT_LOG("[%s] data len == 0", tag);
        return;
    }

    osal_printk("[sle client] [%s] data=", tag);
    for (uint16_t i = 0; i < len; i++) {
        osal_printk("%02X", data[i]);
    }
    osal_printk("\r\n");
}

/**
 * @brief MTU 交换完成回调：由 sle_pair_complete_cb 里发的 ssapc_exchange_info_req 触发
 * @param client_id 客户端 ID
 * @param conn_id   连接句柄，后续所有 SSAP 请求都用它
 * @param param     协商结果：mtu_size 是两端取较小值后的最终 MTU，version 为协议版本（1=SLE）
 * @param status    交换结果，ERRCODE_SLE_SUCCESS(0) 为成功
 * @note 时序：配对成功 → 发 exchange_info_req(按对端能力请求 520 或 1500) → 本回调拿到协商值。
 *       这里的 mtu_size 才是真正生效的单包上限：
 *       - 对端是 BS21E 时上限 520（请求 1500 会被判非法、回落默认 251）；
 *       - 对端是 WS63 时支持 1500（speed_server 用 1200 字节包实测通过）。
 *       日志里的值应与服务端 ssaps_mtu_changed_cbk 一致，是排查"包被截断"问题的第一手依据。
 *       交换完成后紧接着发起【第一步】服务发现：按官方两步走流程，先查 PRIMARY_SERVICE
 *       （全句柄范围 0x0001~0xFFFF）拿到服务区间，再在 find_structure_cb 里查该区间下的属性句柄。
 *       必须等 exchange info 完成再做发现，保证后续读写都跑在已协商好的 MTU 上。
 *       回调运行于 SLE service 线程，不能阻塞。
 */
static void ssapc_exchange_info_cb(uint8_t client_id, uint16_t conn_id, ssap_exchange_info_t *param, errcode_t status)
{
    SLE_CLIENT_FUNC_LOG("client_id=%d, conn_id=%d, mtu_size=%u, version=%d, status=0x%02X", client_id, conn_id,
                        (unsigned int)param->mtu_size, param->version, status);

    /* 第一步：发现主服务，拿到句柄区间；属性发现放在 find_structure_cb 里做（两步走） */
    ssapc_find_structure_param_t find_param = {0};
    find_param.type = SSAP_FIND_TYPE_PRIMARY_SERVICE;
    find_param.start_hdl = 0x0001;
    find_param.end_hdl = 0xFFFF;
    ssapc_find_structure(g_client_id, conn_id, &find_param);
}

/**
 * @brief 服务发现回调：拿到一个服务及其句柄区间（type=PRIMARY_SERVICE / SERVICE_STRUCTURE 时触发）
 * @note 回调运行于 SLE service 线程，指针由协议栈申请/释放，这里只读。
 */
static void ssapc_find_structure_cb(uint8_t client_id,
                                    uint16_t conn_id,
                                    ssapc_find_service_result_t *service,
                                    errcode_t status)
{
    if (NULL == service) {
        SLE_CLIENT_LOG("find structure cb: service=NULL, client_id=%u, conn_id=%u, status=0x%02X",
                       (unsigned int)client_id, (unsigned int)conn_id, (unsigned int)status);
        return;
    }
    SLE_CLIENT_LOG("find structure cb: client_id=%u, conn_id=%u, status=0x%02X, start_hdl=0x%04X, end_hdl=0x%04X",
                   (unsigned int)client_id, (unsigned int)conn_id, (unsigned int)status,
                   (unsigned int)service->start_hdl, (unsigned int)service->end_hdl);
    SLE_CLIENT_LOG_DATA(__func__, service->uuid.uuid, service->uuid.len);

    /* 缓存本次发现的服务句柄区间和 conn_id，供后面的属性查询与读写请求使用 */
    g_discover_conn_id = conn_id;
    g_discover_start_hdl = service->start_hdl;
    g_discover_end_hdl = service->end_hdl;
    g_discover_property_hdl = 0; /* 属性句柄还没拿到，先清掉上一次的 */
    SLE_CLIENT_LOG("find structure cb: service range cached, conn_id=%u, hdl=[0x%04X, 0x%04X]", (unsigned int)conn_id,
                   (unsigned int)g_discover_start_hdl, (unsigned int)g_discover_end_hdl);

    /* 两步走服务发现：先查服务拿到句柄区间，再在这个区间里查属性。
     * 只查服务是不够的——读写请求必须用属性句柄，写服务起始句柄服务端会拒绝
     * （BS21E 上返回 GATT_STATUS_INVALID_OFFSET = 0x07）。
     * 参照 fw-bs2x/sle_uart_client 的写法。
     * 查询范围取 [start_hdl, end_hdl]：属性句柄落在服务声明句柄之后，
     * 服务区间本身已包含它（实测 BS21E/WS63 都是 0x0010~0x0011，属性为 0x0011）。 */
    ssapc_find_structure_param_t find_param = {0};
    find_param.type = SSAP_FIND_TYPE_PROPERTY;
    find_param.start_hdl = service->start_hdl;
    find_param.end_hdl = service->end_hdl;
    ssapc_find_structure(g_client_id, conn_id, &find_param);
}

/**
 * @brief 属性发现回调：拿到一个属性的 handle / 操作指示 / 描述符（type=PROPERTY 时触发）
 * @note handle 是后续 ssapc_read_req / ssapc_write_req 的目标；operate_indication 的位定义见
 * ssap_operate_indication_t。 回调运行于 SLE service 线程，指针由协议栈申请/释放，这里只读。
 */
static void ssapc_find_property_cb(uint8_t client_id,
                                   uint16_t conn_id,
                                   ssapc_find_property_result_t *property,
                                   errcode_t status)
{
    if (NULL == property) {
        SLE_CLIENT_LOG("find property cb: property=NULL, client_id=%u, conn_id=%u, status=0x%02X",
                       (unsigned int)client_id, (unsigned int)conn_id, (unsigned int)status);
        return;
    }
    SLE_CLIENT_LOG(
        "find property cb: client_id=%u, conn_id=%u, status=0x%02X, handle=0x%04X, "
        "operate_indication=0x%04X, descriptors_count=%u",
        (unsigned int)client_id, (unsigned int)conn_id, (unsigned int)status, (unsigned int)property->handle,
        (unsigned int)property->operate_indication, (unsigned int)property->descriptors_count);
    for (uint8_t i = 0; i < property->descriptors_count; i++) {
        SLE_CLIENT_LOG("find property cb: descriptors_type[%u]=0x%02X", (unsigned int)i,
                       (unsigned int)property->descriptors_type[i]);
    }
    SLE_CLIENT_LOG_DATA(__func__, property->uuid.uuid, property->uuid.len);

    /* 记录属性句柄：后续的读写请求必须用它。
     * 用服务起始句柄（start_hdl）写，服务端会拒绝——BS21E 上返回
     * GATT_STATUS_INVALID_OFFSET(0x07)，WS63 上返回 GATT_STATUS_INVALID_PDU(0x04)。 */
    g_discover_property_hdl = property->handle;

    /* 属性支持读 → 发读请求。对 speed_server / uart_server 这类服务端，
     * 读请求就是"开始跑流"的信号：服务端在 ssaps_read_request_cbk 里创建发包线程。
     * conn_id 用 find_structure_cb 缓存的值——本回调自带的 conn_id 不可靠。
     * 只发一次：服务端每收到一次 read 就会销毁重建发包线程。 */
    if ((0 != (property->operate_indication & SSAP_OPERATE_INDICATION_BIT_READ)) && (!g_read_triggered)) {
        g_read_triggered = true;
        errcode_t ret = ssapc_read_req(g_client_id, g_discover_conn_id, property->handle, SSAP_PROPERTY_TYPE_VALUE);
        SLE_CLIENT_LOG("find property cb: read_req handle=0x%04X, conn_id=%u, ret=0x%02X",
                       (unsigned int)property->handle, (unsigned int)g_discover_conn_id, (unsigned int)ret);
    }
}

/**
 * @brief 逐项回调：每发现一项报一次它的 type 和 uuid
 * @note 头文件注释写的是 "find completed"，但参数只带单个 type + uuid，官方样例里也是逐项打印。
 *       回调运行于 SLE service 线程，指针由协议栈申请/释放，这里只读。
 */
static void ssapc_find_structure_complete_cb(uint8_t client_id,
                                             uint16_t conn_id,
                                             ssapc_find_structure_result_t *structure_result,
                                             errcode_t status)
{
    if (NULL == structure_result) {
        SLE_CLIENT_LOG("find structure complete cb: result=NULL, client_id=%u, conn_id=%u, status=0x%02X",
                       (unsigned int)client_id, (unsigned int)conn_id, (unsigned int)status);
        return;
    }
    SLE_CLIENT_LOG("find structure complete cb: client_id=%u, conn_id=%u, status=0x%02X, type=%u",
                   (unsigned int)client_id, (unsigned int)conn_id, (unsigned int)status,
                   (unsigned int)structure_result->type);
    SLE_CLIENT_LOG_DATA(__func__, structure_result->uuid.uuid, structure_result->uuid.len);

    /* 这里不发任何请求：本次发现是"两步走"，真正的读请求在 find_property_cb 里发。
     * 原因：写服务起始句柄（start_hdl）会被服务端拒绝——BS21E 返回
     * GATT_STATUS_INVALID_OFFSET(0x07)，WS63 返回 GATT_STATUS_INVALID_PDU(0x04)。
     * 属性句柄要等 find_property_cb 才拿到，那时才是正确的读写目标。 */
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

/**
 * @brief 写请求完成回调，由 ssapc_write_req() 的服务端响应触发（write_cmd 不触发本回调）
 * @note 回调运行于 SLE service 线程，指针由协议栈申请/释放，这里只读。
 */
static void ssapc_write_cfm_cb(uint8_t client_id,
                               uint16_t conn_id,
                               ssapc_write_result_t *write_result,
                               errcode_t status)
{
    if (NULL == write_result) {
        SLE_CLIENT_LOG("write cfm cb: result=NULL, client_id=%u, conn_id=%u, status=0x%02X", (unsigned int)client_id,
                       (unsigned int)conn_id, (unsigned int)status);
        return;
    }
    SLE_CLIENT_LOG("write cfm cb: client_id=%u, conn_id=%u, status=0x%02X, handle=0x%04X, type=0x%02X, data_len=%u",
                   (unsigned int)client_id, (unsigned int)conn_id, (unsigned int)status,
                   (unsigned int)write_result->handle, (unsigned int)write_result->type,
                   (unsigned int)write_result->data_len);
    if ((NULL != write_result->data) && (write_result->data_len > 0)) {
        osal_printk("[sle client] write cfm cb data:");
        for (uint16_t i = 0; i < write_result->data_len; i++) {
            osal_printk(" %02X", (unsigned int)write_result->data[i]);
        }
        osal_printk("\r\n");
    }

    /* 跑流的触发点：服务端收到 read 请求就创建发包线程（参照 sle_speed_server）。
     * 用 find_property_cb 缓存的属性句柄，不要用 write_result->handle——
     * write 被服务端拒绝时它是 0，读请求会发到无效句柄上，服务端收不到。
     * g_read_triggered 守卫：读请求只发一次，避免服务端反复销毁重建发包线程。 */
    if ((0 != g_discover_property_hdl) && (!g_read_triggered)) {
        g_read_triggered = true;
        errcode_t ret = ssapc_read_req(g_client_id, conn_id, g_discover_property_hdl, SSAP_PROPERTY_TYPE_VALUE);
        SLE_CLIENT_LOG("write cfm cb: read_req handle=0x%04X, conn_id=%u, ret=0x%02X",
                       (unsigned int)g_discover_property_hdl, (unsigned int)conn_id, (unsigned int)ret);
    }
}

/**
 * @brief Callback invoked when a notification (unacknowledged server push) is received
 * @param client_id Client ID
 * @param conn_id   Connection ID
 * @param data      Received data: handle = property handle, type = property type,
 *                  data_len / data = payload
 * @param status    Receive result, ERRCODE_SLE_SUCCESS(0) on success
 * @note Unlike an indication, a notification needs no client confirmation, so it is faster and
 *       is the path this project's throughput stream uses (server sends via ssaps_notify_indicate).
 *       The handler only logs the header and dumps the payload; it does not block.
 *       Runs in the SLE service context; buffers are owned/freed by the stack, read-only here.
 */
static void ssapc_notification_cb(uint8_t client_id, uint16_t conn_id, ssapc_handle_value_t *data, errcode_t status)
{
    SLE_CLIENT_FUNC_LOG("client_id=%d, conn_id=%d, status=0x%02X", client_id, conn_id, status);

    if (NULL == data) {
        SLE_CLIENT_FUNC_LOG("null data");
        return;
    }

    SLE_CLIENT_FUNC_LOG("handle=%d, type=%d, data_len=%d", data->handle, data->type, data->data_len);

    SLE_CLIENT_LOG_DATA(__func__, data->data, data->data_len);
}

/**
 * @brief Callback invoked when an indication (acknowledged server push) is received
 * @param client_id Client ID
 * @param conn_id   Connection ID
 * @param data      Received data: handle = property handle, type = property type,
 *                  data_len / data = payload
 * @param status    Receive result, ERRCODE_SLE_SUCCESS(0) on success
 */
static void ssapc_indication_cb(uint8_t client_id, uint16_t conn_id, ssapc_handle_value_t *data, errcode_t status)
{
    SLE_CLIENT_FUNC_LOG("client_id=%d, conn_id=%d, status=0x%02X", client_id, conn_id, status);

    if (NULL == data) {
        SLE_CLIENT_FUNC_LOG("null data");
        return;
    }

    SLE_CLIENT_FUNC_LOG("handle=%d, type=%d, data_len=%d", data->handle, data->type, data->data_len);

    SLE_CLIENT_LOG_DATA(__func__, data->data, data->data_len);
}

/**
 * @brief Register the SSAP client callback table with the stack
 * @note Field names follow the SDK header verbatim — in particular ssapc_find_property_cbk is an
 *       inconsistent name in the SDK; do not "fix" it. All nine callbacks are installed here.
 */
void sle_ssapc_callbacks_register(void)
{
    g_ssapc_cbk.exchange_info_cb = ssapc_exchange_info_cb;
    g_ssapc_cbk.find_structure_cb = ssapc_find_structure_cb;
    g_ssapc_cbk.ssapc_find_property_cbk = ssapc_find_property_cb;
    g_ssapc_cbk.find_structure_cmp_cb = ssapc_find_structure_complete_cb;
    g_ssapc_cbk.read_cfm_cb = ssapc_read_cfm_cb;
    g_ssapc_cbk.read_by_uuid_cmp_cb = ssapc_read_by_uuid_complete_cb;
    g_ssapc_cbk.write_cfm_cb = ssapc_write_cfm_cb;
    g_ssapc_cbk.notification_cb = ssapc_notification_cb;
    g_ssapc_cbk.indication_cb = ssapc_indication_cb;

    errcode_t err = ssapc_register_callbacks(&g_ssapc_cbk);
    if (ERRCODE_SUCC != err) {
        SLE_CLIENT_FUNC_LOG("ssapc register callbacks failed");
    } else {
        SLE_CLIENT_FUNC_LOG("ssapc register callbacks successfully");
    }
}
