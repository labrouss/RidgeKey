/* power.c - system sleep/wake notifications for ridgekeyd (IORegisterForSystemPower)
 * SPDX-License-Identifier: MIT
 *
 * The notifications arrive on a private dispatch queue. WillSleep is forwarded to the main
 * loop and acknowledged once the daemon has let go of the sensor (rk_power_sleep_ready) or
 * after RK_SLEEP_ACK_WAIT seconds, whichever comes first - sleep is never blocked for long.
 * The same messages are sent for S3 sleep and for S0ix (Modern Standby / Deep Idle).
 */
#define G_LOG_DOMAIN "ridgekeyd"

#include <dispatch/dispatch.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

#include "power.h"

#define RK_SLEEP_ACK_WAIT 3   /* seconds */

static io_connect_t          root_port;
static IONotificationPortRef notify_port;
static io_object_t           notifier;
static dispatch_queue_t      power_queue;
static dispatch_semaphore_t  sleep_ready;
static gint                  waiting_for_ready;   /* 1 while WillSleep waits for the daemon */
static RkPowerFn             cb_will_sleep, cb_did_wake;
static gpointer              cb_data;

static gboolean
call_will_sleep (gpointer unused)
{
  cb_will_sleep (cb_data);
  return G_SOURCE_REMOVE;
}

static gboolean
call_did_wake (gpointer unused)
{
  cb_did_wake (cb_data);
  return G_SOURCE_REMOVE;
}

void
rk_power_sleep_ready (void)
{
  if (g_atomic_int_compare_and_exchange (&waiting_for_ready, 1, 0))
    dispatch_semaphore_signal (sleep_ready);
}

static void
on_power (void *refcon, io_service_t service, natural_t type, void *arg)
{
  switch (type)
    {
    case kIOMessageCanSystemSleep:          /* idle sleep: never veto */
      IOAllowPowerChange (root_port, (long) arg);
      break;

    case kIOMessageSystemWillSleep:
      g_atomic_int_set (&waiting_for_ready, 1);
      g_idle_add_full (G_PRIORITY_HIGH, call_will_sleep, NULL, NULL);
      if (dispatch_semaphore_wait (sleep_ready,
                                   dispatch_time (DISPATCH_TIME_NOW, RK_SLEEP_ACK_WAIT * NSEC_PER_SEC)) != 0)
        {
          /* timed out; if the daemon signalled in the meantime, drain that token */
          if (!g_atomic_int_compare_and_exchange (&waiting_for_ready, 1, 0))
            dispatch_semaphore_wait (sleep_ready, DISPATCH_TIME_NOW);
          g_message ("sleep: the sensor was not released within %d s - sleeping anyway", RK_SLEEP_ACK_WAIT);
        }
      IOAllowPowerChange (root_port, (long) arg);
      break;

    case kIOMessageSystemHasPoweredOn:
      g_idle_add_full (G_PRIORITY_HIGH, call_did_wake, NULL, NULL);
      break;

    default:
      break;
    }
}

gboolean
rk_power_watch (RkPowerFn will_sleep, RkPowerFn did_wake, gpointer data)
{
  cb_will_sleep = will_sleep;
  cb_did_wake = did_wake;
  cb_data = data;
  sleep_ready = dispatch_semaphore_create (0);

  root_port = IORegisterForSystemPower (NULL, &notify_port, on_power, &notifier);
  if (root_port == MACH_PORT_NULL)
    {
      g_warning ("IORegisterForSystemPower failed - the sensor is reopened only after USB errors");
      return FALSE;
    }
  power_queue = dispatch_queue_create ("io.github.labrouss.ridgekey.power", DISPATCH_QUEUE_SERIAL);
  IONotificationPortSetDispatchQueue (notify_port, power_queue);
  return TRUE;
}
