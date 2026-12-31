/* ridgekeyd - RidgeKey fingerprint daemon (launchd, XPC, libfprint)
 * SPDX-License-Identifier: MIT
 *
 * Threads:
 *   main thread   GLib main loop. ALL libfprint calls and all daemon state live here.
 *   xpc queue     receives XPC messages and queues them onto the main loop (run_on_main).
 *                 Replies and events are sent from the main thread (XPC is thread-safe).
 *
 * One sensor operation at a time. The sensor is opened for each operation and closed
 * afterwards (POWER_DOWN). The finger-action listener is the exception: it keeps an identify
 * running while idle. Sleep/wake (S3 or S0ix) can leave that libusb handle dead, so:
 *   - before sleep the listener and the lock-screen unlock wait are cancelled, and requests
 *     that need the sensor wait until wake (in S0ix the daemon keeps running while the sensor
 *     drops off USB); after wake the sensor is reopened (a fresh libfprint context, i.e. a
 *     fresh libusb) as soon as no operation is running, then the waiting requests run,
 *   - an operation that fails with a USB-level error closes, waits, reopens and retries once,
 *   - a listener or unlock wait that does not stop within RK_LISTEN_STOP_WAIT s is abandoned
 *     and the sensor reopened, so a stuck handle can never block sudo, unlock or admin dialogs.
 * A running identify, verify, enroll or delete is never interrupted for a reopen.
 *
 * Safety: never calls fp_device_clear_storage(). Deletes only prints recorded in the store.
 * The bundled libfprint additionally refuses BMKT_CMD_DEL_FULL_DB (patch 0001).
 */
#define __STDC_WANT_LIB_EXT1__ 1
#define G_LOG_DOMAIN "ridgekeyd"

#include <errno.h>
#include <grp.h>
#include <membership.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <glib.h>
#include <glib-unix.h>
#include <gio/gio.h>
#include <fprint.h>
#include <xpc/xpc.h>
#include <dispatch/dispatch.h>

#include "ridgekey-protocol.h"
#include "console.h"
#include "actions.h"
#include "peer.h"
#include "prompt.h"
#include "power.h"
#include "secret.h"
#include "store.h"
#include "validity-config.h"

#define RK_MAX_RETRIES          3
#define RK_REOPEN_DELAY_MS      1000   /* after a USB error: wait before reopening the sensor */
#define RK_WAKE_SETTLE_MS       1000   /* after wake: let USB re-enumerate before reopening */
#define RK_LISTEN_STOP_WAIT     5      /* s: a listener that does not stop is abandoned */
#define RK_TIMEOUT_MATCH_DEF    30
#define RK_TIMEOUT_MATCH_MAX    RK_TIMEOUT_MAX_SECONDS
#define RK_TIMEOUT_ENROLL       180
#define RK_TIMEOUT_DELETE       60
#define RK_TIMEOUT_AUTHORIZE    20     /* admin dialogs: then the password dialog appears */
#define RK_AUTHORIZE_MISSES     3      /* wrong fingers allowed before falling back */
/* One click on a lock makes an app ask for several rights within seconds (seen: Users & Groups
 * asks 4 times). After a touch, the SAME process gets those follow-ups without another touch. */
#define RK_REUSE_SECONDS        15
#define RK_REUSE_MAX            6
#define RK_CONFIRM_MISSES       3      /* enroll/delete confirmation: tries with an enrolled finger */
#define RK_PW_MAX_FAILS         3      /* wrong passwords before a lockout */
#define RK_PW_LOCKOUT_SECONDS   30

/* ------------------------------------------------------------------------------------------ */
/* Requests                                                                                    */

typedef struct {
  xpc_connection_t conn;   /* retained */
  xpc_object_t     msg;    /* retained */
  uid_t            caller; /* effective uid of the peer */
} Request;

static Request *
request_new (xpc_connection_t conn, xpc_object_t msg)
{
  Request *r = g_new0 (Request, 1);

  r->conn = (xpc_connection_t) xpc_retain (conn);
  r->msg = xpc_retain (msg);
  r->caller = xpc_connection_get_euid (conn);
  return r;
}

static void
request_free (Request *r)
{
  if (!r)
    return;
  xpc_release (r->msg);
  xpc_release (r->conn);
  g_free (r);
}

/* A reply dictionary for this request (falls back to a plain message if no reply expected). */
static xpc_object_t
reply_new (Request *r)
{
  xpc_object_t reply = xpc_dictionary_create_reply (r->msg);

  if (!reply)
    reply = xpc_dictionary_create (NULL, NULL, 0);
  return reply;
}

static void
reply_send (Request *r, xpc_object_t reply)
{
  xpc_connection_send_message (r->conn, reply);
  xpc_release (reply);
}

static void G_GNUC_PRINTF (3, 4)
reply_error (Request *r, const char *code, const char *fmt, ...)
{
  xpc_object_t reply = reply_new (r);
  va_list ap;
  g_autofree char *msg = NULL;

  va_start (ap, fmt);
  msg = g_strdup_vprintf (fmt, ap);
  va_end (ap);
  xpc_dictionary_set_bool (reply, RK_KEY_OK, false);
  xpc_dictionary_set_string (reply, RK_KEY_ERROR, code);
  xpc_dictionary_set_string (reply, RK_KEY_MESSAGE, msg);
  g_message ("uid %u: %s failed: %s (%s)", (unsigned) r->caller,
             xpc_dictionary_get_string (r->msg, RK_KEY_OP) ?: "?", msg, code);
  reply_send (r, reply);
}

/* ------------------------------------------------------------------------------------------ */
/* Daemon state                                                                                */

typedef enum { OP_ENROLL, OP_VERIFY, OP_IDENTIFY, OP_DELETE, OP_PURGE, OP_UNLOCK, OP_AUTHORIZE, OP_LISTEN,
               OP_ACTIONS, OP_VALIDITY } OpKind;

static const char *const op_names[] = { "enroll", "verify", "identify", "delete", "purge", "unlock", "authorize", "listen",
                                        "actions-set", "validity-verify" };

typedef struct {
  OpKind        kind;
  char         *identity[2];  /* only for a single Validity open */
  Request      *req;
  xpc_object_t  reply;          /* filled in as the operation progresses */
  FpDevice     *dev;            /* borrowed from the context */
  GCancellable *cancel;
  guint         timeout_id;
  gboolean      timed_out;
  gboolean      opened;
  gulong        finger_handler;
  gint          retries;

  uid_t         uid;            /* target user */
  char         *username;
  FpFinger      finger;
  FpPrint      *old_print;      /* enroll: replaced print; delete: print to delete */
  GPtrArray    *gallery;        /* verify / identify / purge */
  guint         purge_index;
  gint64        purge_deleted;

  Prompt       *prompt;         /* authorize: the on-screen notice */
  char         *right;          /* authorize: right being requested (for the log) */
  char         *client;         /* authorize: requesting app's path */
  gint64        client_pid;     /* authorize: requesting app's pid (0 = unknown) */
  gint          misses;         /* authorize / confirm: fingers that matched nobody */
  gboolean      confirm;        /* enroll/delete: first match one of the user's enrolled fingers */
  GPtrArray    *rules;          /* listen: the console user's finger actions */
  GPtrArray    *new_rules;      /* actions-set: to save once confirmed */
  gint64        present_since;  /* finger-status timing (monotonic us), for hold gestures */
  gint64        lifted_at;
  gboolean      finger_on;      /* last finger-status, for tap edges */
  guint         taps;           /* listen: > 0 while counting a double/triple tap */
  FpFinger      tap_finger;
  guint         tap_timer;

  gboolean      reopened;       /* already closed/reopened once after a USB error */
  guint         reopen_timer;
  gboolean      abandoned;      /* stuck listener given up on: callbacks only clean up */

  GError       *error;          /* final error, if any */
  const char   *err_code;       /* overrides the code derived from error */
} Op;

static FpContext *ctx;
static GMainLoop *loop;
static Op        *current;
static gboolean   quitting;

static void op_finish (Op *op, GError *error);
static FpDevice *pick_device (void);
static void on_opened (GObject *src, GAsyncResult *res, gpointer data);
static void on_finger_status (GObject *obj, GParamSpec *pspec, gpointer data);
static void op_run_identify (Op *op);
static void purge_next (Op *op);

static void
send_event (Op *op, xpc_object_t ev)
{
  if (op->req)                     /* the internal listen operation has no client */
    xpc_connection_send_message (op->req->conn, ev);
  xpc_release (ev);
}

static void listen_schedule (guint delay_ms);
static void run_on_main (GSourceFunc fn, gpointer data);
static void on_listen_identified (GObject *src, GAsyncResult *res, gpointer data);
static void tap_arm (Op *op);
static GQueue deferred = G_QUEUE_INIT;   /* requests that arrived while listening */
static guint  listen_failures;           /* consecutive listener errors -> back off */
static gboolean handle_request (gpointer data);

/* sleep / wake / reopen (see the comment at the top) */
static gboolean   asleep;          /* between WillSleep and HasPoweredOn: do not listen */
static gboolean   sleep_ack_pending;
static gboolean   fast_wake_009a;  /* only if the sole reader before sleep was a 009a */
static gboolean   wake_retry_009a;
static gboolean   reset_pending;   /* reopen the sensor as soon as no operation runs */
static gboolean   resetting;       /* inside sensor_reset(): requests wait in `deferred` */
static guint      sleep_release_id;
static guint      reset_timer;
static guint      listen_watchdog;
static GPtrArray *stale_contexts;  /* kept alive for abandoned listeners */
static void sensor_reset (const char *why);
static void resume_after_reset (void);
static gboolean op_is_background (const Op *op);

