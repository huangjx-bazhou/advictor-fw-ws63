#include "common_def.h"
#include "soc_osal.h"
#include "app_init.h"

#define SLE_CLIENT_LOG(fmt, ...) osal_printk("[sle client] " fmt "\r\n", ##__VA_ARGS__)

static int sle_client_init(void)
{
    osal_msleep(1000); /* sleep 1000ms */
    SLE_CLIENT_LOG("init running");
    return 0;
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

/* Run the sle_client_entry. */
app_run(sle_client_entry);
