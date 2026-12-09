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

/**
 * @brief SLE 广播数据类型，即广播 TLV 段里的 T（类型）字段
 * @note 整段复制自 SDK 示例 sle_speed_server_adv.h ，不要在本文件另造一组宏；
 *       sle_parse_announce_data 按这里的常量匹配段类型。
 */
typedef enum {
    SLE_ADV_DATA_TYPE_DISCOVERY_LEVEL = 0x01,                         /*!< 发现等级 */
    SLE_ADV_DATA_TYPE_ACCESS_MODE = 0x02,                             /*!< 接入层能力 */
    SLE_ADV_DATA_TYPE_SERVICE_DATA_16BIT_UUID = 0x03,                 /*!< 标准服务数据信息 */
    SLE_ADV_DATA_TYPE_SERVICE_DATA_128BIT_UUID = 0x04,                /*!< 自定义服务数据信息 */
    SLE_ADV_DATA_TYPE_COMPLETE_LIST_OF_16BIT_SERVICE_UUIDS = 0x05,    /*!< 完整标准服务标识列表 */
    SLE_ADV_DATA_TYPE_COMPLETE_LIST_OF_128BIT_SERVICE_UUIDS = 0x06,   /*!< 完整自定义服务标识列表 */
    SLE_ADV_DATA_TYPE_INCOMPLETE_LIST_OF_16BIT_SERVICE_UUIDS = 0x07,  /*!< 部分标准服务标识列表 */
    SLE_ADV_DATA_TYPE_INCOMPLETE_LIST_OF_128BIT_SERVICE_UUIDS = 0x08, /*!< 部分自定义服务标识列表 */
    SLE_ADV_DATA_TYPE_SERVICE_STRUCTURE_HASH_VALUE = 0x09,            /*!< 服务结构散列值 */
    SLE_ADV_DATA_TYPE_SHORTENED_LOCAL_NAME = 0x0A,                    /*!< 设备缩写本地名称 */
    SLE_ADV_DATA_TYPE_COMPLETE_LOCAL_NAME = 0x0B,                     /*!< 设备完整本地名称 */
    SLE_ADV_DATA_TYPE_TX_POWER_LEVEL = 0x0C,                          /*!< 广播发送功率 */
    SLE_ADV_DATA_TYPE_SLB_COMMUNICATION_DOMAIN = 0x0D,                /*!< SLB通信域域名 */
    SLE_ADV_DATA_TYPE_SLB_MEDIA_ACCESS_LAYER_ID = 0x0E,               /*!< SLB媒体接入层标识 */
    SLE_ADV_DATA_TYPE_EXTENDED = 0xFE,                                /*!< 数据类型扩展 */
    SLE_ADV_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA = 0xFF               /*!< 厂商自定义信息 */
} sle_adv_data_type;

/**
 * @brief 厂商自定义数据（广播 0xFF 段）内部的 TLV 类型
 * @note 0xFF 段的 value 本身又是一串 TLV，格式与外层广播相同：[类型][长度][值...]。
 *       T=0x01 厂商代码（约定值只有 1 字节，写入 ctx->vendor_code），
 *       T=0x02 芯片类型（值对应 chip_type_t 编号，写入 ctx->type）。
 *       两种字段顺序不固定，解析时整段遍历。服务端新增字段往后追加类型值，
 *       不要改动已有的 0x01 / 0x02。
 */
typedef enum {
    SLE_MFG_DATA_TYPE_VENDOR_CODE = 0x01, /* 厂商代码，1 字节 */
    SLE_MFG_DATA_TYPE_CHIP_TYPE = 0x02,   /* 芯片类型，值对应 chip_type_t 编号 */
} sle_mfg_data_type_t;

/**
 * @brief 对端芯片类型
 * @note 编号来自广播厂商自定义数据（0xFF 段）内部 TLV 的芯片类型项（T=0x02）的值首字节，
 *       解析见 sle_parse_manufacturer_data；不是 0xFF 段的第一个字节。
 *       UNKNOWN=0 表示"没解析到或编号非法"，WS63E 是当前编号上界。
 *       服务端广播里放的编号必须与本枚举一一对应，新增型号只能往后追加，
 *       不要插在中间改动已有编号，否则旧设备会被识别成别的型号。
 */
typedef enum {
    UNKNOWN,
    BS20,
    BS20C,
    BS20H,
    BS21,
    BS21A,
    BS21E,
    BS22,
    BS25,
    BS26,
    BS27A,
    WS53,
    WS63,
    WS63E,
} chip_type_t;

