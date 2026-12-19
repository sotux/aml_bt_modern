// SPDX-License-Identifier: GPL-2.0+
/*
 * Reuse the shared W1 TX descriptor builder.
 * The builder only depends on a few HAL helpers which are provided by
 * w1_hal.c; it has no dependency on the removed legacy driver data path.
 */

#include "../vmac/wifi_hal_txdesc.c"
