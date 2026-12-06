/* Excerpt of rdp/firmware/dhd_offload/rdp/rdd_dhd_helper.c (Broadcom, DUAL/GPL): only the init part that
 * rdd_init.c calls. The full file needs Broadcom FKB/nbuff (WLAN offload), not used here. */
#include "rdd.h"
#include "rdd_dhd_helper.h"
#include "rdd_data_structures_auto.h"
#include "rdd_runner_defs_auto.h"

bdmf_boolean is_dhd_enabled[RDPA_MAX_RADIOS] = {0};
extern bdmf_fastlock int_lock_irq;
static void rdd_dhd_helper_tx_post_buffers_threshold_set(void)
{
#ifndef U_LINUX
#if defined(WL4908)
    uint32_t *threshold_ptr = (uint32_t *)(DEVICE_ADDRESS(RUNNER_COMMON_0_OFFSET) + DHD_TX_POST_BUFFERS_THRESHOLD_ADDRESS);

    /* The tx post buffers threshold is global for all radios. */
    /* 4908's threshold setting is 3/4 of total available token. which is 3/4 * (2 * 64K) = 96k */
    MWRITE_32((uint8_t *)threshold_ptr, (96 * 1024));
#else
    BPM_MODULE_REGS_BPM_GL_TRSH global_configuration;
    uint16_t *threshold_ptr = (uint16_t *)(DEVICE_ADDRESS(RUNNER_COMMON_0_OFFSET) + DHD_TX_POST_BUFFERS_THRESHOLD_ADDRESS);
    uint16_t threshold;

    BPM_MODULE_REGS_BPM_GL_TRSH_READ(global_configuration);

    /* Get total number of BPM buffers. */
    if (global_configuration.gl_bat <= DRV_BPM_GLOBAL_THRESHOLD_30K)
        threshold = (global_configuration.gl_bat + 1) * 2560;
    else
        threshold = 2560;

    /* Set tx post buffers threshold to half of the total number of BPM buffers. */
    threshold /= 2;

    /* The tx post buffers threshold is global for all radios. */
    MWRITE_16((uint8_t *)threshold_ptr, threshold);
#endif
#endif
}

static void rdd_dhd_helper_tx_post_cpu_buffers_threshold_set(void)
{
    /* The tx post cpu buffers threshold is global for all radios, and it's set to
     * 3/4 of the total available of absolute packet limit */
#if defined(DSL_63138) || defined(DSL_63148) || defined(WL4908)
    g_cpu_tx_dhd_free_counter = g_cpu_tx_dhd_threshold = (g_cpu_tx_abs_packet_limit >> 2) * 3;
#else
    g_cpu_tx_dhd_free_counter = g_cpu_tx_dhd_threshold = (LILAC_RDD_CPU_TX_SKB_LIMIT_DEFAULT >> 2) * 3;
#endif
}

void rdd_dhd_mode_enable_init(void)
{
    uint32_t radio_idx;

    for (radio_idx = 0; radio_idx < RDPA_MAX_RADIOS; radio_idx++)
        is_dhd_enabled[radio_idx] = (bdmf_boolean) 0;

#if defined(DHD_RX_POST_HOST) && !defined(FIRMWARE_INIT)
    g_dhd_rx_post_priv.is_initialized = 0;
#endif

    rdd_timer_task_config(rdpa_dir_ds, TIMER_SCHEDULER_TASK_PERIOD, DOWNSTREAM_DHD_TX_POST_CLOSE_AGGREGATION_CODE_ID);

    rdd_dhd_helper_tx_post_buffers_threshold_set();
    rdd_dhd_helper_tx_post_cpu_buffers_threshold_set();
}