/**
 * @brief 连接槽位的状态机，同时兼作槽位占用判据
 * @note 占用与否完全由本状态决定：只要不是 CONN_STATE_DISCONNECTED 就算占用，
 *       conn_find_free_slot / conn_find_by_id / conn_find_by_addr 都按 conn_slot_in_use() 过滤。
 *       CONN_STATE_DISCONNECTED 必须为 0：g_conn_table 是静态全 0 初始化的，
 *       释放槽位用的 memset 清零也依赖 0 == 已断开，槽位才能立刻变成空闲。
 *       正常流转：WILL_CONNECT（扫描预分配）→ CONNECTING（已发连接请求）→ CONNECTED（收到回调）
 *       → WILL_DISCONNECT（准备断链）→ DISCONNECTING（已发断链请求）→ DISCONNECTED（回调到达、回收）。
 *       当前工程没有主动断链路径，所以 WILL_DISCONNECT / DISCONNECTING 两个状态暂未用到，
 *       仅定义备用；连接失败时直接从 WILL_CONNECT / CONNECTING 回到 DISCONNECTED。
 */
typedef enum {
    CONN_STATE_DISCONNECTED = 0, /* 已断开：槽位空闲，可被重新分配 */
    CONN_STATE_WILL_CONNECT,     /* 将要连接：扫描到设备、预分配槽位，即将发起连接 */
    CONN_STATE_CONNECTING,       /* 正在连接：已调用 sle_connect_remote_device */
    CONN_STATE_CONNECTED,        /* 已连接：收到 CONNECTED 回调，conn_id 有效 */
    CONN_STATE_WILL_DISCONNECT,  /* 将要断开：准备调用 sle_disconnect_remote_device */
    CONN_STATE_DISCONNECTING,    /* 正在断开：已发出断链请求，等待 DISCONNECTED 回调 */
} conn_state_t;

/**
 * @brief 单台远端设备在连接表中的上下文，一个槽位对应一台设备
 * @note 槽位生命周期：扫描回调按 addr 预分配（conn_state=WILL_CONNECT，conn_id=INVALID）
 *       → 发起连接置 CONNECTING → CONNECTED 补真实 conn_id 并置 CONNECTED
 *       → DISCONNECTED 回调 memset 清零（conn_state 归 0 即 DISCONNECTED）回收。
 *       广播里的 type / name 只有扫描阶段可见，所以必须先存进上下文供连接后使用。
 *       data_parsed 标记广播是否已解析：置位后同一槽位不再重复解析（同一设备每次广播内容一致），
 *       槽位 memset 回收或被 conn_alloc_by_addr 重新初始化时一并清 0，新设备照常解析。
 */
typedef struct {
    sle_addr_t addr;         /*!< 设备地址（地址类型 + 6 字节 MAC），比较时按整个结构比较 */
    uint16_t conn_id;        /*!< 协议栈分配的连接句柄；未建链时为 CONN_ID_INVALID */
    uint16_t ssap_handle;    /*!< 预留：SSAP 服务发现句柄，当前未使用 */
    conn_state_t conn_state; /*!< 连接状态，兼作槽位占用判据（见 conn_slot_in_use） */
    chip_type_t type;        /*!< 芯片类型，由 0xFF 段内层 TLV 的 T=0x02 解析，未识别为 UNKNOWN */
    uint8_t vendor_code;     /*!< 厂商代码，由 0xFF 段内层 TLV 的 T=0x01 解析，约定只有 1 字节 */
    bool data_parsed;        /*!< 广播数据是否已解析过：true 后不再重复调用 sle_parse_announce_data */
    char name[32];           /*!< 广播设备名，来自 0x0A/0x0B 段，最多 31 字符 + 结束符 */
} conn_ctx_t;

/**
 * @brief 判断槽位是否被占用
 * @param ctx 设备上下文，允许为 NULL
 * @return true 表示处于非"已断开"状态（占用）；false 表示空闲、可回收；ctx 为 NULL 时也返回 false
 * @note 占用与否只由 conn_state 推导，不需要额外的布尔标志，避免两处状态不同步。
 *       ctx 为 NULL 视为"无效/未占用"：查表时不会误命中，找空槽时也不会把无效槽位当占用。
 */
static bool conn_slot_in_use(const conn_ctx_t *ctx)
{
    if (NULL == ctx) {
        return false;
    }
    return (ctx->conn_state != CONN_STATE_DISCONNECTED);
}

/** 本地连接表容量（槽位数），只限制本程序能同时跟踪的设备数，不是协议栈的连接数上限。
 *  需要接更多设备时调大此值即可；表满时新扫到的设备会被丢弃，见 sle_seek_result_cb。 */
#define MAX_CONN 8

/** "扫描到、尚未建链"的占位 conn_id。
 *  协议栈给真实连接分配的 conn_id 远小于该值，因此：
 *  1) 预分配槽位不会被 conn_find_by_id() 误命中（若用 0，会和第一路连接撞上）；
 *  2) DISCONNECTED 回调据此识别"没建起来就断"的预分配槽位并回收。 */
#define CONN_ID_INVALID 0xFFFFU