static const char *
error_code (Op *op, const GError *e)
{
  if (op->err_code)
    return op->err_code;
  if (op->timed_out)
    return RK_ERR_TIMEOUT;
  if (g_error_matches (e, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return RK_ERR_CANCELLED;
  if (e->domain == FP_DEVICE_ERROR)
    switch (e->code)
      {
      case FP_DEVICE_ERROR_DATA_FULL:      return RK_ERR_DATA_FULL;
      case FP_DEVICE_ERROR_DATA_NOT_FOUND: return RK_ERR_NOT_FOUND;
      case FP_DEVICE_ERROR_BUSY:           return RK_ERR_BUSY;
      default:                             return RK_ERR_FAILED;
      }
  if (e->domain == G_FILE_ERROR)
    return RK_ERR_STORAGE;
  return RK_ERR_FAILED;
}

static void
op_free (Op *op)
{
  if (op->timeout_id)
    g_source_remove (op->timeout_id);
  if (op->reopen_timer)
    g_source_remove (op->reopen_timer);
  if (op->finger_handler)
    g_signal_handler_disconnect (op->dev, op->finger_handler);
  g_clear_object (&op->cancel);
  g_clear_object (&op->old_print);
  g_clear_pointer (&op->gallery, g_ptr_array_unref);
  g_clear_error (&op->error);
  if (op->reply)
    xpc_release (op->reply);
  prompt_close (op->prompt);
  g_free (op->right);
  g_free (op->client);
  g_clear_pointer (&op->rules, g_ptr_array_unref);
  g_clear_pointer (&op->new_rules, g_ptr_array_unref);
  if (op->tap_timer)
    g_source_remove (op->tap_timer);
  g_free (op->identity[0]);
  if (op->identity[1])
    {
      memset_s (op->identity[1], strlen (op->identity[1]), 0, strlen (op->identity[1]));
      g_free (op->identity[1]);
    }
  g_free (op->username);
  request_free (op->req);
  g_free (op);
}

/* A live FpContext probes returning USB devices even while the daemon is asleep.
 * Drop only the idle, single-009a context. Wake creates a fresh one. */
static void
release_sleep_context (void)
{
  if (asleep && fast_wake_009a && !current && !resetting)
    g_clear_object (&ctx);
}

/* The close callback still owns a reference to the USB device. Allow it
 * to unwind before disposing the context and acknowledging sleep. */
static gboolean
finish_sleep_release (gpointer unused)
{
  sleep_release_id = 0;
  release_sleep_context ();
  rk_power_sleep_ready ();
  return G_SOURCE_REMOVE;
}

static void
op_complete (Op *op)
{
  if (op->abandoned)               /* a stuck listener that finally returned: just clean up */
    {
      g_message ("abandoned listener finished");
      op_free (op);
      return;
    }
  if (op_is_background (op) && listen_watchdog)
    {
      g_source_remove (listen_watchdog);
      listen_watchdog = 0;
    }
  if (op->error)
    {
      const char *code = error_code (op, op->error);
      const char *msg = op->timed_out ? "timed out waiting for the sensor" : op->error->message;

      if (g_error_matches (op->error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_DATA_FULL))
        msg = "the sensor's storage is full - remove prints in Windows Hello / BIOS or old RidgeKey prints";
      if (op->kind == OP_AUTHORIZE && strcmp (code, RK_ERR_CANCELLED) == 0)
        msg = "Use Password chosen - macOS shows its password dialog instead";
      if (op->reply)
        {
          xpc_dictionary_set_bool (op->reply, RK_KEY_OK, false);
          xpc_dictionary_set_string (op->reply, RK_KEY_ERROR, code);
          xpc_dictionary_set_string (op->reply, RK_KEY_MESSAGE, msg);
        }
      if (op->kind != OP_LISTEN || strcmp (code, RK_ERR_CANCELLED) != 0)
        g_message ("%s for %s: %s (%s)", op_names[op->kind], op->username ?: "-", msg, code);
    }
  else if (op->reply)
    {
      xpc_dictionary_set_bool (op->reply, RK_KEY_OK, true);
      g_message ("%s for %s: ok", op_names[op->kind], op->username ?: "-");
    }

  if (op->req)
    xpc_connection_send_message (op->req->conn, op->reply);
  current = NULL;
  op_free (op);

  if (sleep_ack_pending)
    {
      sleep_ack_pending = FALSE;
      if (asleep && fast_wake_009a && !quitting)
        sleep_release_id = g_idle_add (finish_sleep_release, NULL);
      else
        rk_power_sleep_ready ();
    }
  if (quitting)
    {
      g_main_loop_quit (loop);
      return;
    }
  if (reset_pending && !asleep)
    sensor_reset ("after the operation that was running at wake-up");
  resume_after_reset ();
}

/* Requests that interrupted the listener (or a reopen) run now; otherwise resume listening. */
static void
resume_after_reset (void)
{
  if (current || asleep)             /* asleep: waiting requests run after the wake reopen */
    return;
  if (!g_queue_is_empty (&deferred))
    {
      while (!g_queue_is_empty (&deferred))
        run_on_main (handle_request, g_queue_pop_head (&deferred));
    }
  else if (!asleep)
    listen_schedule (listen_failures ? MIN (60000u, 2000u << MIN (listen_failures, 5u)) : 400);
}

static void
on_closed (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autoptr(GError) err = NULL;

  if (!fp_device_close_finish (FP_DEVICE (src), res, &err))
    g_warning ("closing the sensor failed: %s", err->message);
  op_complete (op);
}

/* USB-level failures: the handle died (sleep/wake, reset, re-enumeration). gusb maps libusb's
 * NO_DEVICE/BUSY -> NO_DEVICE, IO/PIPE -> IO, NOT_FOUND/OTHER -> INTERNAL, a transfer stall ->
 * NOT_SUPPORTED and a failed transfer -> FAILED. A sensor that lost its state answers with
 * protocol errors. */
static gboolean
usb_gone (const GError *e)
{
  static GQuark gusb;

  if (!e)
    return FALSE;
  if (!gusb)
    gusb = g_quark_from_static_string ("g-usb-device-error-quark");
  if (e->domain == gusb)
    return e->code == 4 /* NO_DEVICE */ || e->code == 1 /* IO */ ||
           e->code == 3 /* NOT_SUPPORTED */ || e->code == 8 /* FAILED */ ||
           e->code == 0 /* INTERNAL: libusb NOT_FOUND ("Entity not found"), OTHER */;
  if (e->domain == FP_DEVICE_ERROR)
    return e->code == FP_DEVICE_ERROR_REMOVED || e->code == FP_DEVICE_ERROR_PROTO;
  return FALSE;
}

/* Retry once after reopening? Only where repeating is harmless: opening the sensor (nothing
 * happened yet), matching (the user touches again) and the enroll/delete confirmation. */
static gboolean
op_may_reopen (Op *op, const GError *e)
{
  if (op->kind == OP_VALIDITY || op->reopened || op->kind == OP_LISTEN || !usb_gone (e) ||
      (op->cancel && g_cancellable_is_cancelled (op->cancel)))
    return FALSE;
  if (!op->opened || op->confirm)
    return TRUE;
  return op->kind == OP_VERIFY || op->kind == OP_IDENTIFY ||
         op->kind == OP_UNLOCK || op->kind == OP_AUTHORIZE;
}

static gboolean
op_reopen (gpointer data)
{
  Op *op = data;
  FpDevice *dev;

  op->reopen_timer = 0;
  if (g_cancellable_is_cancelled (op->cancel))
    {
      op_finish (op, g_error_new (G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled while reopening the sensor"));
      return G_SOURCE_REMOVE;
    }
  sensor_reset ("after a USB error");
  dev = pick_device ();
  if (!dev)
    {
      op->err_code = RK_ERR_NO_DEVICE;
      op_finish (op, g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                  "the sensor did not come back after reopening it"));
      return G_SOURCE_REMOVE;
    }
  op->dev = dev;
  op->finger_handler = g_signal_connect (dev, "notify::finger-status", G_CALLBACK (on_finger_status), op);
  op->retries = 0;
  fp_device_open (dev, op->cancel, on_opened, op);
  return G_SOURCE_REMOVE;
}

static void
on_closed_for_reopen (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autoptr(GError) err = NULL;

  if (!fp_device_close_finish (FP_DEVICE (src), res, &err))
    g_debug ("closing the dead handle: %s", err->message);
  op->reopen_timer = g_timeout_add (RK_REOPEN_DELAY_MS, op_reopen, op);
}

/* Takes ownership of error (may be NULL). */
static void
op_finish (Op *op, GError *error)
{
  if (error && !op->error && op_may_reopen (op, error))
    {
      g_warning ("%s for %s: sensor not responding (%s) - reopening it and trying once more",
                 op_names[op->kind], op->username ?: "-", error->message);
      g_error_free (error);
      op->reopened = TRUE;
      if (op->finger_handler)
        {
          g_signal_handler_disconnect (op->dev, op->finger_handler);
          op->finger_handler = 0;
        }
      if (op->opened)
        {
          op->opened = FALSE;
          fp_device_close (op->dev, NULL, on_closed_for_reopen, op);
        }
      else
        op->reopen_timer = g_timeout_add (RK_REOPEN_DELAY_MS, op_reopen, op);
      return;
    }
  if (error && op->kind == OP_LISTEN && usb_gone (error) && !g_cancellable_is_cancelled (op->cancel))
    reset_pending = TRUE;        /* the listener's handle died: reopen before listening again */

  if (error && !op->error)
    op->error = error;
  else if (error)
    g_error_free (error);

  prompt_close (op->prompt);
  op->prompt = NULL;

  if (op->timeout_id)
    {
      g_source_remove (op->timeout_id);
      op->timeout_id = 0;
    }
  if (op->opened)
    {
      op->opened = FALSE;
      fp_device_close (op->dev, NULL, on_closed, op);
    }
  else
    {
      op_complete (op);
    }
}

static gboolean
on_timeout (gpointer data)
{
  Op *op = data;

  op->timeout_id = 0;
  op->timed_out = TRUE;
  g_cancellable_cancel (op->cancel);
  return G_SOURCE_REMOVE;
}

static void
on_finger_status (GObject *obj, GParamSpec *pspec, gpointer data)
{
  Op *op = data;
  FpFingerStatusFlags st = fp_device_get_finger_status (FP_DEVICE (obj));
  xpc_object_t ev = xpc_dictionary_create (NULL, NULL, 0);

  if (st & FP_FINGER_STATUS_PRESENT)
    {
      if (!op->present_since)
        {
          op->present_since = g_get_monotonic_time ();
          op->lifted_at = 0;
        }
    }
  else if (op->present_since && !op->lifted_at)
    op->lifted_at = g_get_monotonic_time ();

  if (op->kind == OP_LISTEN && op->taps > 0)
    {
      gboolean on = (st & FP_FINGER_STATUS_PRESENT) != 0;

      if (on && !op->finger_on)
        {
          op->taps++;                         /* another quick touch: no match needed */
          if (op->tap_timer)
            {
              g_source_remove (op->tap_timer);
              op->tap_timer = 0;
            }
        }
      else if (!on && op->finger_on)
        tap_arm (op);                         /* lifted: wait briefly for the next tap */
    }
  op->finger_on = (st & FP_FINGER_STATUS_PRESENT) != 0;

  xpc_dictionary_set_string (ev, RK_KEY_EVENT, RK_EV_FINGER);
  xpc_dictionary_set_bool (ev, RK_KEY_PRESENT, (st & FP_FINGER_STATUS_PRESENT) != 0);
  xpc_dictionary_set_bool (ev, RK_KEY_NEEDED, (st & FP_FINGER_STATUS_NEEDED) != 0);
  send_event (op, ev);
}

static void
send_retry (Op *op, const GError *e)
{
  xpc_object_t ev = xpc_dictionary_create (NULL, NULL, 0);

  xpc_dictionary_set_string (ev, RK_KEY_EVENT, RK_EV_RETRY);
  xpc_dictionary_set_string (ev, RK_KEY_MESSAGE, e->message);
  send_event (op, ev);
}

/* ------------------------------------------------------------------------------------------ */
/* enroll                                                                                      */

static void
on_enroll_progress (FpDevice *dev, gint completed, FpPrint *print, gpointer data, GError *error)
{
  Op *op = data;
  xpc_object_t ev;

  if (error)
    {
      send_retry (op, error);
      return;
    }
  ev = xpc_dictionary_create (NULL, NULL, 0);
  xpc_dictionary_set_string (ev, RK_KEY_EVENT, RK_EV_ENROLL_PROGRESS);
  xpc_dictionary_set_int64 (ev, RK_KEY_STAGE, completed);
  xpc_dictionary_set_int64 (ev, RK_KEY_STAGES, fp_device_get_nr_enroll_stages (dev));
  send_event (op, ev);
}

static void
on_replaced_deleted (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autoptr(GError) err = NULL;

  /* The new print is saved already; a failure here only leaves an orphan on the sensor. */
  if (!fp_device_delete_print_finish (FP_DEVICE (src), res, &err))
    g_warning ("could not delete the replaced print from the sensor: %s", err->message);
  op_finish (op, NULL);
}

static void
on_unsaved_deleted (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autoptr(GError) err = NULL;

  if (!fp_device_delete_print_finish (FP_DEVICE (src), res, &err))
    g_warning ("could not remove the unsaved print from the sensor: %s", err->message);
  op_finish (op, NULL);   /* op->error already holds the storage error */
}

static void
on_enrolled (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  GError *err = NULL;
  g_autoptr(FpPrint) print = fp_device_enroll_finish (FP_DEVICE (src), res, &err);

  if (!print)
    {
      op_finish (op, err);
      return;
    }

  xpc_dictionary_set_string (op->reply, RK_KEY_FINGER, rk_finger_name (op->finger));

  if (!store_save (op->uid, print, &err))
    {
      /* Don't leave a print on the sensor that RidgeKey has no record of. */
      op->error = err;
      fp_device_delete_print (op->dev, print, NULL, on_unsaved_deleted, op);
      return;
    }

  if (op->old_print)
    fp_device_delete_print (op->dev, op->old_print, NULL, on_replaced_deleted, op);
  else
    op_finish (op, NULL);
}

static void
op_run_enroll (Op *op)
{
  FpPrint *tmpl = fp_print_new (op->dev);   /* floating; fp_device_enroll sinks it */

  fp_print_set_finger (tmpl, op->finger);
  fp_print_set_username (tmpl, op->username);
  fp_print_set_description (tmpl, "RidgeKey");
  fp_device_enroll (op->dev, tmpl, op->cancel, on_enroll_progress, op, NULL, on_enrolled, op);
}

/* ------------------------------------------------------------------------------------------ */
/* verify / identify                                                                           */

/* Unlock: after a match for the locked console user, hand the stored password to the agent. */
static void
release_password (Op *op)
{
  ConsoleState cs = console_get_state ();
  GError *err = NULL;
  char *pw;

  if (cs.uid != op->uid || !cs.locked)
    {
      op->err_code = RK_ERR_NOT_LOCKED;
      op_finish (op, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
                                          "the screen is no longer locked for this user"));
      return;
    }
  pw = secret_load (op->username, &err);
  if (!pw)
    {
      op->err_code = g_error_matches (err, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ? RK_ERR_NO_PASSWORD : RK_ERR_STORAGE;
      op_finish (op, err);
      return;
    }
  if (!secret_validate (op->username, pw, &err))
    {
      secret_free (pw);
      op->err_code = RK_ERR_PASSWORD_OUTDATED;
      op_finish (op, err);
      return;
    }
  xpc_dictionary_set_string (op->reply, RK_KEY_PASSWORD, pw);
  secret_free (pw);
  g_message ("unlock: fingerprint matched for %s - password released to the agent", op->username);
  op_finish (op, NULL);
}

static gboolean
user_is_admin (uid_t uid)
{
  struct group *g = getgrnam ("admin");
  uuid_t uu, gu;
  int member = 0;

  if (!g || mbr_uid_to_uuid (uid, uu) != 0 || mbr_gid_to_uuid (g->gr_gid, gu) != 0)
    return FALSE;
  return mbr_check_membership (uu, gu, &member) == 0 && member;
}

/* The last fingerprint approval, for follow-up requests from the same process. */
static struct {
  char   *user;
  char   *client;
  gint64  pid;
  uid_t   console;
  gint64  when;     /* g_get_monotonic_time() of the touch */
  gint    uses;
} reuse;

static void
reuse_clear (const char *why)
{
  if (reuse.user && why)
    g_message ("authorize: forgetting the last approval (%s)", why);
  g_clear_pointer (&reuse.user, g_free);
  g_clear_pointer (&reuse.client, g_free);
  reuse.when = 0;
  reuse.uses = 0;
}

static void
reuse_remember (const char *user, const char *client, gint64 pid, uid_t console)
{
  reuse_clear (NULL);
  if (!client || !*client || pid <= 0)
    return;                       /* cannot tell the follow-ups apart from anyone else */
  reuse.user = g_strdup (user);
  reuse.client = g_strdup (client);
  reuse.pid = pid;
  reuse.console = console;
  reuse.when = g_get_monotonic_time ();
}

static gboolean
reuse_matches (const char *client, gint64 pid, uid_t console)
{
  return reuse.user && client && pid > 0 && pid == reuse.pid && console == reuse.console &&
         strcmp (client, reuse.client) == 0 && reuse.uses < RK_REUSE_MAX &&
         g_get_monotonic_time () - reuse.when <= (gint64) RK_REUSE_SECONDS * G_USEC_PER_SEC;
}

/* authorize: the finger matched uid - hand over that admin's password for macOS to verify. */
static void
release_admin_password (Op *op, uid_t uid)
{
  struct passwd *pwd = getpwuid (uid);
  GError *err = NULL;
  char *pw;

  if (!pwd || !user_is_admin (uid))
    {
      op->err_code = RK_ERR_NOT_ADMIN;
      op_finish (op, g_error_new (G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                                  "%s is not an administrator", pwd ? pwd->pw_name : "the matched user"));
      return;
    }
  g_free (op->username);
  op->username = g_strdup (pwd->pw_name);
  pw = secret_load (op->username, &err);
  if (!pw)
    {
      op->err_code = g_error_matches (err, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ? RK_ERR_NO_PASSWORD : RK_ERR_STORAGE;
      op_finish (op, err);
      return;
    }
  if (!secret_validate (op->username, pw, &err))
    {
      secret_free (pw);
      op->err_code = RK_ERR_PASSWORD_OUTDATED;
      op_finish (op, err);
      return;
    }
  xpc_dictionary_set_string (op->reply, RK_KEY_USER, op->username);
  xpc_dictionary_set_string (op->reply, RK_KEY_PASSWORD, pw);
  secret_free (pw);
  g_message ("authorize: fingerprint matched admin %s for %s - password released to the plugin",
             op->username, op->right ?: "?");
  reuse_remember (op->username, op->client, op->client_pid, console_get_state ().uid);
  op_finish (op, NULL);
}

static void
on_identified (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  GError *err = NULL;
  g_autoptr(FpPrint) match = NULL;
  g_autoptr(FpPrint) scanned = NULL;

  if (!fp_device_identify_finish (FP_DEVICE (src), res, &match, &scanned, &err))
    {
      if (err->domain == FP_DEVICE_RETRY && op->retries < RK_MAX_RETRIES &&
          !g_cancellable_is_cancelled (op->cancel))
        {
          op->retries++;
          send_retry (op, err);
          g_error_free (err);
          op_run_identify (op);
          return;
        }
      op_finish (op, err);
      return;
    }

  /* A print that is not in the gallery (Windows Hello, BIOS, another tool) gives match == NULL. */
  xpc_dictionary_set_bool (op->reply, RK_KEY_MATCHED, match != NULL);
  if (match)
    {
      uid_t uid = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (match), RK_PRINT_UID_KEY));
      struct passwd *pw = getpwuid (uid);

      xpc_dictionary_set_string (op->reply, RK_KEY_USER, pw ? pw->pw_name : "");
      xpc_dictionary_set_string (op->reply, RK_KEY_FINGER, rk_finger_name (fp_print_get_finger (match)));
      g_message ("%s: matched %s / %s", op_names[op->kind], pw ? pw->pw_name : "?",
                 rk_finger_name (fp_print_get_finger (match)));
      if (op->kind == OP_UNLOCK)
        {
          release_password (op);
          return;
        }
      if (op->kind == OP_AUTHORIZE)
        {
          release_admin_password (op, uid);
          return;
        }
    }
  else if (op->kind == OP_AUTHORIZE)
    {
      /* Windows Hello / BIOS prints and other fingers: let the user try again a few times. */
      if (++op->misses < RK_AUTHORIZE_MISSES && !g_cancellable_is_cancelled (op->cancel))
        {
          g_autofree char *msg = g_strdup_printf ("Not recognised - try again (%d of %d).\n\n"
                                                  "Or choose Use Password.", op->misses + 1, RK_AUTHORIZE_MISSES);
          prompt_update (op->prompt, msg);
          op_run_identify (op);
          return;
        }
      g_message ("authorize: no enrolled admin finger after %d tries", op->misses);
    }
  op_finish (op, NULL);
}

static void
op_run_identify (Op *op)
{
  fp_device_identify (op->dev, op->gallery, op->cancel, NULL, NULL, NULL, on_identified, op);
}

/* ------------------------------------------------------------------------------------------ */
/* delete / purge                                                                              */

static void
on_deleted (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  GError *err = NULL;

  if (!fp_device_delete_print_finish (FP_DEVICE (src), res, &err))
    {
      op_finish (op, err);
      return;
    }
  if (!store_remove (op->uid, op->finger, &err))
    {
      op_finish (op, err);
      return;
    }
  xpc_dictionary_set_string (op->reply, RK_KEY_FINGER, rk_finger_name (op->finger));
  op_finish (op, NULL);
}

static void
on_purge_deleted (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  GError *err = NULL;
  FpPrint *p = g_ptr_array_index (op->gallery, op->purge_index);
  uid_t uid = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (p), RK_PRINT_UID_KEY));

  if (!fp_device_delete_print_finish (FP_DEVICE (src), res, &err))
    {
      xpc_dictionary_set_int64 (op->reply, RK_KEY_DELETED, op->purge_deleted);
      op_finish (op, err);
      return;
    }
  if (!store_remove (uid, fp_print_get_finger (p), &err))
    {
      xpc_dictionary_set_int64 (op->reply, RK_KEY_DELETED, op->purge_deleted);
      op_finish (op, err);
      return;
    }
  op->purge_deleted++;
  op->purge_index++;
  purge_next (op);
}

