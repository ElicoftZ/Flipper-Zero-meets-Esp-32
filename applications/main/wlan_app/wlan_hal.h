#pragma once

/* The WiFi HAL and saved-password store now live in the shared WiFi service
 * component (components/wifi); this forwarding header keeps every existing
 * "wlan_hal.h" / "../wlan_hal.h" / "wlan_app/wlan_hal.h" include working. */
#include "../../../components/wifi/wlan_hal.h"