/** 全局连接表：静态分配 MAX_CONN 个槽位，conn_state 为 DISCONNECTED 即空闲。
 *  全 0 初始化保证初始状态都是"已断开"；分配统一走 conn_alloc_by_addr（内含地址判重），
 *  回收在连接失败分支和 DISCONNECTED 回调里清零（conn_state 归 0 即变为空闲）。 */
static conn_ctx_t g_conn_table[MAX_CONN] = {0};

/**
 * @brief 在连接表中找一个空闲槽位（conn_state 为 DISCONNECTED）
 * @return 空闲槽位下标 [0, MAX_CONN)；表满返回 -1
 * @note 只看 conn_state，不看 conn_id。回收槽位必须把 conn_state 清回 DISCONNECTED
 *       （当前实现是 memset 整个 ctx），否则槽位永不复用，最终表满导致新设备连不上。
 *       一般由 conn_alloc_by_addr 调用，外部不要直接拿去登记设备——会绕过地址判重。
 */
static int conn_find_free_slot(void)
{
    for (int i = 0; i < MAX_CONN; i++) {
        if (!conn_slot_in_use(&g_conn_table[i])) {
            return i;
        }
    }
    return -1; /* 连接数已满 */
}

/**
 * @brief 按连接句柄 conn_id 查找设备上下文
 * @param conn_id 协议栈分配的连接句柄，来自连接状态 / SSAP 等回调
 * @return 命中的槽位指针；未找到返回 NULL
 * @note 只查占用槽位（conn_state != DISCONNECTED）；conn_id 为 CONN_ID_INVALID 的预分配槽位
 *       永远不会被命中，连接建立前的回调要按地址用 conn_find_by_addr 定位。
 *       conn_id 是连接期间识别设备最可靠的键，回调里优先用它，不要用"最后发现的地址"
 *       之类的全局单例（多连接下会被覆盖）。
 */
static conn_ctx_t *conn_find_by_id(uint16_t conn_id)
{
    for (int i = 0; i < MAX_CONN; i++) {
        if (conn_slot_in_use(&g_conn_table[i]) && g_conn_table[i].conn_id == conn_id) {
            return &g_conn_table[i];
        }
    }
    return NULL;
}

/**
 * @brief 按设备地址查找设备上下文
 * @param addr 设备地址，来自扫描回调或连接回调
 * @return 命中的槽位指针；未找到返回 NULL
 * @note 只查占用槽位（conn_state != DISCONNECTED），比较整个 sle_addr_t（地址类型 + 6 字节 MAC），
 *       不只是 MAC。用途：conn_alloc_by_addr 里做地址判重（一个地址只占一个槽）、
 *       CONNECTED 找回预分配槽位、DISCONNECTED 兜底定位。
 *       限制：两台设备地址相同（如都未烧 MAC、默认全 0）时无法区分，只返回第一个匹配，
 *       这种场景只能靠 conn_id 区分（见 conn_find_by_id）。
 */
static conn_ctx_t *conn_find_by_addr(const sle_addr_t *addr)
{
    for (int i = 0; i < MAX_CONN; i++) {
        if (conn_slot_in_use(&g_conn_table[i]) && memcmp(&g_conn_table[i].addr, addr, sizeof(sle_addr_t)) == 0) {
            return &g_conn_table[i];
        }
    }
    return NULL;
}

/**
 * @brief 按地址取得该设备在连接表中的唯一槽位：已登记则复用，未登记才新分配
 * @param addr 设备地址，来自 seek_result_data->addr 或连接回调
 * @return 该地址对应的槽位；仅当"未登记且表满"时返回 NULL
 * @note 本函数自身保证"一个地址只占一个槽位"：先判重，命中直接返回，绝不再占新槽。
 *       重复占槽会撑满连接表，且断开时只能回收其中一个，剩下的 conn_state 永远非
 *       DISCONNECTED，成为释放不掉的僵尸槽位。⚠ 复用时不重置任何字段：该槽位可能正在
 *       连接或已连接，重置 conn_id / conn_state 会打断现有连接，type / name 也会丢失；
 *       只有新建槽位才做初始化（conn_state = WILL_CONNECT）。
 *       调用方 seek_result_cb 不再自己判重，全靠本函数合并同地址的重复上报，所以本函数
 *       必须保持"命中即复用、绝不新占槽"的语义，否则一个地址会占满多个槽。
 *       释放点：seek_result_cb 连接失败分支（仅 conn_id 仍为占位值时）、DISCONNECTED 回调。
 *       即使某个槽位漏释放，也不会再把设备挡住：seek_result_cb 每次上报都会重新发起连接。
 */