static void
purge_next (Op *op)
{
  if (op->purge_index >= op->gallery->len)
    {
      xpc_dictionary_set_int64 (op->reply, RK_KEY_DELETED, op->purge_deleted);
      op_finish (op, NULL);
      return;
    }
  /* One DEL_USER_FP per recorded print - never the whole database. */
  fp_device_delete_print (op->dev, g_ptr_array_index (op->gallery, op->purge_index),
                          op->cancel, on_purge_deleted, op);
}

/* ------------------------------------------------------------------------------------------ */
/* operation start                                                                             */

static void op_after_open (Op *op);

/* enroll/delete confirmation: one of the user's own enrolled fingers must match first. */
static void
on_confirm_identified (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  GError *err = NULL;
  g_autoptr(FpPrint) match = NULL;
  g_autoptr(FpPrint) scanned = NULL;
  xpc_object_t ev;

  if (!fp_device_identify_finish (FP_DEVICE (src), res, &match, &scanned, &err))
    {
      if (err->domain == FP_DEVICE_RETRY && op->retries < RK_MAX_RETRIES &&
          !g_cancellable_is_cancelled (op->cancel))
        {
          op->retries++;
          send_retry (op, err);
          g_error_free (err);
          fp_device_identify (op->dev, op->gallery, op->cancel, NULL, NULL, NULL, on_confirm_identified, op);
          return;
        }
      op_finish (op, err);
      return;
    }
  if (!match)
    {
      if (++op->misses < RK_CONFIRM_MISSES && !g_cancellable_is_cancelled (op->cancel))
        {
          GError *e = g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED,
                                   "not one of your enrolled fingers - try again (%d of %d)",
                                   op->misses + 1, RK_CONFIRM_MISSES);
          send_retry (op, e);
          g_error_free (e);
          fp_device_identify (op->dev, op->gallery, op->cancel, NULL, NULL, NULL, on_confirm_identified, op);
          return;
        }
      op->err_code = RK_ERR_NO_MATCH;
      op_finish (op, g_error_new (G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                                  "confirmation failed: no enrolled finger of %s matched", op->username));
      return;
    }
  g_message ("%s for %s: confirmed with %s", op_names[op->kind], op->username,
             rk_finger_name (fp_print_get_finger (match)));
  ev = xpc_dictionary_create (NULL, NULL, 0);
  xpc_dictionary_set_string (ev, RK_KEY_EVENT, RK_EV_CONFIRMED);
  send_event (op, ev);
  op->confirm = FALSE;
  op->retries = 0;
  op_after_open (op);
}

static void
on_opened (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  GError *err = NULL;

  gboolean opened = fp_device_open_finish (FP_DEVICE (src), res, &err);
  if (op->kind == OP_VALIDITY)
    {
      /* Only the patched driver consumes the candidate. Never save on an
       * unsupported library, cancellation, failed open or session switch. */
      gboolean unused = g_object_steal_data (src, "ridgekey-validity-candidate") != NULL;
      ConsoleState cs = console_get_state ();
      op->opened = opened;
      if (opened && !unused && !g_cancellable_is_cancelled (op->cancel) &&
          !cs.locked && cs.uid == op->uid)
        {
          if (!validity_config_save (op->identity[0], op->identity[1], &err))
            op->err_code = RK_ERR_STORAGE;
        }
      else if (!err)
        err = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Identity not verified. Nothing saved.");
      op_finish (op, err);
      return;
    }
  if (!opened)
    {
      op_finish (op, err);
      return;
    }
  op->opened = TRUE;
  op_after_open (op);
}

