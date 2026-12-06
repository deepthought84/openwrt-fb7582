/* SPDX-License-Identifier: GPL-2.0 */
/* rdd_legacy_conv.h is listed in projects/DSL_63138/sources.list but missing from AVM's GPL package.
 * Reconstructed: only what DSL_63138 rdd/service-queue code needs, copied from
 * rdp/drivers/rdd/rdp/rdd_defs.h (same Broadcom release, DUAL/GPL). */
#ifndef _RDD_LEGACY_CONV_H
#define _RDD_LEGACY_CONV_H
/* legacy RDD has the same layout under its own names (rdd_defs.h) */
typedef RDD_RATE_LIMIT_PARAMS rdd_rate_limit_params_t;
typedef RDD_RATE_CONTROLLER_PARAMS rdd_rate_cntrl_params_t;
typedef enum {
	RDD_QUEUE_PROFILE_0 = 0, RDD_QUEUE_PROFILE_1, RDD_QUEUE_PROFILE_2, RDD_QUEUE_PROFILE_3,
	RDD_QUEUE_PROFILE_4, RDD_QUEUE_PROFILE_5, RDD_QUEUE_PROFILE_6, RDD_QUEUE_PROFILE_7,
	RDD_QUEUE_PROFILE_DISABLED = 8,
} rdd_queue_profile_id_t;
typedef struct { uint32_t good_tx_packet; uint16_t error_tx_packets_discard; } rdd_service_queue_pm_counters_t;
#endif