static conn_ctx_t *conn_alloc_by_addr(const sle_addr_t *addr)
{
    /* 已登记 → 复用，不占新槽、不重置字段 */
    conn_ctx_t *existing = conn_find_by_addr(addr);
    if (NULL != existing) {
        return existing;
    }

    int slot = conn_find_free_slot();
    if (slot < 0) {
        return NULL; /* 未登记且连接表已满 */
    }

    conn_ctx_t *ctx = &g_conn_table[slot];
    memcpy_s(&ctx->addr, sizeof(sle_addr_t), addr, sizeof(sle_addr_t));
    ctx->conn_id = CONN_ID_INVALID;            /* 占位：真实 conn_id 在 CONNECTED 回调里补 */
    ctx->conn_state = CONN_STATE_WILL_CONNECT; /* 待发起连接，槽位自此置为占用 */
    /* 广播解析字段先清空，避免槽位未走 memset 就被复用时残留上一台设备的数据 */
    ctx->type = UNKNOWN;
    ctx->vendor_code = 0;
    ctx->data_parsed = false;
    memset_s(ctx->name, sizeof(ctx->name), 0, sizeof(ctx->name));
    return ctx;
}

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
}

/**
 * @brief 解析 0xFF 厂商自定义段（它的 value 又是一层 TLV），把厂商代码和芯片类型写进 ctx
 * @param ctx 目标设备上下文
 * @param data 0xFF 段的 value 起始地址，即外层 TLV 的 value 指针
 * @param len 该 value 的字节数，即外层 TLV 的 L
 * @note 内层格式与外层一致：[类型][长度][值...]，长度只算值的字节数，遍历时逐步防越界。
 *       认两种字段：
 *       - SLE_MFG_DATA_TYPE_VENDOR_CODE(0x01) 厂商代码：约定只有 1 字节，取值的首字节写入
 *         ctx->vendor_code（L 大于 1 也只取首字节，多余字节忽略）；
 *       - SLE_MFG_DATA_TYPE_CHIP_TYPE(0x02) 芯片类型：取首字节作为 chip_type_t 编号，
 *         且 <= WS63E 才接受。
 *       两种字段顺序不固定，所以整段都要遍历完，不能命中一个就提前返回；
 *       但每种字段只取第一次出现的值，重复出现以先到的为准。
 *       任意一步越界就停止，不影响已经解析出的结果。
 */
static void sle_parse_manufacturer_data(conn_ctx_t *ctx, const uint8_t *data, uint8_t len)
{
    uint8_t idx = 0;
    while (idx + 2 <= len) {
        uint8_t type = data[idx];
        uint8_t field_len = data[idx + 1];
        uint16_t next = idx + 2 + field_len;
        if (next > len) {
            break; /* 值长度越界，停止解析 */
        }

        if (field_len >= 1) {
            uint8_t code = data[idx + 2]; /* 两种字段都只取首字节 */
            if (SLE_MFG_DATA_TYPE_VENDOR_CODE == type) {
                ctx->vendor_code = code; /* 厂商代码约定 1 字节 */
            } else if (SLE_MFG_DATA_TYPE_CHIP_TYPE == type && code <= WS63E) {
                ctx->type = (chip_type_t)code;
            }
        }

        idx = (uint8_t)next;
    }
}

/**
 * @brief 解析广播（announce）数据，把芯片类型、设备名等写进该设备的连接上下文
 * @param ctx 目标设备上下文，由 conn_alloc_by_addr 预分配；为 NULL 时直接返回
 * @param data 广播数据起始地址，取自 seek_result_data->data
 * @param len 广播数据长度，取自 seek_result_data->data_length
 * @note 格式是 TLV：每段为 [类型][长度][值...]，长度只算"值"的字节数，整段占 2+长度 个字节。
 *       依据是 SDK 示例 sle_speed_server 源码里的结构说明（唯一按规范写的一个）：
 *         src/application/samples/bt/sle/sle_speed_server/src/sle_speed_server_adv.c
 *         | AD Type(1) | Length(1) | AD Data(n) |
 *       同文件的 g_sle_announce_data / g_sle_scan_rsp_data 就是照这个硬编码的，可当标准样本：
 *         announce : 01 01 01 05 02 0B 06
 *                    → (T=01 发现等级, L=01, V=01)  (T=05 16bit UUID 列表, L=02, V=0B 06)
 *         scan rsp : 0C 01 14 | 0B 10 "sle_speed_server"
 *                    → (T=0C 发射功率, L=01, V=14)  (T=0B 设备名, L=10, V=16 字节名字)
 *       ⚠ 其他示例别当参照：sle_uart / sle_hello / sle_sensor_report / sle_device_config /
 *         sle_fragmentation / sle_rssi_ranging / sle_phy_mcs_switch 这些的结构体字段顺序写成了
 *         {length,type,value}，且 .length 取 sizeof(struct)-1（把类型字节也算进长度），
 *         实际吐出的是 [长度][类型][值] 且长度多 1，与该规范不符；
 *         bearpi h2821e 那批顺序换成了 {type,length,value}，但长度同样多 1。
 *         客户端只按上面的规范解析，遇到这种包会段错位但不会越界，属于对端示例的 bug。
 *       长度 0 表示该段只有类型没有值，照常前进 2 字节即可，不能当作结束标志。
 *       0xFF 厂商段的 value 是嵌套的一层 TLV（0x01=厂商代码、0x02=芯片类型），
 *       交给 sle_parse_manufacturer_data 解析，别在这里把它当普通字节流。
 *       设备名来自 0x0B/0x0A 段，超长截断到 ctx->name 缓冲区内。
 *       认不出的类型直接跳过，所以本函数对"少字段/多字段"的广播都安全。
 *       必须在连接前调用：广播数据只有扫描阶段拿得到，连接后不再上报。
 */