static void
op_after_open (Op *op)
{
  if (op->confirm)
    {
      xpc_object_t ev = xpc_dictionary_create (NULL, NULL, 0);

      xpc_dictionary_set_string (ev, RK_KEY_EVENT, RK_EV_CONFIRM);
      send_event (op, ev);
      fp_device_identify (op->dev, op->gallery, op->cancel, NULL, NULL, NULL, on_confirm_identified, op);
      return;
    }

  switch (op->kind)
    {
    case OP_VALIDITY: g_assert_not_reached (); /* handled by on_opened */
    case OP_ENROLL:   op_run_enroll (op); break;
    case OP_VERIFY:
    case OP_IDENTIFY:
    case OP_UNLOCK:
    case OP_AUTHORIZE: op_run_identify (op); break;
    case OP_DELETE:   fp_device_delete_print (op->dev, op->old_print, op->cancel, on_deleted, op); break;
    case OP_PURGE:    purge_next (op); break;
    case OP_LISTEN:
      op->present_since = op->lifted_at = 0;
      fp_device_identify (op->dev, op->gallery, op->cancel, NULL, NULL, NULL, on_listen_identified, op);
      break;
    case OP_ACTIONS:
      {
        GError *err = NULL;

        if (!actions_save (op->uid, op->new_rules, &err))
          op->err_code = RK_ERR_STORAGE;
        else
          g_message ("uid %u: %u finger action(s) set for %s", (unsigned) op->req->caller,
                     op->new_rules->len, op->username);
        op_finish (op, err);           /* op_complete restarts listening with the new rules */
        break;
      }
    }
}

static FpDevice *
pick_device (void)
{
  GPtrArray *devs = ctx ? fp_context_get_devices (ctx) : NULL;   /* transfer none */

  return (devs && devs->len > 0) ? g_ptr_array_index (devs, 0) : NULL;
}

/* Resolve the target user of a request; replies and returns FALSE on error. */
static gboolean
resolve_user (Request *r, uid_t *uid, char **name)
{
  const char *u = xpc_dictionary_get_string (r->msg, RK_KEY_USER);
  struct passwd *pw = u ? getpwnam (u) : getpwuid (r->caller);

  if (!pw)
    {
      reply_error (r, RK_ERR_BAD_REQUEST, "unknown user '%s'", u ? u : "(caller)");
      return FALSE;
    }
  if (pw->pw_uid != r->caller && r->caller != 0)
    {
      reply_error (r, RK_ERR_PERMISSION, "only root can act on another user's prints");
      return FALSE;
    }
  *uid = pw->pw_uid;
  *name = g_strdup (pw->pw_name);
  return TRUE;
}

/* ------------------------------------------------------------------------------------------ */
/* password checks with a lockout (enroll/delete confirmation, password-set)                  */

typedef struct { gint fails; gint64 until; } PwState;
static GHashTable *pw_states;   /* uid -> PwState* */

/* Checks password for user uid. On failure replies (bad-password / locked-out) and returns FALSE. */
static gboolean
check_password (Request *r, uid_t uid, const char *user, const char *password)
{
  g_autoptr(GError) err = NULL;
  PwState *st;
  gint64 now = g_get_monotonic_time ();

  if (!pw_states)
    pw_states = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);
  st = g_hash_table_lookup (pw_states, GUINT_TO_POINTER (uid));
  if (st && st->until > now)
    {
      reply_error (r, RK_ERR_LOCKED_OUT, "too many wrong passwords - try again in %d s",
                   (int) ((st->until - now) / G_USEC_PER_SEC) + 1);
      return FALSE;
    }
  if (!password || !*password)
    {
      reply_error (r, RK_ERR_AUTH_REQUIRED, "missing password");
      return FALSE;
    }
  if (secret_validate (user, password, &err))
    {
      g_hash_table_remove (pw_states, GUINT_TO_POINTER (uid));
      return TRUE;
    }
  if (!st)
    {
      st = g_new0 (PwState, 1);
      g_hash_table_insert (pw_states, GUINT_TO_POINTER (uid), st);
    }
  if (++st->fails >= RK_PW_MAX_FAILS)
    {
      st->fails = 0;
      st->until = now + (gint64) RK_PW_LOCKOUT_SECONDS * G_USEC_PER_SEC;
      g_warning ("uid %u: %d wrong passwords for %s - locked for %d s", (unsigned) r->caller,
                 RK_PW_MAX_FAILS, user, RK_PW_LOCKOUT_SECONDS);
    }
  reply_error (r, g_error_matches (err, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED)
                  ? RK_ERR_BAD_PASSWORD : RK_ERR_FAILED, "%s", err->message);
  return FALSE;
}

/* Non-root callers must be an installed RidgeKey client for print / password management. */
static gboolean
require_trusted (Request *r, const char *what)
{
  g_autoptr(GError) err = NULL;
  g_autofree char *name = NULL;

  if (r->caller == 0)
    return TRUE;
  if (peer_is_trusted_client (r->conn, &name, &err))
    return TRUE;
  g_warning ("uid %u: %s refused: %s", (unsigned) r->caller, what, err->message);
  reply_error (r, RK_ERR_UNTRUSTED, "%s", err->message);
  return FALSE;
}

/* enroll / delete / actions-set: only installed clients, and only after confirming who is asking -
 * the user's password (checked now) or one of their enrolled fingers (op->confirm: matched
 * first, on the sensor). Root is exempt. Replies and returns FALSE on refusal. */
static gboolean
trusted_and_confirmed (Request *r, Op *op)
{
  const char *auth;

  if (!require_trusted (r, op_names[op->kind]))
    return FALSE;
  if (r->caller == 0)
    return TRUE;
  auth = xpc_dictionary_get_string (r->msg, RK_KEY_AUTH);
  if (auth && strcmp (auth, "finger") == 0)
    {
      op->gallery = store_load_user (op->uid);
      if (op->gallery->len == 0)
        {
          reply_error (r, RK_ERR_AUTH_REQUIRED,
                       "%s has no enrolled finger yet - confirm with your password", op->username);
          return FALSE;
        }
      op->confirm = TRUE;
      return TRUE;
    }
  if (auth && strcmp (auth, "password") == 0)
    return check_password (r, op->uid, op->username, xpc_dictionary_get_string (r->msg, RK_KEY_PASSWORD));
  reply_error (r, RK_ERR_AUTH_REQUIRED,
               "confirm with your password or an enrolled finger (auth = password | finger)");
  return FALSE;
}

/* actions-set: the "actions" array -> validated rules. Replies and returns FALSE on error. */
static gboolean
parse_rules (Request *r, GPtrArray **out)
{
  g_autoptr(GPtrArray) rules = g_ptr_array_new_with_free_func ((GDestroyNotify) rk_rule_free);
  xpc_object_t arr = xpc_dictionary_get_value (r->msg, RK_KEY_ACTIONS);
  size_t i, n;

  if (!arr || xpc_get_type (arr) != XPC_TYPE_ARRAY)
    {
      reply_error (r, RK_ERR_BAD_REQUEST, "missing \"actions\" array");
      return FALSE;
    }
  n = xpc_array_get_count (arr);
  if (n > RK_ACTIONS_MAX)
    {
      reply_error (r, RK_ERR_BAD_REQUEST, "at most %d finger actions", RK_ACTIONS_MAX);
      return FALSE;
    }
  for (i = 0; i < n; i++)
    {
      g_autoptr(GError) err = NULL;
      xpc_object_t d = xpc_array_get_value (arr, i);
      RkRule *rule = g_new0 (RkRule, 1);
      const char *gesture = xpc_get_type (d) == XPC_TYPE_DICTIONARY ? xpc_dictionary_get_string (d, RK_KEY_GESTURE) : NULL;

      if (xpc_get_type (d) == XPC_TYPE_DICTIONARY)
        {
          const char *sc = xpc_dictionary_get_string (d, RK_KEY_SHORTCUT);

          rule->finger = (FpFinger) rk_finger_from_name (xpc_dictionary_get_string (d, RK_KEY_FINGER));
          rule->hold = gesture && strcmp (gesture, "hold") == 0;
          rule->seconds = (guint) xpc_dictionary_get_int64 (d, RK_KEY_SECONDS);
          rule->taps = rule->hold ? 1 : (guint) MAX (1, xpc_dictionary_get_int64 (d, RK_KEY_TAPS));
          rule->action = g_strdup (xpc_dictionary_get_string (d, RK_KEY_ACTION));
          if (sc && *sc)
            rule->shortcut = g_strdup (sc);
        }
      if ((gesture && strcmp (gesture, "tap") != 0 && strcmp (gesture, "hold") != 0) ||
          !rk_rule_validate (rule, &err))
        {
          rk_rule_free (rule);
          reply_error (r, RK_ERR_BAD_REQUEST, "rule %zu: %s", i + 1, err ? err->message : "unknown gesture");
          return FALSE;
        }
      g_ptr_array_add (rules, rule);
    }
  {
    g_autoptr(GError) err = NULL;

    if (!actions_check_unique (rules, &err))
      {
        reply_error (r, RK_ERR_BAD_REQUEST, "%s - each finger and gesture can have one action", err->message);
        return FALSE;
      }
  }
  *out = g_steal_pointer (&rules);
  return TRUE;
}

static gboolean
prepare_validity (Request *r, Op *op, FpDevice *dev)
{
  ConsoleState cs = console_get_state ();
  const char *id = xpc_dictionary_get_string (r->msg, RK_KEY_DEVICE_ID);

  if (g_strcmp0 (fp_device_get_driver (dev), "validity") || !id ||
      g_strcmp0 (id, fp_device_get_device_id (dev)))
    {
      reply_error (r, RK_ERR_NO_DEVICE, "The selected Validity reader is no longer available.");
      return FALSE;
    }
  if (!require_trusted (r, "validity-verify"))
    return FALSE;
  if (cs.locked || cs.uid != r->caller || op->uid != r->caller || !user_is_admin (op->uid))
    {
      reply_error (r, RK_ERR_PERMISSION, "Sign in with a local administrator account.");
      return FALSE;
    }
  if (!g_str_equal (validity_config_state (), "missing"))
    {
      reply_error (r, RK_ERR_STORAGE, "An identity already exists. Nothing was overwritten.");
      return FALSE;
    }
  const char *fields[] = { RK_KEY_PRODUCT_NAME, RK_KEY_PRODUCT_SERIAL };
  for (guint i = 0; i < G_N_ELEMENTS (fields); i++)
    {
      const char *value = xpc_dictionary_get_string (r->msg, fields[i]);
      if (!validity_field_valid (value) || !*g_strstrip ((op->identity[i] = g_strdup (value))))
        {
          reply_error (r, RK_ERR_BAD_REQUEST, "Enter both original values, up to 255 bytes each.");
          return FALSE;
        }
    }
  return check_password (r, op->uid, op->username, xpc_dictionary_get_string (r->msg, RK_KEY_PASSWORD));
}

