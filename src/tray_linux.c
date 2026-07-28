/**
 * @file src/tray_linux.c
 * @brief System tray implementation for Linux.
 */
// standard includes
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

// lib includes
#ifdef TRAY_AYATANA_APPINDICATOR
  #include <libayatana-appindicator/app-indicator.h>
#elif TRAY_LEGACY_APPINDICATOR
  #include <libappindicator/app-indicator.h>
#endif
#ifndef IS_APP_INDICATOR
  #define IS_APP_INDICATOR APP_IS_INDICATOR  ///< Define IS_APP_INDICATOR for app-indicator compatibility.
#endif
#include <libnotify/notify.h>
#define TRAY_APPINDICATOR_ID "tray-id"  ///< Tray appindicator ID.

// local includes
#include "tray.h"

static bool async_update_pending = false;
static pthread_cond_t async_update_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t async_update_mutex = PTHREAD_MUTEX_INITIALIZER;

/**
 * How long tray_update() will wait for its callback before giving up.
 *
 * libnotify talks to the notification daemon over synchronous D-Bus, so a
 * wedged daemon blocks the callback indefinitely. Callers run this on the
 * stream teardown path, which is watchdogged, so waiting forever turns a
 * cosmetic notification failure into a killed process.
 *
 * tray_update() waits at most twice, and callers typically call it twice per
 * state change, so the worst case is four times this value. Keep it well under
 * any caller-side watchdog.
 */
#define TRAY_UPDATE_TIMEOUT_SECONDS 1

static AppIndicator *indicator = NULL;
static int loop_result = 0;
static NotifyNotification *currentNotification = NULL;

/**
 * Snapshot of the notification fields, owned by this file.
 *
 * struct tray holds borrowed pointers, and callers pass stack buffers for the
 * notification text. The update callback used to be safe only because
 * tray_update() blocked until it ran. Now that the wait can time out, the
 * callback must not read caller memory that may already be gone, so the
 * strings are copied here before the callback is queued.
 */
static char pending_notification_title[256];
static char pending_notification_text[1024];
static char pending_notification_icon[512];
static void (*pending_notification_cb)() = NULL;
static bool pending_notification_valid = false;

static void copy_string(char *dest, size_t size, const char *src) {
  if (src == NULL) {
    dest[0] = '\0';
    return;
  }

  strncpy(dest, src, size - 1);
  dest[size - 1] = '\0';
}

/**
 * Copies the caller's notification fields into storage this file owns.
 * Must be called before the update callback is queued or invoked.
 */
static void snapshot_notification(const struct tray *tray) {
  copy_string(pending_notification_title, sizeof(pending_notification_title), tray->notification_title);
  copy_string(pending_notification_text, sizeof(pending_notification_text), tray->notification_text);
  copy_string(pending_notification_icon, sizeof(pending_notification_icon), tray->notification_icon);
  pending_notification_cb = tray->notification_cb;
  pending_notification_valid = tray->notification_text != NULL;
}

/**
 * Waits for a queued update to complete, but not forever.
 *
 * Returns true when the callback ran. On timeout the pending flag is cleared
 * so the next caller is not made to inherit this stall; a callback that is
 * still blocked in libnotify will simply find nothing left to signal.
 */
static bool wait_for_async_update(void) {
  struct timespec deadline;
  // PTHREAD_COND_INITIALIZER uses CLOCK_REALTIME, so the deadline must too.
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += TRAY_UPDATE_TIMEOUT_SECONDS;

  int rc = 0;
  pthread_mutex_lock(&async_update_mutex);
  while (async_update_pending && rc == 0) {
    rc = pthread_cond_timedwait(&async_update_cv, &async_update_mutex, &deadline);
  }

  const bool completed = !async_update_pending;
  async_update_pending = false;
  pthread_mutex_unlock(&async_update_mutex);

  return completed;
}

static void _tray_menu_cb(GtkMenuItem *item, gpointer data) {
  (void) item;
  struct tray_menu *m = (struct tray_menu *) data;
  m->cb(m);
}

static GtkMenuShell *_tray_menu(struct tray_menu *m) {
  GtkMenuShell *menu = (GtkMenuShell *) gtk_menu_new();
  for (; m != NULL && m->text != NULL; m++) {
    GtkWidget *item;
    if (strcmp(m->text, "-") == 0) {
      item = gtk_separator_menu_item_new();
    } else {
      if (m->submenu != NULL) {
        item = gtk_menu_item_new_with_label(m->text);
        gtk_menu_item_set_submenu(GTK_MENU_ITEM(item), GTK_WIDGET(_tray_menu(m->submenu)));
      } else if (m->checkbox) {
        item = gtk_check_menu_item_new_with_label(m->text);
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item), !!m->checked);
      } else {
        item = gtk_menu_item_new_with_label(m->text);
      }
      gtk_widget_set_sensitive(item, !m->disabled);
      if (m->cb != NULL) {
        g_signal_connect(item, "activate", G_CALLBACK(_tray_menu_cb), m);
      }
    }
    gtk_widget_show(item);
    gtk_menu_shell_append(menu, item);
  }
  return menu;
}