static void sle_parse_announce_data(conn_ctx_t *ctx, const uint8_t *data, uint8_t len)
{
    /* 没有上下文，或连一个 TLV 头（类型+长度）都放不下 */
    if (NULL == ctx || NULL == data || len < 2) {
        return;
    }

    uint8_t idx = 0;
    while (idx + 2 <= len) {
        uint8_t ad_type = data[idx];    /* T：字段类型 */
        uint8_t ad_len = data[idx + 1]; /* L：后面"值"的字节数 */
        uint16_t next = idx + 2 + ad_len;
        if (next > len) {
            break; /* 值长度越界，数据被截断，停止解析 */
        }

        const uint8_t *value = &data[idx + 2];

        switch (ad_type) {
            case SLE_ADV_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA:
                /* 厂商段的值是另一层 TLV，交给专用函数解析 */
                sle_parse_manufacturer_data(ctx, value, ad_len);
                break;

            case SLE_ADV_DATA_TYPE_COMPLETE_LOCAL_NAME:
            case SLE_ADV_DATA_TYPE_SHORTENED_LOCAL_NAME:
                /* 设备名：先清空再拷，保证截断后不会残留上一次更长的名字 */
                if (ad_len > 0) {
                    const uint8_t name_max = sizeof(ctx->name) - 1; /* 31，留一个字节给结束符 */
                    uint8_t copy_len = ad_len < name_max ? ad_len : name_max;
                    memset_s(ctx->name, sizeof(ctx->name), 0, sizeof(ctx->name));
                    memcpy_s(ctx->name, sizeof(ctx->name), value, copy_len);
                }
                break;

            default:
                break; /* 其它类型（发现等级、接入模式等）本工程暂不关心 */
        }

        idx = (uint8_t)next;
    }
}