/* Returns the started operation (now `current`), or NULL after replying with an error. */
static Op *
start_op (Request *r, OpKind kind)
{
  Op *op;
  FpDevice *dev;
  guint timeout = RK_TIMEOUT_DELETE;
  int finger = 0;

  if (current)
    {
      reply_error (r, RK_ERR_BUSY, "the sensor is busy with another request");
      request_free (r);
      return NULL;
    }

  op = g_new0 (Op, 1);
  op->kind = kind;
  op->req = r;

  if (kind == OP_IDENTIFY || kind == OP_PURGE || kind == OP_AUTHORIZE)
    {
      if (r->caller != 0)
        {
          reply_error (r, RK_ERR_PERMISSION, "%s is only available to root", op_names[kind]);
          op_free (op);
          return NULL;
        }
      op->username = g_strdup (kind == OP_AUTHORIZE ? "(administrators)" : "(all users)");
    }
  else if (!resolve_user (r, &op->uid, &op->username))
    {
      op_free (op);
      return NULL;
    }

  if (kind == OP_ENROLL || kind == OP_DELETE)
    {
      finger = rk_finger_from_name (xpc_dictionary_get_string (r->msg, RK_KEY_FINGER));
      if (!finger)
        {
          reply_error (r, RK_ERR_BAD_REQUEST, "missing or unknown finger name");
          op_free (op);
          return NULL;
        }
      op->finger = (FpFinger) finger;

      if (!trusted_and_confirmed (r, op))
        {
          op_free (op);
          return NULL;
        }
    }

  /* finger actions: parsed now, saved once confirmed (at once after a password / for root) */
  if (kind == OP_ACTIONS)
    {
      g_autoptr(GError) err = NULL;

      if (!parse_rules (r, &op->new_rules) || !trusted_and_confirmed (r, op))
        {
          op_free (op);
          return NULL;
        }
      if (!op->confirm)
        {
          if (!actions_save (op->uid, op->new_rules, &err))
            reply_error (r, RK_ERR_STORAGE, "%s", err->message);
          else
            {
              xpc_object_t reply = reply_new (r);

              g_message ("uid %u: %u finger action(s) set for %s", (unsigned) r->caller,
                         op->new_rules->len, op->username);
              xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
              xpc_dictionary_set_string (reply, RK_KEY_USER, op->username);
              reply_send (r, reply);
            }
          op_free (op);
          listen_schedule (500);          /* pick up the new rules */
          return NULL;
        }
    }

  switch (kind)
    {
    case OP_ENROLL:
      op->old_print = store_load (op->uid, op->finger, NULL);   /* NULL if none */
      timeout = RK_TIMEOUT_ENROLL;
      break;

    case OP_ACTIONS:                 /* only the finger confirmation needs the sensor */
      timeout = RK_TIMEOUT_DELETE;
      break;

    case OP_VALIDITY:                /* only open and close the reader */
    case OP_LISTEN:                  /* never started through start_op */
      break;

    case OP_DELETE:
      {
        g_autoptr(GError) err = NULL;

        op->old_print = store_load (op->uid, op->finger, &err);
        if (!op->old_print)
          {
            reply_error (r, RK_ERR_NOT_FOUND, "no RidgeKey print for %s / %s",
                         op->username, rk_finger_name (finger));
            op_free (op);
            return NULL;
          }
        break;
      }

    case OP_VERIFY:
    case OP_IDENTIFY:
    case OP_UNLOCK:
      {
        gint64 t = xpc_dictionary_get_int64 (r->msg, RK_KEY_TIMEOUT);

        op->gallery = kind == OP_IDENTIFY ? store_load_all () : store_load_user (op->uid);
        if (op->gallery->len == 0)
          {
            reply_error (r, RK_ERR_NO_PRINTS, "no enrolled RidgeKey prints for %s", op->username);
            op_free (op);
            return NULL;
          }
        timeout = (t > 0) ? (guint) MIN (t, RK_TIMEOUT_MATCH_MAX) : RK_TIMEOUT_MATCH_DEF;
        break;
      }

    case OP_AUTHORIZE:
      {
        gint64 t = xpc_dictionary_get_int64 (r->msg, RK_KEY_TIMEOUT);
        GPtrArray *all = store_load_all ();
        guint i;

        /* Only administrators who have a stored password can approve - match nobody else. */
        op->gallery = g_ptr_array_new_with_free_func (g_object_unref);
        for (i = 0; i < all->len; i++)
          {
            FpPrint *p = g_ptr_array_index (all, i);
            uid_t uid = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (p), RK_PRINT_UID_KEY));
            struct passwd *pwd = getpwuid (uid);

            if (pwd && user_is_admin (uid) && secret_exists (pwd->pw_name))
              g_ptr_array_add (op->gallery, g_object_ref (p));
          }
        g_ptr_array_unref (all);
        if (op->gallery->len == 0)
          {
            reply_error (r, RK_ERR_NO_PRINTS,
                         "no administrator has both enrolled prints and a stored password");
            op_free (op);
            return NULL;
          }
        op->right = g_strdup (xpc_dictionary_get_string (r->msg, RK_KEY_RIGHT) ?: "?");
        op->client = g_strdup (xpc_dictionary_get_string (r->msg, RK_KEY_CLIENT));
        op->client_pid = xpc_dictionary_get_int64 (r->msg, RK_KEY_CLIENT_PID);
        timeout = (t > 0) ? (guint) MIN (t, RK_TIMEOUT_MATCH_MAX) : RK_TIMEOUT_AUTHORIZE;
        break;
      }

    case OP_PURGE:
      op->gallery = store_load_all ();
      if (op->gallery->len == 0)
        {
          xpc_object_t reply = reply_new (r);

          xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
          xpc_dictionary_set_int64 (reply, RK_KEY_DELETED, 0);
          reply_send (r, reply);
          op_free (op);
          return NULL;
        }
      break;
    }

  dev = pick_device ();
  if (!dev)
    {
      reply_error (r, RK_ERR_NO_DEVICE, "no supported fingerprint sensor found");
      op_free (op);
      return NULL;
    }

  if (kind == OP_VALIDITY)
    {
      if (!prepare_validity (r, op, dev))
        {
          op_free (op);
          return NULL;
        }
      g_object_set_data (G_OBJECT (dev), "ridgekey-validity-candidate", op->identity);
    }
  g_message ("uid %u: %s for %s", (unsigned) r->caller, op_names[kind], op->username);
  op->dev = dev;
  op->reply = reply_new (r);
  op->cancel = g_cancellable_new ();
  op->timeout_id = g_timeout_add_seconds (timeout, on_timeout, op);
  op->finger_handler = g_signal_connect (dev, "notify::finger-status",
                                         G_CALLBACK (on_finger_status), op);
  current = op;
  fp_device_open (dev, op->cancel, on_opened, op);
  return op;
}

/* ------------------------------------------------------------------------------------------ */
/* finger actions: listen while the sensor is idle                                             */
/*                                                                                            */
/* No polling: the sensor waits for a finger in its own firmware and the USB transfer completes */
/* when one lands. Any request that needs the sensor cancels the listener first (deferred).    */

static xpc_connection_t agent_conn;     /* the verified agent of agent_uid, for action events */
static uid_t            agent_uid = RK_NO_CONSOLE_USER;
static guint            listen_timer;

/* Waits nobody is actively using: the finger-action listener and the lock-screen unlock. */
static gboolean
op_is_background (const Op *op)
{
  return op && (op->kind == OP_LISTEN || op->kind == OP_UNLOCK);
}

static gboolean
listen_watchdog_fire (gpointer unused)
{
  Op *op = current;

  listen_watchdog = 0;
  if (!op_is_background (op))
    return G_SOURCE_REMOVE;
  /* The cancelled identify never returned: the USB handle is dead (typically after wake).
   * Give up on it - its callbacks only clean up later - and reopen the sensor. */
  g_warning ("the sensor did not stop %s within %d s - reopening it", op_names[op->kind],
             RK_LISTEN_STOP_WAIT);
  op->abandoned = TRUE;
  if (op->req && op->reply)          /* the agent gets its answer now and asks again later */
    {
      xpc_dictionary_set_bool (op->reply, RK_KEY_OK, false);
      /* busy, not cancelled: the agent treats "cancelled" as "I cancelled it" and stops */
      xpc_dictionary_set_string (op->reply, RK_KEY_ERROR, RK_ERR_BUSY);
      xpc_dictionary_set_string (op->reply, RK_KEY_MESSAGE, "the sensor stopped responding - try again");
      xpc_connection_send_message (op->req->conn, op->reply);
    }
  if (!stale_contexts)
    stale_contexts = g_ptr_array_new_with_free_func (g_object_unref);
  g_ptr_array_add (stale_contexts, g_object_ref (ctx));
  current = NULL;
  if (sleep_ack_pending)
    {
      sleep_ack_pending = FALSE;
      rk_power_sleep_ready ();
    }
  if (quitting)
    {
      g_main_loop_quit (loop);
      return G_SOURCE_REMOVE;
    }
  if (asleep)
    reset_pending = TRUE;            /* reopen after wake */
  else
    sensor_reset ("after a stuck listener");
  resume_after_reset ();
  return G_SOURCE_REMOVE;
}

/* Cancels the listener (or, before sleep, the unlock wait); if it does not finish in time,
 * listen_watchdog_fire takes over. */
static void
background_cancel (void)
{
  if (!op_is_background (current))
    return;
  g_cancellable_cancel (current->cancel);
  if (!listen_watchdog)
    listen_watchdog = g_timeout_add_seconds (RK_LISTEN_STOP_WAIT, listen_watchdog_fire, NULL);
}

static void
listen_cancel (void)
{
  if (!current || current->kind != OP_LISTEN)
    return;
  g_cancellable_cancel (current->cancel);
  if (!listen_watchdog)
    listen_watchdog = g_timeout_add_seconds (RK_LISTEN_STOP_WAIT, listen_watchdog_fire, NULL);
}

static void
listen_stop (void)
{
  if (listen_timer)
    {
      g_source_remove (listen_timer);
      listen_timer = 0;
    }
  listen_cancel ();
}

/* ------------------------------------------------------------------------------------------ */
/* reopening the sensor (sleep/wake)                                                          */

/* Replaces the libfprint context - a fresh libusb context and device list, the same as a
 * daemon restart. Only call when no sensor handle is open. Enumeration runs the main loop;
 * requests arriving meanwhile wait in `deferred` (see handle_request). */
static void
sensor_reset (const char *why)
{
  FpContext *old = ctx;
  GPtrArray *devs;

  reset_pending = FALSE;
  if (reset_timer)
    {
      g_source_remove (reset_timer);
      reset_timer = 0;
    }
  resetting = TRUE;
  ctx = fp_context_new ();
  g_clear_object (&old);
  devs = fp_context_get_devices (ctx);
  resetting = FALSE;
  listen_failures = 0;
  g_message ("sensor reopened (%s): %s", why,
             devs && devs->len ? fp_device_get_name (g_ptr_array_index (devs, 0)) : "no sensor found");
}

static gboolean
reset_try (gpointer unused)
{
  reset_timer = 0;
  if (!reset_pending || asleep)
    return G_SOURCE_REMOVE;
  if (current)
    {
      /* Never under a running identify/enroll/delete: op_complete reopens when it ends.
       * The listener is the exception - it is what holds the stale handle. */
      listen_cancel ();
      return G_SOURCE_REMOVE;
    }
  sensor_reset ("after wake");
  if (fast_wake_009a && !asleep && !pick_device ())
    {
      /* Keep waiting requests queued if USB was not ready on the first probe. */
      fast_wake_009a = FALSE;
      wake_retry_009a = TRUE;
      reset_pending = TRUE;
      g_message ("wake: 009a not ready, retrying in %d ms", RK_WAKE_SETTLE_MS);
      reset_timer = g_timeout_add (RK_WAKE_SETTLE_MS, reset_try, NULL);
      return G_SOURCE_REMOVE;
    }
  fast_wake_009a = FALSE;
  wake_retry_009a = FALSE;
  resume_after_reset ();
  return G_SOURCE_REMOVE;
}

