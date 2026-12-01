#include <app_init.h>
#include <common_def.h>
#include <sle_device_discovery.h>
#include <sle_errcode.h>
#include <soc_osal.h>

#define SLE_CLIENT_LOG(fmt, ...) osal_printk("[sle client] " fmt "\r\n", ##__VA_ARGS__)

static sle_announce_seek_callbacks_t g_seek_cbk = {0};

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

static int sle_client_init(void *data)
{
    unused(data);

    osal_msleep(1000);

    g_seek_cbk.sle_enable_cb = sle_enable_cb;
    g_seek_cbk.sle_disable_cb = sle_disable_cb;
    g_seek_cbk.seek_enable_cb = sle_start_seek_cb;
    g_seek_cbk.seek_disable_cb = sle_seek_disable_cb;
    g_seek_cbk.seek_result_cb = sle_seek_result_cb;
    sle_announce_seek_register_callbacks(&g_seek_cbk);

    errcode_t err = enable_sle();

    if (ERRCODE_SUCC == err) {
        SLE_CLIENT_LOG("enable_sle() success");
    } else {
        SLE_CLIENT_LOG("enable_sle() failed, errcode:0x%02X", err);
    }

    return err;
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