/**
 * @brief 扫描结果回调，注册在 g_seek_cbk.seek_result_cb，每收到一包广播/扫描响应调用一次
 * @param seek_result_data 扫描结果：对端地址、RSSI、广播数据等
 * @note 运行于 SLE service 线程，不能阻塞；本函数内不做任何重活，只解析+发连接请求。
 *       处理顺序：打印 → 取/建槽位 → 解析广播写入槽位 → 发起连接。
 *       这里不做"已登记就跳过"的判重：同一设备每秒会被上报多次，重复的地址由
 *       conn_alloc_by_addr 合并到同一个槽位（一个地址只占一个槽），因此每次上报都会
 *       重新解析一次广播并重发一次连接请求——
 *         · 已连接（conn_id 有效）的槽位：协议栈会拒绝重复连接，槽位不受影响；
 *         · 预分配后从未建链的槽位：重发的请求正好让它有机会连上，协议栈"异步失败不回调"
 *           时也不会把设备永久挡在门外。
 *       槽位在扫描阶段就分配，是因为广播数据只在这里拿得到；CONNECTED 回调只负责补 conn_id。
 *       广播只在槽位第一次解析时才解析（ctx->data_parsed），重复上报不会重复解析。
 *       "有多少连多少"：不设连接数量上限，只受连接表 MAX_CONN 约束，表满则丢弃新设备。
 */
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

    /* 不在这里判重：同一地址由 conn_alloc_by_addr 合并为一个槽位，重复上报只是重发连接请求。
     * 已连接的槽位重发会被协议栈拒绝（conn_id 有效时下面不清槽），从未建链的槽位则借此重试。 */
    conn_ctx_t *ctx = conn_alloc_by_addr(&seek_result_data->addr);
    if (NULL == ctx) {
        /* 连接表满了，无法登记新设备，直接丢弃该广播 */
        SLE_CLIENT_LOG("connection table full, drop %02X:%02X:%02X:%02X:%02X:%02X\r\n",
                       (unsigned int)seek_result_data->addr.addr[0], (unsigned int)seek_result_data->addr.addr[1],
                       (unsigned int)seek_result_data->addr.addr[2], (unsigned int)seek_result_data->addr.addr[3],
                       (unsigned int)seek_result_data->addr.addr[4], (unsigned int)seek_result_data->addr.addr[5]);
        return;
    }

    /* 广播数据只有扫描阶段能拿到，连接后不再上报，所以在这里就解析并写入该设备的上下文。
     * 同一设备每秒会上报多次且内容一致，解析一次即可：调用过就把 data_parsed 置位，
     * 后续上报不再重复解析（这一包没解析出 type 也不再重试，视为该设备的广播里就没有该字段）。
     * 只有槽位回收后重建（memset / conn_alloc_by_addr 初始化）才会清回 false，重新解析。 */
    if (!ctx->data_parsed) {
        sle_parse_announce_data(ctx, seek_result_data->data, seek_result_data->data_length);
        ctx->data_parsed = true;
    }

    SLE_CLIENT_LOG("found %02X:%02X:%02X:%02X:%02X:%02X, type=%d, name=%s, conn_id=%u\r\n",
                   (unsigned int)seek_result_data->addr.addr[0], (unsigned int)seek_result_data->addr.addr[1],
                   (unsigned int)seek_result_data->addr.addr[2], (unsigned int)seek_result_data->addr.addr[3],
                   (unsigned int)seek_result_data->addr.addr[4], (unsigned int)seek_result_data->addr.addr[5],
                   (int)ctx->type, ctx->name, (unsigned int)ctx->conn_id);

    /* 直接发起连接：不再调用 sle_remove_paired_remote_device()。
     * 该接口是异步的（要操作 NV 并回调 sle_pair_remove_cb），紧跟着发 connect 会和它抢
     * 协议栈连接/配对状态机；多设备连续上报时实测只有第一台连上，其余卡在 connecting，
     * 并触发应用核看门狗复位。当前方案不配对，不会产生新的 link_key，无需清旧配对。 */
    errcode_t ret = sle_connect_remote_device(&ctx->addr);
    if (ERRCODE_SLE_SUCCESS == ret) {
        /* 已连接的槽位不要被降级回 CONNECTING：conn_id 有效说明连接已建立，
         * 重发的请求只会走 CONNECTED 回调再确认一次，状态保持不变即可 */
        if (CONN_ID_INVALID == ctx->conn_id) {
            ctx->conn_state = CONN_STATE_CONNECTING; /* 连接请求已发出，等 CONNECTED 回调 */
        }
        return;
    }

    /* 失败按 conn_id 分两种，都不刷无意义的日志：
     *   conn_id 有效 → 槽位已经建过链，每次广播都重发连接请求，协议栈拒绝是正常现象，
     *                  不动槽位也不打印，否则已连接的设备会每秒刷一条失败日志。
     *   conn_id 仍是占位值 → 从来没连上过，释放槽位，下一次上报会重新登记再连（自愈）。 */
    if (CONN_ID_INVALID != ctx->conn_id) {
        return;
    }

    SLE_CLIENT_LOG("connect to %02X:%02X:%02X:%02X:%02X:%02X failed, ret=0x%x\r\n",
                   (unsigned int)seek_result_data->addr.addr[0], (unsigned int)seek_result_data->addr.addr[1],
                   (unsigned int)seek_result_data->addr.addr[2], (unsigned int)seek_result_data->addr.addr[3],
                   (unsigned int)seek_result_data->addr.addr[4], (unsigned int)seek_result_data->addr.addr[5],
                   (unsigned int)ret);
    memset_s(ctx, sizeof(conn_ctx_t), 0, sizeof(conn_ctx_t)); /* conn_state 归 0 = 已断开，槽位回收 */
}