static void
on_will_sleep (gpointer unused)
{
  GPtrArray *devices = resetting || !ctx ? NULL : fp_context_get_devices (ctx);
  FpDevice *only = devices && devices->len == 1 ? g_ptr_array_index (devices, 0) : NULL;

  asleep = TRUE;
  wake_retry_009a = FALSE;
  fast_wake_009a = only && g_str_equal (fp_device_get_driver (only), "validity") &&
                   g_object_get_data (G_OBJECT (only), "ridgekey-06cb-009a");
  if (listen_timer)
    {
      g_source_remove (listen_timer);
      listen_timer = 0;
    }
  if (fast_wake_009a && current && current->dev == only &&
      (current->kind == OP_VERIFY || current->kind == OP_IDENTIFY))
    {
      /* Let the driver stop capture before USB disappears. Never replay a match. */
      g_message ("sleep: cancelling 009a %s before suspend", op_names[current->kind]);
      sleep_ack_pending = TRUE;
      g_cancellable_cancel (current->cancel);
    }
  else if (op_is_background (current))
    {
      g_message ("sleep: releasing the sensor (%s)", op_names[current->kind]);
      if (current->kind == OP_UNLOCK)
        current->err_code = RK_ERR_BUSY;   /* the agent asks again; that request waits for wake */
      sleep_ack_pending = TRUE;      /* acknowledged in op_complete / the watchdog */
      background_cancel ();
    }
  else
    {
      if (current)
        g_message ("sleep: %s is running; it ends by itself", op_names[current->kind]);
      release_sleep_context ();
      rk_power_sleep_ready ();
    }
}

static void
on_did_wake (gpointer unused)
{
  guint delay_ms = fast_wake_009a && !current ? 0 : RK_WAKE_SETTLE_MS;

  /* The sleep acknowledgement has a bounded wait. Never release a new
   * wake context or acknowledge a later sleep from a stale callback. */
  g_clear_handle_id (&sleep_release_id, g_source_remove);
  asleep = FALSE;
  reset_pending = TRUE;
  g_message ("wake: reopening the sensor in %u ms", delay_ms);
  if (reset_timer)
    g_source_remove (reset_timer);
  reset_timer = g_timeout_add (delay_ms, reset_try, NULL);
}

static gboolean
listen_try (gpointer data)
{
  ConsoleState cs = console_get_state ();
  struct passwd *pw;
  FpDevice *dev;
  Op *op;
  g_autoptr(GPtrArray) rules = NULL;
  g_autoptr(GPtrArray) gallery = NULL;

  listen_timer = 0;
  if (current || quitting || asleep || wake_retry_009a || resetting || !g_queue_is_empty (&deferred))
    return G_SOURCE_REMOVE;
  if (reset_pending)
    {
      sensor_reset ("before listening");
      if (!g_queue_is_empty (&deferred))
        {
          resume_after_reset ();          /* requests first; listening resumes after them */
          return G_SOURCE_REMOVE;
        }
    }
  if (cs.uid == RK_NO_CONSOLE_USER || cs.locked || !agent_conn || agent_uid != cs.uid)
    return G_SOURCE_REMOVE;
  rules = actions_load (cs.uid);
  if (rules->len == 0)
    return G_SOURCE_REMOVE;
  gallery = store_load_user (cs.uid);
  pw = getpwuid (cs.uid);
  dev = pick_device ();
  if (gallery->len == 0 || !pw || !dev)
    return G_SOURCE_REMOVE;

  op = g_new0 (Op, 1);
  op->kind = OP_LISTEN;
  op->uid = cs.uid;
  op->username = g_strdup (pw->pw_name);
  op->gallery = g_steal_pointer (&gallery);
  op->rules = g_steal_pointer (&rules);
  op->dev = dev;
  op->cancel = g_cancellable_new ();
  op->finger_handler = g_signal_connect (dev, "notify::finger-status", G_CALLBACK (on_finger_status), op);
  current = op;
  fp_device_open (dev, op->cancel, on_opened, op);
  return G_SOURCE_REMOVE;
}

static void
listen_schedule (guint delay_ms)
{
  if (listen_timer)
    g_source_remove (listen_timer);
  listen_timer = g_timeout_add (delay_ms, listen_try, NULL);
}

static void
send_action (Op *op, const RkRule *rule, double held, FpFinger finger)
{
  if (op->abandoned)
    return;
  xpc_object_t ev;

  if (!agent_conn || agent_uid != op->uid)
    return;
  ev = xpc_dictionary_create (NULL, NULL, 0);
  xpc_dictionary_set_string (ev, RK_KEY_EVENT, RK_EV_ACTION);
  xpc_dictionary_set_string (ev, RK_KEY_ACTION, rule->action);
  if (rule->shortcut)
    xpc_dictionary_set_string (ev, RK_KEY_SHORTCUT, rule->shortcut);
  xpc_dictionary_set_string (ev, RK_KEY_FINGER, rk_finger_name (finger));
  xpc_dictionary_set_string (ev, RK_KEY_GESTURE, rule->hold ? "hold" : "tap");
  xpc_dictionary_set_int64 (ev, RK_KEY_TAPS, rule->hold ? 1 : rule->taps);
  xpc_dictionary_set_double (ev, RK_KEY_HELD, held);
  xpc_connection_send_message (agent_conn, ev);
  xpc_release (ev);
}

static void
listen_identify_again (Op *op)
{
  op->present_since = op->lifted_at = 0;
  fp_device_identify (op->dev, op->gallery, op->cancel, NULL, NULL, NULL, on_listen_identified, op);
}

/* The tap window closed (or the highest tap count was reached): act, then end this round. */
static gboolean
tap_fire (gpointer data)
{
  Op *op = data;
  const RkRule *rule = actions_pick (op->rules, op->tap_finger, 0.0, op->taps);

  op->tap_timer = 0;
  if (rule)
    {
      g_message ("action: %u x tap %s -> %s%s%s", op->taps, rk_finger_name (op->tap_finger), rule->action,
                 rule->shortcut ? " " : "", rule->shortcut ? rule->shortcut : "");
      send_action (op, rule, 0.0, op->tap_finger);
    }
  else
    g_message ("action: %u x tap %s - no rule", op->taps, rk_finger_name (op->tap_finger));
  op->taps = 0;
  g_cancellable_cancel (op->cancel);          /* ends the waiting identify; listening restarts */
  return G_SOURCE_REMOVE;
}

static void
tap_arm (Op *op)
{
  if (op->tap_timer)
    g_source_remove (op->tap_timer);
  if (op->taps >= actions_max_taps (op->rules, op->tap_finger))
    op->tap_timer = g_idle_add (tap_fire, op);                /* nothing more to wait for */
  else
    op->tap_timer = g_timeout_add (RK_TAP_WINDOW_MS, tap_fire, op);
}