int tray_init(struct tray *tray) {
  if (gtk_init_check(0, NULL) == FALSE) {
    return -1;
  }
  notify_init("tray-icon");
  indicator = app_indicator_new(TRAY_APPINDICATOR_ID, tray->icon, APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
  if (indicator == NULL || !IS_APP_INDICATOR(indicator)) {
    return -1;
  }
  app_indicator_set_status(indicator, APP_INDICATOR_STATUS_ACTIVE);
  tray_update(tray);
  return 0;
}

int tray_loop(int blocking) {
  gtk_main_iteration_do(blocking);
  return loop_result;
}

static gboolean tray_update_internal(gpointer user_data) {
  struct tray *tray = user_data;

  if (indicator != NULL && IS_APP_INDICATOR(indicator)) {
    app_indicator_set_icon_full(indicator, tray->icon, tray->icon);
    // GTK is all about reference counting, so previous menu should be destroyed
    // here
    app_indicator_set_menu(indicator, GTK_MENU(_tray_menu(tray->menu)));
  }
  if (pending_notification_valid && strlen(pending_notification_text) > 0 && notify_is_initted()) {
    const char *notification_icon = pending_notification_icon[0] != '\0' ? pending_notification_icon : tray->icon;

    if (currentNotification == NULL || !NOTIFY_IS_NOTIFICATION(currentNotification)) {
      currentNotification = notify_notification_new(pending_notification_title, pending_notification_text, notification_icon);
    } else {
      // Reuse the existing notification instead of closing it and creating a
      // new one. notify_notification_update() is purely local, whereas
      // notify_notification_close() is a synchronous D-Bus round trip that
      // blocks forever when the notification daemon stops responding. That
      // hang is what used to stall stream teardown until the watchdog killed
      // the process. Updating in place also keeps the same notification id,
      // so the daemon replaces the existing popup, which is what closing and
      // re-showing was trying to achieve anyway.
      notify_notification_update(currentNotification, pending_notification_title, pending_notification_text, notification_icon);
    }

    if (currentNotification != NULL && NOTIFY_IS_NOTIFICATION(currentNotification)) {
      // Actions are not cleared by update(), so they would otherwise stack up
      // on every notification once the object is reused.
      notify_notification_clear_actions(currentNotification);
      if (pending_notification_cb != NULL) {
        notify_notification_add_action(currentNotification, "default", "Default", NOTIFY_ACTION_CALLBACK(pending_notification_cb), NULL, NULL);
      }
      notify_notification_show(currentNotification, NULL);
    }
  }

  // Unwait any pending tray_update() calls
  pthread_mutex_lock(&async_update_mutex);
  async_update_pending = false;
  pthread_cond_broadcast(&async_update_cv);
  pthread_mutex_unlock(&async_update_mutex);
  return G_SOURCE_REMOVE;
}

void tray_update(struct tray *tray) {
  // Perform the tray update on the tray loop thread, but block
  // in this thread to ensure none of the strings stored in the
  // tray icon struct go out of scope before the callback runs.

  if (g_main_context_is_owner(g_main_context_default())) {
    // Invoke the callback directly if we're on the loop thread
    snapshot_notification(tray);
    tray_update_internal(tray);
  } else {
    // If there's already an update pending, wait for it to complete
    // and claim the next pending update slot.
    wait_for_async_update();

    pthread_mutex_lock(&async_update_mutex);
    async_update_pending = true;
    pthread_mutex_unlock(&async_update_mutex);

    // Copy the notification strings before queueing: the wait below can time
    // out, after which the caller is free to destroy them.
    snapshot_notification(tray);

    // Queue the update callback to the tray thread
    g_main_context_invoke(NULL, tray_update_internal, tray);

    // Wait for the callback to run. Bounded, because it may be blocked inside
    // a synchronous libnotify call to an unresponsive notification daemon, and
    // a tray notification must never be able to stall stream teardown.
    wait_for_async_update();
  }
}

static gboolean tray_exit_internal(gpointer user_data) {
  if (currentNotification != NULL && NOTIFY_IS_NOTIFICATION(currentNotification)) {
    int v = notify_notification_close(currentNotification, NULL);
    if (v == TRUE) {
      g_object_unref(G_OBJECT(currentNotification));
    }
  }
  notify_uninit();
  return G_SOURCE_REMOVE;
}

void tray_exit(void) {
  // Wait for any pending callbacks to complete, but do not let a stuck
  // notification daemon keep the process from shutting down.
  wait_for_async_update();

  // Perform cleanup on the main thread
  loop_result = -1;
  g_main_context_invoke(NULL, tray_exit_internal, NULL);
}
