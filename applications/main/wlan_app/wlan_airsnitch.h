#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/*
 * AirSnitch L3-Probe (Gateway-Bounce).
 *
 * Ported from Sor3nt's Flipper-Zero-ESP32-Port v2.0.0
 * (applications/main/wlan_app/wlan_airsnitch.h, GPL-3.0) and adapted to this
 * tree's bounded, no-PSRAM budget.
 *
 * From the current (guest) STA it tests whether devices in common foreign /24
 * subnets are reachable through the default gateway: lwIP routes packets to
 * non-local destinations via the gateway, and a SYN-ACK or RST back means the
 * router routed guest -> private (client isolation bypassed). Pure TCP connect
 * liveness, no raw-frame injection.
 *
 * Threading: the worker runs as a real FreeRTOS task (xTaskCreate), because
 * lwIP sockets must not be driven from FuriThreads.
 */

/* Bounded result table (no-PSRAM Cardputer budget): 32 peers. */
#define WLAN_AIRSNITCH_MAX_RESULTS 32

/** Reset probe state (results, progress, flags). Call when no worker runs. */
void wlan_airsnitch_reset(void);

/** Start the L3 probe worker. Idempotent. Returns false when the worker's
 *  scratch buffers / task could not be allocated. */
bool wlan_airsnitch_start(void);

/** true once the worker has finished (or stopped). */
bool wlan_airsnitch_is_done(void);

/** Stop a running worker and block until it has ended. Every open socket is
 *  closed and the sweep scratch buffers are freed before returning. */
void wlan_airsnitch_stop(void);

/** Progress 0..100. */
uint8_t wlan_airsnitch_get_progress(void);

/** Number of reachable foreign-subnet peers found so far (<= 32). */
uint8_t wlan_airsnitch_get_count(void);

/** Copy the network-byte-order IP of result idx. */
bool wlan_airsnitch_get(uint8_t idx, uint32_t* ip_be_out);

/** Kopiert einen kurzen Status (gerade geprüftes Subnetz, z.B. "192.168.178.x")
 *  nach out. */
void wlan_airsnitch_get_status(char* out, size_t cap);
