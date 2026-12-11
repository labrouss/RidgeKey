/* power.h - system sleep/wake notifications for ridgekeyd
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <glib.h>

typedef void (*RkPowerFn) (gpointer data);

/* Calls will_sleep / did_wake on the GLib main thread (kIOMessageSystemWillSleep /
 * kIOMessageSystemHasPoweredOn). After will_sleep, macOS is allowed to sleep once
 * rk_power_sleep_ready() is called, or after 3 s at the latest. */
gboolean rk_power_watch (RkPowerFn will_sleep, RkPowerFn did_wake, gpointer data);

/* The sensor is released: sleep may proceed. Safe to call when no sleep is pending. */
void rk_power_sleep_ready (void);
