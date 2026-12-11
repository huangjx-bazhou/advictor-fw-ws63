#ifndef SLE_SSAPC_H
#define SLE_SSAPC_H

/**
 * @brief 注册 SSAP 客户端的全部回调
 * @note 内部完成回调表填充与 ssapc_register_callbacks()，由 sle_client_init 在 enable_sle() 之前调用一次。
 *       回调本身只打日志，不修改连接上下文。
 */
void sle_ssapc_callbacks_register(void);

/** SSAP 客户端 ID，由 sle_client.c 在 ssapc_register_client() 成功后回填，
 *  本文件的 write/read 请求必须用它，不能照抄样例的 0 */
extern uint8_t g_client_id;

#endif