static void
on_listen_identified (GObject *src, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  GError *err = NULL;
  g_autoptr(FpPrint) match = NULL;
  g_autoptr(FpPrint) scanned = NULL;
  gboolean ok = fp_device_identify_finish (FP_DEVICE (src), res, &match, &scanned, &err);

  /* Counting taps: the extra touches need no match, only "finger on" edges (on_finger_status).
   * Keep a capture running so the sensor keeps reporting them. */
  if (op->taps > 0)
    {
      if (!ok && (g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
                  (err->domain != FP_DEVICE_RETRY)))
        {
          op_finish (op, err);
          return;
        }
      g_clear_error (&err);
      listen_identify_again (op);
      return;
    }

  if (!ok)
    {
      if (err->domain == FP_DEVICE_RETRY && !g_cancellable_is_cancelled (op->cancel))
        {
          g_error_free (err);           /* a smudge: just keep listening */
          listen_identify_again (op);
          return;
        }
      if (!g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        listen_failures++;            /* back off below (e.g. the sensor went away in sleep) */
      op_finish (op, err);
      return;
    }
  listen_failures = 0;
  if (match)
    {
      FpFinger finger = fp_print_get_finger (match);
      gint64 end = op->lifted_at ? op->lifted_at : g_get_monotonic_time ();
      double held = op->present_since ? (end - op->present_since) / (double) G_USEC_PER_SEC : 0.0;
      const RkRule *rule;

      /* a short touch on a finger with double/triple rules: count the next quick taps first */
      if (!actions_is_hold (op->rules, finger, held) && actions_max_taps (op->rules, finger) > 1)
        {
          op->taps = 1;
          op->tap_finger = finger;
          if (!op->finger_on)
            tap_arm (op);                     /* already lifted (Synaptics: match after lift) */
          listen_identify_again (op);
          return;
        }
      rule = actions_pick (op->rules, finger, held, 1);
      if (rule)
        {
          g_message ("action: %s %s (%.1f s) -> %s%s%s", rule->hold ? "hold" : "tap",
                     rk_finger_name (finger), held, rule->action,
                     rule->shortcut ? " " : "", rule->shortcut ? rule->shortcut : "");
          send_action (op, rule, held, finger);
        }
    }
  op_finish (op, NULL);
}

/* ------------------------------------------------------------------------------------------ */
/* immediate requests                                                                          */

static void
do_status (Request *r)
{
  xpc_object_t reply = reply_new (r);
  FpDevice *dev = pick_device ();

  xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
  xpc_dictionary_set_string (reply, RK_KEY_VERSION, RK_VERSION);
  xpc_dictionary_set_bool (reply, RK_KEY_BUSY, current != NULL && current->kind != OP_LISTEN);
  xpc_dictionary_set_bool (reply, RK_KEY_LISTENING, current != NULL && current->kind == OP_LISTEN);
  xpc_dictionary_set_string (reply, RK_KEY_DEVICE, dev ? fp_device_get_name (dev) : "");
  if (dev)
    {
      xpc_dictionary_set_string (reply, RK_KEY_DRIVER, fp_device_get_driver (dev));
      if (g_strcmp0 (fp_device_get_driver (dev), "validity") == 0)
        xpc_dictionary_set_string (reply, RK_KEY_VALIDITY_STATE, validity_config_state ());
      xpc_dictionary_set_string (reply, RK_KEY_DEVICE_ID, fp_device_get_device_id (dev));
      xpc_dictionary_set_int64 (reply, RK_KEY_STAGES, fp_device_get_nr_enroll_stages (dev));
    }
  {
    ConsoleState cs = console_get_state ();
    struct passwd *pw = cs.uid != RK_NO_CONSOLE_USER ? getpwuid (cs.uid) : NULL;

    xpc_dictionary_set_string (reply, RK_KEY_CONSOLE_USER, pw ? pw->pw_name : "");
    xpc_dictionary_set_bool (reply, RK_KEY_SCREEN_LOCKED, cs.locked);
  }
  reply_send (r, reply);
}

static void
do_list (Request *r)
{
  uid_t uid;
  g_autofree char *name = NULL;
  g_autoptr(GArray) fingers = NULL;
  xpc_object_t reply, arr;
  guint i;

  if (!resolve_user (r, &uid, &name))
    return;
  fingers = store_list_fingers (uid);
  reply = reply_new (r);
  arr = xpc_array_create (NULL, 0);
  for (i = 0; i < fingers->len; i++)
    xpc_array_set_string (arr, XPC_ARRAY_APPEND, rk_finger_name ((int) g_array_index (fingers, guint, i)));
  xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
  xpc_dictionary_set_string (reply, RK_KEY_USER, name);
  xpc_dictionary_set_value (reply, RK_KEY_FINGERS, arr);
  xpc_dictionary_set_bool (reply, RK_KEY_PASSWORD_STORED, secret_exists (name));
  xpc_release (arr);
  reply_send (r, reply);
}

static void
do_password_set (Request *r)
{
  uid_t uid;
  g_autofree char *name = NULL;
  g_autoptr(GError) err = NULL;
  const char *password = xpc_dictionary_get_string (r->msg, RK_KEY_PASSWORD);
  xpc_object_t reply;

  if (!resolve_user (r, &uid, &name))
    return;
  if (!require_trusted (r, "password-set"))
    return;
  if (!password || !*password)
    {
      reply_error (r, RK_ERR_BAD_REQUEST, "missing password");
      return;
    }
  if (!check_password (r, uid, name, password))
    return;
  if (!secret_store (name, password, &err))
    {
      reply_error (r, RK_ERR_STORAGE, "%s", err->message);
      return;
    }
  /* Read it back: proves the keychain ACL lets ridgekeyd read the item without a prompt. */
  {
    char *back = secret_load (name, &err);
    gboolean same = back && strcmp (back, password) == 0;

    secret_free (back);
    if (!same)
      {
        secret_clear (name, NULL);
        reply_error (r, RK_ERR_STORAGE, "stored password could not be read back: %s",
                     err ? err->message : "content differs");
        return;
      }
  }
  g_message ("uid %u: stored the login password of %s", (unsigned) r->caller, name);
  reply = reply_new (r);
  xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
  xpc_dictionary_set_string (reply, RK_KEY_USER, name);
  reply_send (r, reply);
}

static void
do_agent_hello (Request *r)
{
  g_autoptr(GError) err = NULL;
  uid_t euid = 0;
  pid_t pid = 0;
  xpc_object_t reply;

  if (!peer_is_agent (r->conn, &euid, &pid, &err))
    {
      g_warning ("agent check FAILED for pid %d (uid %u): %s", (int) pid, (unsigned) euid, err->message);
      reply_error (r, RK_ERR_PERMISSION, "%s", err->message);
      return;
    }
  g_message ("agent verified: pid %d, uid %u", (int) pid, (unsigned) euid);
  /* Keep this connection: finger actions are sent to the agent of the console user. */
  if (agent_conn)
    xpc_release (agent_conn);
  agent_conn = xpc_retain (r->conn);
  agent_uid = euid;
  listen_schedule (1000);
  reply = reply_new (r);
  xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
  reply_send (r, reply);
}

/* Only the verified agent, for the console user, while the screen is locked. */
static void
do_unlock (Request *r)
{
  g_autoptr(GError) err = NULL;
  uid_t euid = 0;
  pid_t pid = 0;
  ConsoleState cs;
  struct passwd *pw;

  if (!peer_is_agent (r->conn, &euid, &pid, &err))
    {
      g_warning ("unlock refused for pid %d: %s", (int) pid, err->message);
      reply_error (r, RK_ERR_PERMISSION, "%s", err->message);
      request_free (r);
      return;
    }
  cs = console_get_state ();
  if (cs.uid != euid || !cs.locked)
    {
      reply_error (r, RK_ERR_NOT_LOCKED, "the screen is not locked for uid %u", (unsigned) euid);
      request_free (r);
      return;
    }
  pw = getpwuid (euid);
  if (!pw || !secret_exists (pw->pw_name))
    {
      reply_error (r, RK_ERR_NO_PASSWORD, "no stored password - run: ridgekeyctl password set");
      request_free (r);
      return;
    }
  start_op (r, OP_UNLOCK);
}

/* Only root (the authorization plugin runs as root in authorizationhost), and only with someone
 * at the console with the screen unlocked - admin dialogs are for the person at the Mac. */
static void
do_authorize (Request *r)
{
  ConsoleState cs = console_get_state ();
  const char *right = xpc_dictionary_get_string (r->msg, RK_KEY_RIGHT);
  const char *client = xpc_dictionary_get_string (r->msg, RK_KEY_CLIENT);
  g_autofree char *app = NULL, *msg = NULL;
  Op *op;

  if (r->caller != 0)
    {
      reply_error (r, RK_ERR_PERMISSION, "authorize is only available to root");
      request_free (r);
      return;
    }
  if (cs.uid == RK_NO_CONSOLE_USER || cs.uid < 500 || cs.locked)
    {
      reply_error (r, RK_ERR_NO_CONSOLE, "nobody is at the console with the screen unlocked");
      request_free (r);
      return;
    }
  {
    gint64 pid = xpc_dictionary_get_int64 (r->msg, RK_KEY_CLIENT_PID);

    g_message ("authorize: %s requested by %s (pid %lld, submitted by pid %lld)", right ?: "?", client ?: "?",
               (long long) pid, (long long) xpc_dictionary_get_int64 (r->msg, RK_KEY_CALLER_PID));
    if (reuse_matches (client, pid, cs.uid))
      {
        g_autoptr(GError) err = NULL;
        struct passwd *pwd = getpwnam (reuse.user);
        char *pw = (pwd && user_is_admin (pwd->pw_uid)) ? secret_load (reuse.user, &err) : NULL;

        if (pw && secret_validate (reuse.user, pw, NULL))
          {
            xpc_object_t reply = reply_new (r);

            reuse.uses++;
            xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
            xpc_dictionary_set_bool (reply, RK_KEY_REUSED, true);
            xpc_dictionary_set_string (reply, RK_KEY_USER, reuse.user);
            xpc_dictionary_set_string (reply, RK_KEY_PASSWORD, pw);
            secret_free (pw);
            g_message ("authorize: %s approved for %s from the touch %.1fs ago (follow-up %d of %d)",
                       right ?: "?", reuse.user,
                       (g_get_monotonic_time () - reuse.when) / (double) G_USEC_PER_SEC,
                       reuse.uses, RK_REUSE_MAX);
            reply_send (r, reply);
            request_free (r);
            return;
          }
        if (pw)
          secret_free (pw);
        reuse_clear ("stored password no longer valid");
      }
  }
  op = start_op (r, OP_AUTHORIZE);
  if (!op)
    return;

  /* "/System/Applications/System Settings.app" -> "System Settings" */
  if (client && *client)
    {
      app = g_path_get_basename (client);
      if (g_str_has_suffix (app, ".app"))
        app[strlen (app) - 4] = '\0';
    }
  msg = g_strdup_printf ("Touch the fingerprint sensor to approve.\n\n%s%s%s\n\n"
                         "Or choose Use Password.",
                         app ? app : "", app ? " - " : "", right ? right : "administrator access");
  op->prompt = prompt_show ("RidgeKey", msg, "Use Password",
                            (guint) xpc_dictionary_get_int64 (r->msg, RK_KEY_TIMEOUT) ?: RK_TIMEOUT_AUTHORIZE,
                            op->cancel);
}

static void
do_actions_get (Request *r)
{
  uid_t uid;
  g_autofree char *name = NULL;
  g_autoptr(GPtrArray) rules = NULL;
  xpc_object_t reply, arr;
  guint i;

  if (!resolve_user (r, &uid, &name))
    return;
  rules = actions_load (uid);
  arr = xpc_array_create (NULL, 0);
  for (i = 0; i < rules->len; i++)
    {
      const RkRule *rule = g_ptr_array_index (rules, i);
      xpc_object_t d = xpc_dictionary_create (NULL, NULL, 0);

      xpc_dictionary_set_string (d, RK_KEY_FINGER, rk_finger_name (rule->finger));
      xpc_dictionary_set_string (d, RK_KEY_GESTURE, rule->hold ? "hold" : "tap");
      xpc_dictionary_set_int64 (d, RK_KEY_SECONDS, rule->hold ? rule->seconds : 0);
      xpc_dictionary_set_int64 (d, RK_KEY_TAPS, rule->hold ? 1 : rule->taps);
      xpc_dictionary_set_string (d, RK_KEY_ACTION, rule->action);
      xpc_dictionary_set_string (d, RK_KEY_SHORTCUT, rule->shortcut ? rule->shortcut : "");
      xpc_array_append_value (arr, d);
      xpc_release (d);
    }
  reply = reply_new (r);
  xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
  xpc_dictionary_set_string (reply, RK_KEY_USER, name);
  xpc_dictionary_set_value (reply, RK_KEY_ACTIONS, arr);
  xpc_release (arr);
  reply_send (r, reply);
}

static void
do_password_check (Request *r)
{
  uid_t uid;
  g_autofree char *name = NULL;
  g_autoptr(GError) err = NULL;
  char *pw;
  gboolean valid = FALSE;
  xpc_object_t reply;

  if (!resolve_user (r, &uid, &name))
    return;
  pw = secret_load (name, &err);
  if (!pw && !g_error_matches (err, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    {
      reply_error (r, RK_ERR_STORAGE, "%s", err->message);
      return;
    }
  if (pw)
    {
      g_autoptr(GError) verr = NULL;

      valid = secret_validate (name, pw, &verr);
      if (!valid)
        g_message ("stored password of %s no longer valid: %s", name, verr->message);
      secret_free (pw);
    }
  reply = reply_new (r);
  xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
  xpc_dictionary_set_string (reply, RK_KEY_USER, name);
  xpc_dictionary_set_bool (reply, RK_KEY_PASSWORD_STORED, pw != NULL || valid);
  xpc_dictionary_set_bool (reply, RK_KEY_PASSWORD_VALID, valid);
  reply_send (r, reply);
}

static void
do_password_clear (Request *r)
{
  uid_t uid;
  g_autofree char *name = NULL;
  g_autoptr(GError) err = NULL;
  xpc_object_t reply;

  if (!resolve_user (r, &uid, &name))
    return;
  if (!require_trusted (r, "password-clear"))
    return;
  if (!secret_clear (name, &err))
    {
      reply_error (r, RK_ERR_STORAGE, "%s", err->message);
      return;
    }
  g_message ("uid %u: removed the stored password of %s", (unsigned) r->caller, name);
  reply = reply_new (r);
  xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
  xpc_dictionary_set_string (reply, RK_KEY_USER, name);
  reply_send (r, reply);
}

/* Removes conn's requests that are still waiting (e.g. while asleep); answers them if asked. */
static guint
drop_deferred (xpc_connection_t conn, gboolean answer)
{
  GList *l = deferred.head;
  guint n = 0;

  while (l)
    {
      GList *next = l->next;
      Request *d = l->data;

      if (d->conn == conn)
        {
          if (answer)
            reply_error (d, RK_ERR_CANCELLED, "cancelled before it started");
          request_free (d);
          g_queue_delete_link (&deferred, l);
          n++;
        }
      l = next;
    }
  return n;
}

static void
do_cancel (Request *r)
{
  xpc_object_t reply;
  guint dropped = drop_deferred (r->conn, TRUE);

  if (!current || !current->req || (current->req->conn != r->conn && r->caller != 0))
    {
      if (dropped)
        {
          reply = reply_new (r);
          xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
          reply_send (r, reply);
        }
      else
        reply_error (r, RK_ERR_NOT_FOUND, "no operation of yours is running");
      return;
    }
  g_cancellable_cancel (current->cancel);
  reply = reply_new (r);
  xpc_dictionary_set_bool (reply, RK_KEY_OK, true);
  reply_send (r, reply);
}

/* Main thread: dispatch one request. Takes ownership of r. */
static gboolean
handle_request (gpointer data)
{
  Request *r = data;
  const char *op = xpc_dictionary_get_string (r->msg, RK_KEY_OP);
  gboolean sensor = op &&
      (strcmp (op, RK_OP_VALIDITY_VERIFY) == 0 ||
       strcmp (op, RK_OP_ENROLL) == 0 || strcmp (op, RK_OP_VERIFY) == 0 ||
       strcmp (op, RK_OP_IDENTIFY) == 0 || strcmp (op, RK_OP_DELETE) == 0 ||
       strcmp (op, RK_OP_PURGE) == 0 || strcmp (op, RK_OP_UNLOCK) == 0 ||
       strcmp (op, RK_OP_AUTHORIZE) == 0 || strcmp (op, RK_OP_ACTIONS_SET) == 0);

  /* The sensor is being reopened (this runs inside its enumeration): wait for it. */
  if (resetting)
    {
      g_queue_push_tail (&deferred, r);
      return G_SOURCE_REMOVE;
    }
  /* Asleep (S0ix keeps the daemon running while the sensor is off USB): wait for wake. */
  if (sensor && (asleep || wake_retry_009a))
    {
      g_message ("%s waits until wake", op);
      g_queue_push_tail (&deferred, r);
      return G_SOURCE_REMOVE;
    }
  /* Anything that needs the sensor interrupts the finger-action listener and runs right after. */
  if (sensor && current && current->kind == OP_LISTEN)
    {
      g_queue_push_tail (&deferred, r);
      listen_cancel ();
      return G_SOURCE_REMOVE;
    }
  /* Woke up and not reopened yet (e.g. a touch on the lock screen right after wake). */
  if (sensor && reset_pending && !current && !asleep)
    {
      sensor_reset ("before a request after wake");
      g_queue_push_tail (&deferred, r);  /* run in order with any that arrived meanwhile */
      resume_after_reset ();
      return G_SOURCE_REMOVE;
    }

  if (!op)
    reply_error (r, RK_ERR_BAD_REQUEST, "missing \"op\"");
  else if (quitting)
    reply_error (r, RK_ERR_BUSY, "ridgekeyd is shutting down");
  else if (strcmp (op, RK_OP_STATUS) == 0)
    do_status (r);
  else if (strcmp (op, RK_OP_LIST) == 0)
    do_list (r);
  else if (strcmp (op, RK_OP_CANCEL) == 0)
    do_cancel (r);
  else if (strcmp (op, RK_OP_PASSWORD_SET) == 0)
    do_password_set (r);
  else if (strcmp (op, RK_OP_PASSWORD_CLEAR) == 0)
    do_password_clear (r);
  else if (strcmp (op, RK_OP_PASSWORD_CHECK) == 0)
    do_password_check (r);
  else if (strcmp (op, RK_OP_AGENT_HELLO) == 0)
    do_agent_hello (r);
  else if (strcmp (op, RK_OP_ACTIONS_GET) == 0)
    do_actions_get (r);
  else if (strcmp (op, RK_OP_ACTIONS_SET) == 0)
    return (start_op (r, OP_ACTIONS), G_SOURCE_REMOVE);
  else if (strcmp (op, RK_OP_VALIDITY_VERIFY) == 0)
    return (start_op (r, OP_VALIDITY), G_SOURCE_REMOVE);
  else if (strcmp (op, RK_OP_ENROLL) == 0)
    return (start_op (r, OP_ENROLL), G_SOURCE_REMOVE);
  else if (strcmp (op, RK_OP_VERIFY) == 0)
    return (start_op (r, OP_VERIFY), G_SOURCE_REMOVE);
  else if (strcmp (op, RK_OP_IDENTIFY) == 0)
    return (start_op (r, OP_IDENTIFY), G_SOURCE_REMOVE);
  else if (strcmp (op, RK_OP_DELETE) == 0)
    return (start_op (r, OP_DELETE), G_SOURCE_REMOVE);
  else if (strcmp (op, RK_OP_PURGE) == 0)
    return (start_op (r, OP_PURGE), G_SOURCE_REMOVE);
  else if (strcmp (op, RK_OP_UNLOCK) == 0)
    return (do_unlock (r), G_SOURCE_REMOVE);
  else if (strcmp (op, RK_OP_AUTHORIZE) == 0)
    return (do_authorize (r), G_SOURCE_REMOVE);
  else
    reply_error (r, RK_ERR_BAD_REQUEST, "unknown op \"%s\"", op);

  request_free (r);
  return G_SOURCE_REMOVE;
}

/* Main thread: a client went away - cancel its running operation. Releases conn. */
static gboolean
handle_peer_gone (gpointer data)
{
  xpc_connection_t conn = data;

  drop_deferred (conn, FALSE);
  if (current && current->req && current->req->conn == conn)
    {
      g_message ("client disconnected - cancelling %s", op_names[current->kind]);
      g_cancellable_cancel (current->cancel);
    }
  if (agent_conn == conn)
    {
      xpc_release (agent_conn);
      agent_conn = NULL;
      agent_uid = RK_NO_CONSOLE_USER;
      listen_stop ();
    }
  xpc_release (conn);
  return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------------------------------ */
/* XPC listener (runs on the xpc queue)                                                        */

/* Always queue onto the main loop. (g_main_context_invoke() could run the function on the
 * calling thread when the main context is not owned yet, e.g. before g_main_loop_run.) */
static void
run_on_main (GSourceFunc fn, gpointer data)
{
  GSource *src = g_idle_source_new ();

  g_source_set_priority (src, G_PRIORITY_DEFAULT);
  g_source_set_callback (src, fn, data, NULL);
  g_source_attach (src, NULL);
  g_source_unref (src);
}

static void
setup_peer (xpc_connection_t peer, dispatch_queue_t queue)
{
  xpc_retain (peer);   /* released in handle_peer_gone */
  xpc_connection_set_target_queue (peer, queue);
  xpc_connection_set_event_handler (peer, ^(xpc_object_t ev) {
    xpc_type_t t = xpc_get_type (ev);

    if (t == XPC_TYPE_DICTIONARY)
      run_on_main (handle_request, request_new (peer, ev));
    else if (ev == XPC_ERROR_CONNECTION_INVALID)
      run_on_main (handle_peer_gone, peer);
    /* XPC_ERROR_CONNECTION_INTERRUPTED does not occur for peer connections */
  });
  xpc_connection_resume (peer);
}

/* ------------------------------------------------------------------------------------------ */

static void
on_console_changed (const ConsoleState *cs, gpointer data)
{
  struct passwd *pw = cs->uid != RK_NO_CONSOLE_USER ? getpwuid (cs->uid) : NULL;

  if (cs->locked || cs->uid != reuse.console)
    reuse_clear (cs->locked ? "screen locked" : "console user changed");
  /* finger actions only while someone works at the unlocked console */
  if (cs->locked || cs->uid == RK_NO_CONSOLE_USER)
    listen_stop ();
  else
    listen_schedule (1000);
  if (cs->uid == RK_NO_CONSOLE_USER)
    g_message ("console: login window");
  else
    g_message ("console: %s (uid %u), screen %s", pw ? pw->pw_name : "?", (unsigned) cs->uid,
               cs->locked ? "LOCKED" : "unlocked");
}

static gboolean
on_signal (gpointer data)
{
  g_message ("signal received, shutting down");
  quitting = TRUE;
  if (current && current->kind == OP_LISTEN)
    listen_cancel ();                         /* the watchdog quits if it is stuck */
  else if (current)
    g_cancellable_cancel (current->cancel);   /* quits after the sensor is closed */
  else
    g_main_loop_quit (loop);
  return G_SOURCE_CONTINUE;
}

/* "2026-10-30 22:29:25.983 [level] message" - one line per entry, for /Library/Logs. */
static void
log_handler (const gchar *domain, GLogLevelFlags level, const gchar *message, gpointer data)
{
  g_autoptr(GDateTime) now = g_date_time_new_now_local ();
  g_autofree gchar *ts = g_date_time_format (now, "%Y-%m-%d %H:%M:%S");
  const char *lvl = "info";

  if (level & G_LOG_LEVEL_DEBUG)
    {
      if (!g_getenv ("RIDGEKEYD_DEBUG"))
        return;
      lvl = "debug";
    }
  else if (level & (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL))
    lvl = "error";
  else if (level & G_LOG_LEVEL_WARNING)
    lvl = "warning";
  fprintf (stderr, "%s.%03d [%s] %s%s%s\n", ts, g_date_time_get_microsecond (now) / 1000, lvl,
           domain && strcmp (domain, G_LOG_DOMAIN) ? domain : "",
           domain && strcmp (domain, G_LOG_DOMAIN) ? ": " : "", message);
  fflush (stderr);
}

static int
run_probe (void)
{
  GPtrArray *devs = fp_context_get_devices (ctx);
  guint i;

  if (!devs || devs->len == 0)
    {
      printf ("no supported fingerprint sensor found\n");
      return 2;
    }
  for (i = 0; i < devs->len; i++)
    {
      FpDevice *d = g_ptr_array_index (devs, i);

      printf ("%s  driver=%s  id=%s  enroll-stages=%d\n", fp_device_get_name (d),
              fp_device_get_driver (d), fp_device_get_device_id (d),
              fp_device_get_nr_enroll_stages (d));
    }
  return 0;
}

int
main (int argc, char **argv)
{
  gboolean probe = FALSE, version = FALSE;
  g_autofree char *store_dir = NULL;
  g_autoptr(GError) err = NULL;
  GOptionEntry entries[] = {
    { "probe", 0, 0, G_OPTION_ARG_NONE, &probe, "List supported sensors and exit", NULL },
    { "store", 0, 0, G_OPTION_ARG_FILENAME, &store_dir, "Print record directory (default " RK_STORE_ROOT_DEFAULT ")", "DIR" },
    { "version", 0, 0, G_OPTION_ARG_NONE, &version, "Print version and exit", NULL },
    { NULL }
  };
  g_autoptr(GOptionContext) oc = g_option_context_new ("- RidgeKey fingerprint daemon");
  dispatch_queue_t queue;
  xpc_connection_t listener;

  g_option_context_add_main_entries (oc, entries, NULL);
  if (!g_option_context_parse (oc, &argc, &argv, &err))
    {
      g_printerr ("%s\n", err->message);
      return 2;
    }
  if (version)
    {
      printf ("ridgekeyd %s\n", RK_VERSION);
      return 0;
    }

  if (!probe)
    {
      g_log_set_handler (G_LOG_DOMAIN, G_LOG_LEVEL_MASK | G_LOG_FLAG_FATAL | G_LOG_FLAG_RECURSION, log_handler, NULL);
      g_log_set_default_handler (log_handler, NULL);
    }

  ctx = fp_context_new ();
  if (probe)
    {
      int rc = run_probe ();

      g_object_unref (ctx);
      return rc;
    }

  if (geteuid () != 0)
    g_warning ("not running as root - the print record must be root-only; run via launchd");

  if (!store_init (store_dir ? store_dir : RK_STORE_ROOT_DEFAULT, &err))
    {
      g_critical ("print store: %s", err->message);
      return 1;
    }

  loop = g_main_loop_new (NULL, FALSE);
  g_unix_signal_add (SIGTERM, on_signal, NULL);
  g_unix_signal_add (SIGINT, on_signal, NULL);

  queue = dispatch_queue_create ("io.github.labrouss.ridgekey.xpc", DISPATCH_QUEUE_SERIAL);
  listener = xpc_connection_create_mach_service (RK_SERVICE_NAME, queue,
                                                 XPC_CONNECTION_MACH_SERVICE_LISTENER);
  xpc_connection_set_event_handler (listener, ^(xpc_object_t peer) {
    if (xpc_get_type (peer) == XPC_TYPE_CONNECTION)
      setup_peer ((xpc_connection_t) peer, queue);
    else if (xpc_get_type (peer) == XPC_TYPE_ERROR && peer != XPC_ERROR_CONNECTION_INVALID)
      g_warning ("listener error: %s", xpc_dictionary_get_string (peer, XPC_ERROR_KEY_DESCRIPTION));
    /* CONNECTION_INVALID is the expected result of cancelling the listener at shutdown */
  });
  xpc_connection_resume (listener);
  console_watch (on_console_changed, NULL);
  rk_power_watch (on_will_sleep, on_did_wake, NULL);

  g_message ("ridgekeyd %s listening on %s (%s)", RK_VERSION, RK_SERVICE_NAME,
             pick_device () ? fp_device_get_name (pick_device ()) : "no sensor yet");
  g_main_loop_run (loop);

  xpc_connection_cancel (listener);
  g_main_loop_unref (loop);
  g_clear_pointer (&stale_contexts, g_ptr_array_unref);
  g_clear_object (&ctx);
  g_message ("ridgekeyd stopped");
  return 0;
}
