#ifndef DLNA_SSDP_H
#define DLNA_SSDP_H

/* Minimal SSDP (UPnP discovery) resolver for DLNA MediaRenderers (TVs).
 *
 * Ported from Sor3nt v2.0.0 Streaming (GPLv3). There is no UPnP/SSDP component
 * in this firmware, so this rolls its own one-shot M-SEARCH over a UDP socket
 * (239.255.255.250:1900) and then fetches each responder's device-description
 * XML over plain HTTP to pull out the friendly name and the AVTransport /
 * RenderingControl SOAP control URLs.
 *
 * Exactly like airplay_mdns this only needs lwIP sockets and must run on the
 * WiFi worker task / a dedicated internal task with lwIP TLS.
 */

#include <stdbool.h>
#include <stdint.h>

#define DLNA_NAME_MAX    40
#define DLNA_PATH_MAX    128
#define DLNA_MAX_DEVICES 8

typedef struct {
    char name[DLNA_NAME_MAX]; /* <friendlyName> from the device description */
    uint32_t ip; /* network byte order */
    uint16_t port; /* HTTP port of the device description / SOAP endpoint */
    char av_control[DLNA_PATH_MAX]; /* AVTransport controlURL (path, may be abs) */
    char rc_control[DLNA_PATH_MAX]; /* RenderingControl controlURL ("" if none) */
    bool has_cast; /* device advertises DIAL/Google-Cast (→ reachable on :8009) */
} DlnaDevice;

/* Discover DLNA MediaRenderers. Blocks up to ~timeout_ms collecting SSDP
 * replies, then fetches + parses each device description. Fills up to `max`
 * entries in `out`, returns the count found, or -1 when the scan could not
 * start (socket/task/heap failure). Requires wlan_hal_start() + a live STA
 * connection. */
int dlna_ssdp_scan(DlnaDevice* out, int max, uint32_t timeout_ms);

/* Ask an in-flight scan to stop at its next poll (called on Back). */
void dlna_ssdp_cancel(void);

#endif /* DLNA_SSDP_H */