/**
 * @brief 连接状态变化回调，协议栈在连接建立/断开时异步回调
 * @param conn_id 连接句柄，由协议栈分配；连接未真正建立前的失败回调里可能不是有效值
 * @param addr 对端设备地址（type + 6 字节 MAC）
 * @param conn_state 连接状态，见 sle_acb_state_t（本工程只处理 CONNECTED / DISCONNECTED）
 * @param pair_state 当前配对状态，见 sle_pair_state_t；CONNECTED 时为 SLE_PAIR_NONE 才需要发起配对
 * @param disc_reason 断链原因，见 sle_disc_reason_t（0x10 远端断、0x11 本端断等）
 * @note CONNECTED 分支：
 *       1) conn_alloc_by_addr 按 addr 取/建槽位（复用扫描阶段预分配的，保留已解析的 type/name），
 *          补上真实 conn_id、置 CONN_STATE_CONNECTED；表满则断开拒绝。
 *       2) 仅当 pair_state == SLE_PAIR_NONE 时才决定后续：WS63 走配对（MTU 交换放在
 *          pair_complete_cb 成功后），其它芯片直接发 MTU 交换，不配对。
 *       ⚠ 隐患：conn_alloc_by_addr 按 addr 判重，若两台设备地址相同（如都未烧 MAC、全 0），
 *         会复用同一槽位并覆盖 conn_id，使先建立的那条连接失去上下文。这是地址判重的固有局限。
 *       DISCONNECTED 分支：优先按 conn_id 找回槽位（已建链的正常路径）；找不到时退化为按 addr 找
 *       "conn_id 仍为占位值"的待连接槽位（连接没建成就失败的情形），只清这种槽位，避免误清
 *       一条已建立但 conn_id 暂不匹配的连接。找到后 memset 清零，conn_state 归 0 即回到空闲。
 *       回调运行于 SLE service 线程，不能阻塞或长时间等待。
 */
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

    conn_ctx_t *ctx = NULL;

    switch (conn_state) {
        case SLE_ACB_STATE_CONNECTED: {
            /* conn_alloc_by_addr 内部按 addr 判重：扫描阶段预分配的槽位直接复用（保留
             * 已解析的 type / name），只补 conn_id；非扫描路径发起的连接才现场占新槽。
             * 表满则拒绝，否则这条连接在本地没有上下文，后续断开时无从回收。 */
            bool pre_alloc = (NULL != conn_find_by_addr(addr));
            ctx = conn_alloc_by_addr(addr);
            if (NULL == ctx) {
                SLE_CLIENT_LOG("connection table full, reject new connection");
                sle_disconnect_remote_device(addr);
                return;
            }
            ctx->conn_id = conn_id;
            ctx->conn_state = CONN_STATE_CONNECTED; /* 连接建立完成 */
            SLE_CLIENT_LOG("conn_id=%u connected%s, addr=%02X:%02X:%02X:%02X:%02X:%02X, type=%d", (unsigned int)conn_id,
                           pre_alloc ? "" : " (no pre-allocated slot)", (unsigned int)addr->addr[0],
                           (unsigned int)addr->addr[1], (unsigned int)addr->addr[2], (unsigned int)addr->addr[3],
                           (unsigned int)addr->addr[4], (unsigned int)addr->addr[5], (int)ctx->type);

            if (SLE_PAIR_NONE == pair_state) {
                if (WS63 == ctx->type) {
                    /* WS63 服务端：先配对，MTU 交换放到 pair_complete_cb 里做（配对成功后才发） */
                    sle_pair_remote_device(addr);
                } else {
                    /* 其它芯片（BS21E 等）：不配对，直接发起 MTU 交换。
                     * UNKNOWN 也走这里——广播里没解析出类型时不能让连接卡住 */
                    ssap_exchange_info_t info = {0};
                    info.mtu_size = 1500;
                    info.version = 1;
                    ssapc_exchange_info_req(g_client_id, conn_id, &info);
                }
            }
        } break;
        case SLE_ACB_STATE_DISCONNECTED:
            /* 优先按 conn_id 找槽位（已建立过连接的正常路径） */
            ctx = conn_find_by_id(conn_id);
            if (NULL == ctx) {
                /* 连接还没建起来就失败时，可能拿不到有效 conn_id，退化为按地址找"待连接"槽位。
                 * 只释放 conn_id 仍为占位值的槽位，避免误清一条已建立的连接 */
                ctx = conn_find_by_addr(addr);
                if (NULL != ctx && CONN_ID_INVALID != ctx->conn_id) {
                    ctx = NULL;
                }
            }
            if (NULL != ctx) {
                SLE_CLIENT_LOG("conn_id=%u disconnected, disc_reason=%d, addr=%02X:%02X:%02X:%02X:%02X:%02X",
                               (unsigned int)conn_id, (int)disc_reason, (unsigned int)addr->addr[0],
                               (unsigned int)addr->addr[1], (unsigned int)addr->addr[2], (unsigned int)addr->addr[3],
                               (unsigned int)addr->addr[4], (unsigned int)addr->addr[5]);
                /* conn_state 归 0 = CONN_STATE_DISCONNECTED，槽位回到空闲可被重新分配 */
                memset_s(ctx, sizeof(conn_ctx_t), 0, sizeof(conn_ctx_t));
            }
            break;
        default:
            break;
    }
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

/**
 * @brief 认证完成回调，sle_pair_remote_device() 触发的配对流程中由协议栈回调
 * @param conn_id 连接句柄
 * @param addr 对端设备地址，认证失败时用它删除残留绑定
 * @param status 认证结果，ERRCODE_SLE_SUCCESS 表示认证成功
 * @param evt 认证事件，含本次协商出的 link_key、加密算法、is_bond（是否需要绑定）等
 * @note 与 pair_complete_cb 是同一次 sle_pair_remote_device() 调用的两个结果回调，
 *       本函数报认证阶段结果。SDK 文档明确"只有认证成功后才能把连接标记为安全可用"，
 *       所以判断连接是否可信应以本回调的 status 为准，而不是 pair_complete_cb。
 *       evt 指针由协议栈申请/释放，不可自行释放；回调运行于 SLE service 线程，不能阻塞。
 *       实际触发场景：CONNECTED 分支只有 WS63 服务端会发起配对，故本回调只对 WS63 触发；
 *       BS21E 等其它芯片不配对，不会有本回调。
 */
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

