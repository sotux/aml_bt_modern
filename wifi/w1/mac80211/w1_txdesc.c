// SPDX-License-Identifier: GPL-2.0+
/*
 * Reuse the legacy W1 TX descriptor builder during the mac80211 transition.
 * The builder only depends on a few HAL helpers which are provided by
 * w1_hal.c; it has no dependency on the legacy driver data path.
 */

#include "../vmac/wifi_hal_txdesc.c"