/**
 * @brief 配对完成回调，由 sle_pair_remote_device() 发起配对后，协议栈在配对流程结束时异步回调
 * @param conn_id 连接句柄，用于在连接表（g_conn_table）中定位是本机哪一路连接完成的配对
 * @param addr 对端设备地址（type + 6 字节 MAC），配对失败时用它删除残留绑定
 * @param status 配对结果，ERRCODE_SLE_SUCCESS(0) 为成功；0x8000600D 表示两端 link_key 不一致
 * @note 触发关系：调用一次 sle_pair_remote_device() 后，协议栈内部完成配对与认证两个阶段，
 *       分别回调 pair_complete_cb（本函数，报配对阶段结果）和 auth_complete_cb（报认证阶段结果，
 *       并带 link_key / is_bond）。两者都由同一次配对请求触发，不是各自独立的两条链路。
 *       SDK 文档 docs/zh-CN/samples/connectivity/sle/security/just-works-pairing.md 明确：
 *       "双方通过认证完成回调判断结果，只有认证成功后才能把连接标记为安全可用"。
 *       所以真正判断"是否安全可用"要看 auth_complete_cb 的结果，本回调只能反映配对阶段。
 *       回调运行于 SLE service 线程，不能阻塞或长时间等待。
 *       失败时删除配对是为了清掉"半成品"绑定：若一端写入了 link_key、另一端没写成，
 *       下次连接会因 key 不一致反复报 0x8000600D → 0x1B 配对失败断链。
 *       实际触发场景：CONNECTED 分支按 ctx->type 判定，只有 WS63 才调 sle_pair_remote_device()，
 *       所以本回调只对 WS63 服务端触发；其它芯片（BS21E 等）不配对、直接在 CONNECTED 分支发
 *       MTU 交换，不会走到这里。也就是下面的 MTU 交换只服务 WS63 这一路，成功后才发。
 */
static void sle_pair_complete_cb(uint16_t conn_id, const sle_addr_t *addr, errcode_t status)
{
    SLE_CLIENT_LOG("sle_pair_complete_cb: conn_id=%u, addr_type=%u, addr=%02X:%02X:%02X:%02X:%02X:%02X, status=0x%02X",
                   (unsigned int)conn_id, (unsigned int)addr->type, (unsigned int)addr->addr[0],
                   (unsigned int)addr->addr[1], (unsigned int)addr->addr[2], (unsigned int)addr->addr[3],
                   (unsigned int)addr->addr[4], (unsigned int)addr->addr[5], (unsigned int)status);

    /* 配对失败：删掉可能残留的绑定信息，避免下次连接因 link_key 不一致而反复断链，本次不再做任何事 */
    if (ERRCODE_SLE_SUCCESS != status) {
        sle_remove_paired_remote_device(addr);
        return;
    }

    ssap_exchange_info_t info = {0};
    info.mtu_size = 1500;
    info.version = 1;

    /* 发起 MTU 交换（异步，结果不回调到本函数），最终生效的是两端都支持的较小值 */
    ssapc_exchange_info_req(g_client_id, conn_id, &info);
}

/**
 * @brief 取消配对（删除绑定）完成的回调，由 sle_remove_paired_remote_device() 异步触发
 * @param addr 被删除配对的设备地址
 * @param status 删除结果，ERRCODE_SLE_SUCCESS 表示成功
 * @note 本回调运行于 SLE service 线程，不能阻塞或长时间等待；addr 指针由协议栈申请/释放，不可自行释放。
 *       与连接回调是两条独立链路：删除配对不等于断链，也不代表设备被移除——
 *       只是清掉了 NV 里的绑定信息（link_key 等），下次连接需要重新配对。
 *       本工程两处调用 sle_remove_paired_remote_device（auth / pair 失败时清坏 key）
 *       最终都会回到这里；连接前不再调用它（异步 remove 会与 connect 抢状态机）。
 *       本回调只打日志：配对状态由协议栈维护，需要时用 sle_get_pair_state(addr, &state) 查询
 *       （同步返回，取值为 sle_pair_state_t 的 NONE / PAIRING / PAIRED）。
 */
static void sle_pair_remove_cb(const sle_addr_t *addr, errcode_t status)
{
    SLE_CLIENT_LOG("sle_pair_remove_cb: addr_type=%u, addr=%02X:%02X:%02X:%02X:%02X:%02X, status=0x%02X",
                   (unsigned int)addr->type, (unsigned int)addr->addr[0], (unsigned int)addr->addr[1],
                   (unsigned int)addr->addr[2], (unsigned int)addr->addr[3], (unsigned int)addr->addr[4],
                   (unsigned int)addr->addr[5], (unsigned int)status);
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
    g_connect_cbk.pair_remove_cb = sle_pair_remove_cb;
    g_connect_cbk.read_rssi_cb = sle_read_rssi_cb;
    g_connect_cbk.low_latency_cb = sle_low_latency_cb;
    g_connect_cbk.set_phy_cb = sle_set_phy_cb;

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
