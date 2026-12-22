/*-
 * Copyright (c) 2026 James Ding
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or (at
 * your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "terminal-share-server.h"

#include "terminal-screen.h"
#include "terminal-share-protocol.h"
#include "terminal-share-resize.h"
#include "terminal-window.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>



struct _TerminalShareServer
{
  GObject parent_instance;

  gboolean sharing;
  gboolean client_connected;

  GSocketService *service;
  gchar *socket_path;

  /* One client at a time. */
  GSocketConnection *client_conn;
  TerminalShareFrameReader *reader;
  TerminalShareFrameWriter *writer;
  gboolean client_active;

  /* Attached window/session. Weak pointers: they become NULL if the
   * window or screen is finalised, and the destroy handlers below
   * turn that into a BYE while the connection is still usable. */
  TerminalWindow *attached_window;
  TerminalScreen *attached_screen;
  gulong contents_handler;
  gulong switch_handler;
  gulong page_added_handler;
  gulong page_removed_handler;
  gulong title_handler;
  gulong attached_window_destroy_handler;

  /* Last snapshot sent, for row diffing. */
  gchar **last_lines;
  glong last_cols;
  glong last_rows;
  glong last_cursor_col;
  glong last_cursor_row;
  gboolean has_snapshot;
  guint snapshot_timeout_id;
  guint remote_retry_timeout_id;

  /* Size bookkeeping for the attached session (see doc/termshare.md):
   * attach_max is the ceiling the remote may never exceed: host
   * maximum capacity (work area at current char geometry, at
   * least the current grid), moved only by a local resize;
   * pre_attach is restored on disconnect
   * unless the host user resized locally in the meantime. */
  /* pending_remote_resize: a server-initiated resize sequence has
   * not settled at remote_grid yet.  Intermediate geometry steps
   * (unmaximize landing on pre-maximize size, WM rounding) are
   * remote-caused, not local, until the target is reached or the
   * settle deadline passes; see terminal-share-resize.h. */
  gboolean pending_remote_resize;
  gint64 remote_resize_deadline_us;
  gint64 remote_resize_hard_deadline_us;
  /* Grid size and time of the last set_size retry, so retries
   * fire when the grid moved, or at most every 250 ms while it
   * is stuck off-target, never in a busy loop. */
  glong remote_retry_cols;
  glong remote_retry_rows;
  gint64 remote_retry_time_us;
  gboolean local_resized;
  glong attach_max_cols;
  glong attach_max_rows;
  glong pre_attach_cols;
  glong pre_attach_rows;

  /* Maximized/fullscreen host window: the VTE resize-window
   * handler ignores set_size while maximized/fullscreen
   * (terminal_screen_vte_resize_window), so a remote smaller
   * than the host could never shrink the grid and the client
   * bottom-cropped the top lines (vim top lines missing on a
   * shorter web console, 2026-12-22).  When a remote resize
   * needs the grid smaller, unmaximize first and remember to
   * restore on detach.  Unmaximizing is async (WM round-trip),
   * so the desired grid size is kept and re-applied from the
   * window-state-event handler once the state clears. */
  gboolean unmaximized_for_remote;
  /* Window state to restore on detach, recorded when the server
   * unmaximizes (not only at attach). */
  gboolean restore_maximized;
  gboolean restore_fullscreen;
  gboolean remote_grid_valid;
  glong remote_grid_cols;
  glong remote_grid_rows;
  /* Last client size from RESIZE, so the target can be
   * recomputed if attach_max is raised late (maximized
   * geometry landing after attach recorded pre_attach). */
  glong remote_client_cols;
  glong remote_client_rows;
  gulong window_state_handler;
  gulong window_allocate_handler;

  GHashTable *window_ids; /* GtkWindow* -> window id (gint) */
  guint next_window_id;
};

G_DEFINE_TYPE (TerminalShareServer, terminal_share_server, G_TYPE_OBJECT)

enum
{
  PROP_0,
  PROP_SHARING,
  PROP_CLIENT_CONNECTED,
  N_PROPERTIES
};

static GParamSpec *obj_properties[N_PROPERTIES];

static TerminalShareServer *singleton = NULL;

/* Diagnostic log for the resize/restore chain, enabled by
 * TERMSHARE_DEBUG=1 in the host environment.  Appends to
 * ~/.cache/termshare/resize.log (truncated past 1 MiB).  The
 * maximized-window geometry sequence cannot be reproduced
 * without a WM, so live repros need this trace. */
static void
share_debug_log (const gchar *format, ...)
{
  va_list ap;
  gchar *message;
  gchar *dir;
  gchar *path;
  FILE *file;
  GDateTime *now;
  gchar *stamp;

  if (g_getenv ("TERMSHARE_DEBUG") == NULL)
    return;
  va_start (ap, format);
  message = g_strdup_vprintf (format, ap);
  va_end (ap);
  dir = g_build_filename (g_get_user_cache_dir (), "termshare", NULL);
  g_mkdir_with_parents (dir, 0700);
  path = g_build_filename (dir, "resize.log", NULL);
  file = g_fopen (path, "a");
  if (file != NULL)
    {
      if (ftell (file) > 1024 * 1024)
        {
          fclose (file);
          file = g_fopen (path, "w");
        }
      if (file != NULL)
        {
          now = g_date_time_new_now_local ();
          stamp = g_date_time_format (now, "%H:%M:%S");
          fprintf (file, "%s.%03d [%lld] %s\n", stamp,
                   g_date_time_get_microsecond (now) / 1000,
                   (long long) (g_get_monotonic_time () / 1000),
                   message);
          g_free (stamp);
          g_date_time_unref (now);
          fclose (file);
        }
    }
  g_free (path);
  g_free (dir);
  g_free (message);
}

static void share_server_detach_session (TerminalShareServer *server,
                                         gboolean restore_size);
static void share_server_client_close (TerminalShareServer *server);
static void share_server_send_sync (TerminalShareServer *server);
static void share_server_schedule_snapshot (TerminalShareServer *server);
static void share_server_set_client_connected (TerminalShareServer *server,
                                               gboolean connected);
static void share_server_retry_remote_grid_size (TerminalShareServer *server);
static void share_server_defend_remote_target (TerminalShareServer *server,
                                               const gchar *reason);
static void share_server_schedule_remote_retry (TerminalShareServer *server);



/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static gchar *
sanitize_title (const gchar *title)
{
  gchar *copy;
  if (title == NULL)
    return g_strdup ("");
  copy = g_strdup (title);
  g_strdelimit (copy, "\n\r\t", ' ');
  return copy;
}

static void
share_server_set_sharing (TerminalShareServer *server,
                          gboolean sharing)
{
  if (server->sharing == sharing)
    return;
  server->sharing = sharing;
  g_object_notify_by_pspec (G_OBJECT (server),
                            obj_properties[PROP_SHARING]);
}

static void
share_server_set_client_connected (TerminalShareServer *server,
                                   gboolean connected)
{
  if (server->client_connected == connected)
    return;
  server->client_connected = connected;
  g_object_notify_by_pspec (G_OBJECT (server),
                            obj_properties[PROP_CLIENT_CONNECTED]);
}

static GtkNotebook *
share_window_notebook (TerminalWindow *window)
{
  GtkWidget *notebook = terminal_window_get_notebook (window);
  return GTK_NOTEBOOK (notebook);
}

static void
share_window_destroy_cb (GtkWidget *window,
                         gpointer user_data)
{
  TerminalShareServer *server = user_data;
  if (server->window_ids != NULL)
    g_hash_table_remove (server->window_ids, window);
}

static guint
share_server_register_window (TerminalShareServer *server,
                              TerminalWindow *window)
{
  gpointer id_ptr;
  guint id;

  if (g_hash_table_lookup_extended (server->window_ids, window, NULL,
                                    &id_ptr))
    return GPOINTER_TO_UINT (id_ptr);

  id = ++server->next_window_id;
  g_hash_table_insert (server->window_ids, window,
                       GUINT_TO_POINTER (id));
  g_signal_connect (window, "destroy",
                    G_CALLBACK (share_window_destroy_cb), server);
  return id;
}

static TerminalWindow *
share_server_find_window (TerminalShareServer *server,
                          guint id)
{
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init (&iter, server->window_ids);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      if (GPOINTER_TO_UINT (value) == id)
        return TERMINAL_WINDOW (key);
    }
  return NULL;
}

static GString *
share_server_build_tabbar (TerminalShareServer *server,
                           TerminalWindow *window)
{
  GtkNotebook *notebook;
  gint n_pages, i, active_index = -1;
  GString *s = g_string_new ("TABBAR ");

  if (window == NULL)
    {
      g_string_append (s, "-1\n");
      return s;
    }

  notebook = share_window_notebook (window);
  n_pages = gtk_notebook_get_n_pages (notebook);
  for (i = 0; i < n_pages; i++)
    {
      GtkWidget *page = gtk_notebook_get_nth_page (notebook, i);
      TerminalScreen *active_screen =
          (window == server->attached_window
           && server->attached_screen != NULL)
              ? server->attached_screen
              : terminal_window_get_active (window);
      if (TERMINAL_IS_SCREEN (page)
          && TERMINAL_SCREEN (page) == active_screen)
        active_index = i;
    }
  /* Close-button flag, host-accurate: the host tab label binds
   * its close button's visibility to misc-tab-close-buttons, so
   * the client shows " ×" only when the host does. The flag rides
   * in the TABBAR header after a space, so an old client still
   * parses the active index (atoi stops at the space) and the
   * titles unchanged. */
  {
    gboolean close_buttons = TRUE;
    GObject *prefs = terminal_window_get_preferences (window);
    if (prefs != NULL)
      g_object_get (prefs, "misc-tab-close-buttons", &close_buttons, NULL);
    g_string_append_printf (s, "%d %d", active_index,
                            close_buttons ? 1 : 0);
  }
  for (i = 0; i < n_pages; i++)
    {
      GtkWidget *page = gtk_notebook_get_nth_page (notebook, i);
      gchar *title;
      gchar *clean;
      if (!TERMINAL_IS_SCREEN (page))
        continue;
      title = terminal_screen_get_title (TERMINAL_SCREEN (page));
      clean = sanitize_title (title);
      g_string_append_printf (s, "\t%s", clean);
      g_free (clean);
      g_free (title);
    }
  g_string_append_c (s, '\n');
  return s;
}

static void
share_server_send_tabbar (TerminalShareServer *server)
{
  GString *s;
  if (!server->client_active || server->attached_window == NULL)
    return;
  s = share_server_build_tabbar (server, server->attached_window);
  terminal_share_frame_writer_queue_text (server->writer, s->str);
  g_string_free (s, TRUE);
}



/* ------------------------------------------------------------------ */
/* Snapshot / diff                                                     */
/* ------------------------------------------------------------------ */

/* Host background as "rrggbb" for the SYNC header, or NULL when
 * the host has no recorded default colours (field omitted, old
 * behaviour).  Caller frees. */
static gchar *
share_server_host_bg (TerminalShareServer *server)
{
  guint8 r, g, b;
  if (server->attached_screen == NULL
      || !terminal_screen_get_share_background (server->attached_screen,
                                                &r, &g, &b))
    return NULL;
  return g_strdup_printf ("%02x%02x%02x", r, g, b);
}

static void
share_server_send_sync_with (TerminalShareServer *server,
                             glong cols,
                             glong rows,
                             glong cursor_col,
                             glong cursor_row,
                             gchar **lines)
{
  GString *s;
  GString *tabbar;
  gchar *host_bg;
  glong i;

  tabbar = share_server_build_tabbar (server, server->attached_window);
  host_bg = share_server_host_bg (server);
  s = g_string_new ("");
  /* Optional trailing background field: old clients sscanf the
   * first 4 fields and ignore it; new clients fill the panel
   * outside the grid with this colour. */
  if (host_bg != NULL)
    g_string_append_printf (s, "SYNC %ld %ld %ld %ld %s\n",
                            cols, rows, cursor_col, cursor_row,
                            host_bg);
  else
    g_string_append_printf (s, "SYNC %ld %ld %ld %ld\n",
                            cols, rows, cursor_col, cursor_row);
  g_free (host_bg);
  g_string_append (s, tabbar->str);
  for (i = 0; i < rows; i++)
    g_string_append_printf (s, "%s\n", lines[i]);
  terminal_share_frame_writer_queue_text (server->writer, s->str);
  g_string_free (s, TRUE);
  g_string_free (tabbar, TRUE);

  terminal_screen_share_snapshot_free (server->last_lines,
                                       server->last_rows);
  server->last_lines = lines;
  server->last_cols = cols;
  server->last_rows = rows;
  server->last_cursor_col = cursor_col;
  server->last_cursor_row = cursor_row;
  server->has_snapshot = TRUE;
}

static void
share_server_send_sync (TerminalShareServer *server)
{
  TerminalScreen *screen = server->attached_screen;
  glong cols, rows, cursor_col, cursor_row;
  gchar **lines = NULL;

  if (!server->client_active || screen == NULL)
    return;
  if (!terminal_screen_get_share_snapshot_coloured (screen, &cols, &rows,
                                           &cursor_col, &cursor_row,
                                           &lines))
    return;
  share_server_send_sync_with (server, cols, rows, cursor_col,
                               cursor_row, lines);
}

static gboolean
share_server_snapshot_timeout_cb (gpointer user_data)
{
  TerminalShareServer *server = user_data;
  TerminalScreen *screen = server->attached_screen;
  glong cols, rows, cursor_col, cursor_row;
  gchar **lines = NULL;
  glong i;

  server->snapshot_timeout_id = 0;
  if (!server->client_active || screen == NULL)
    return FALSE;
  if (!terminal_screen_get_share_snapshot_coloured (screen, &cols, &rows,
                                           &cursor_col, &cursor_row,
                                           &lines))
    return FALSE;

  if (!server->has_snapshot)
    {
      if (server->remote_grid_valid
          && cols == server->remote_grid_cols
          && rows == server->remote_grid_rows)
        server->pending_remote_resize = FALSE;
      share_server_send_sync_with (server, cols, rows, cursor_col,
                                   cursor_row, lines);
      return FALSE;
    }

  if (cols != server->last_cols || rows != server->last_rows)
    {
      TerminalShareSizeChange change =
          terminal_share_classify_size_change (
              server->remote_grid_valid,
              server->remote_grid_cols, server->remote_grid_rows,
              server->pending_remote_resize,
              g_get_monotonic_time (),
              server->remote_resize_deadline_us,
              cols, rows);
      share_debug_log ("snapshot size %ldx%ld (was %ldx%ld) verdict=%d "
                       "pending=%d local=%d target=%ldx%ld valid=%d "
                       "attach_max=%ldx%ld deadline_in_ms=%lld",
                       cols, rows, server->last_cols, server->last_rows,
                       (int) change, server->pending_remote_resize,
                       server->local_resized, server->remote_grid_cols,
                       server->remote_grid_rows, server->remote_grid_valid,
                       server->attach_max_cols, server->attach_max_rows,
                       (long long) ((server->remote_resize_deadline_us
                                     - g_get_monotonic_time ()) / 1000));
      if (change == TERMINAL_SHARE_SIZE_REMOTE_SETTLED)
        {
          server->pending_remote_resize = FALSE;
        }
      else if (change == TERMINAL_SHARE_SIZE_LOCAL)
        {
          share_debug_log ("local_resized=TRUE, attach_max capped "
                           "to %ldx%ld", cols, rows);
          /* A local resize: the host user owns the size, so the
           * remote ceiling moves with it and no restore happens on
           * disconnect. */
          server->pending_remote_resize = FALSE;
          server->local_resized = TRUE;
          server->attach_max_cols = cols;
          server->attach_max_rows = rows;
        }
      /* REMOTE_INTERMEDIATE: keep pending until the grid reaches
       * the remote target; the retry below drives it there.  The
       * remote ceiling must not move to the intermediate size. */
      {
        gchar *size_text = g_strdup_printf ("SIZE %ld %ld\n", cols, rows);
        terminal_share_frame_writer_queue_text (server->writer, size_text);
        g_free (size_text);
      }
      share_server_send_sync_with (server, cols, rows, cursor_col,
                                   cursor_row, lines);
      if (change == TERMINAL_SHARE_SIZE_REMOTE_INTERMEDIATE)
        share_server_retry_remote_grid_size (server);
      return FALSE;
    }

  /* Same size: settle or expire a pending remote resize.  Expiry
   * keeps local_resized FALSE (detach still restores), but a later
   * size change counts as local again. */
  if (server->pending_remote_resize
      && ((server->remote_grid_valid
           && cols == server->remote_grid_cols
           && rows == server->remote_grid_rows)
          || g_get_monotonic_time ()
                 > server->remote_resize_deadline_us))
    {
      share_debug_log ("snapshot same size %ldx%ld: pending cleared "
                       "(settled=%d expired=%d)", cols, rows,
                       server->remote_grid_valid
                         && cols == server->remote_grid_cols
                         && rows == server->remote_grid_rows,
                       g_get_monotonic_time ()
                         > server->remote_resize_deadline_us);
      server->pending_remote_resize = FALSE;
    }

  /* Same size: diff rows, send only what changed, plus cursor. */
  {
    GString *s = g_string_new ("");
    gboolean any_row = FALSE;
    g_string_append_printf (s, "UPDATE %ld %ld\n",
                            cursor_col, cursor_row);
    for (i = 0; i < rows; i++)
      {
        if (g_strcmp0 (lines[i], server->last_lines[i]) != 0)
          {
            g_string_append_printf (s, "ROW %ld\t%s\n", i, lines[i]);
            any_row = TRUE;
          }
      }
    if (any_row || cursor_col != server->last_cursor_col
        || cursor_row != server->last_cursor_row)
      terminal_share_frame_writer_queue_text (server->writer, s->str);
    g_string_free (s, TRUE);
  }

  terminal_screen_share_snapshot_free (server->last_lines,
                                       server->last_rows);
  server->last_lines = lines;
  server->last_cols = cols;
  server->last_rows = rows;
  server->last_cursor_col = cursor_col;
  server->last_cursor_row = cursor_row;
  /* Grid stuck off-target with no further geometry events: keep
   * driving it to the target, bounded by the settle deadline
   * and the retry throttle.  The retry schedules the next
   * snapshot, so this chain runs until settle or expiry. */
  if (server->pending_remote_resize)
    share_server_retry_remote_grid_size (server);
  return FALSE;
}

static void
share_server_schedule_snapshot (TerminalShareServer *server)
{
  if (server->snapshot_timeout_id != 0)
    return;
  server->snapshot_timeout_id =
      g_timeout_add (20, share_server_snapshot_timeout_cb, server);
}

static gboolean
share_window_maximized_or_fullscreen (TerminalWindow *window)
{
  GdkWindow *gdk_window = gtk_widget_get_window (GTK_WIDGET (window));

  if (gtk_window_is_maximized (GTK_WINDOW (window)))
    return TRUE;
  return gdk_window != NULL
         && (gdk_window_get_state (gdk_window)
             & (GDK_WINDOW_STATE_MAXIMIZED
                | GDK_WINDOW_STATE_FULLSCREEN)) != 0;
}

/* Host maximum capacity for a window: max(current grid, grid
 * the monitor work area holds at current char geometry).
 * Chrome per dimension is window_px - char_px*cur_cells
 * (menubar, tab bar, padding, decorations as currently
 * realised).  Falls back to the current grid when the window
 * is not realised or no monitor/work area is available. */
static void
share_window_capacity (TerminalWindow *window,
                       TerminalScreen *screen,
                       glong *cap_cols, glong *cap_rows,
                       const gchar *reason)
{
  glong cur_cols = 0, cur_rows = 0;
  glong char_width = 0, char_height = 0;
  gint win_w = 0, win_h = 0;
  gint chrome_w = 0, chrome_h = 0;
  GdkDisplay *display;
  GdkMonitor *monitor = NULL;
  GdkRectangle work = { 0, 0, 0, 0 };
  gboolean have_work = FALSE;

  terminal_screen_get_size (screen, &cur_cols, &cur_rows);
  *cap_cols = cur_cols;
  *cap_rows = cur_rows;
  if (!gtk_widget_get_realized (GTK_WIDGET (window))
      || !gtk_widget_get_realized (GTK_WIDGET (screen)))
    {
      share_debug_log ("capacity %s: not realised, ceiling = "
                       "current %ldx%ld", reason, cur_cols, cur_rows);
      return;
    }
  terminal_screen_get_geometry (screen, &char_width, &char_height,
                                NULL, NULL);
  gtk_window_get_size (GTK_WINDOW (window), &win_w, &win_h);
  chrome_w = win_w - (gint) (char_width * cur_cols);
  chrome_h = win_h - (gint) (char_height * cur_rows);
  if (chrome_w < 0)
    chrome_w = 0;
  if (chrome_h < 0)
    chrome_h = 0;
  display = gtk_widget_get_display (GTK_WIDGET (window));
  if (display != NULL)
    {
      monitor = gdk_display_get_monitor_at_window (
          display, gtk_widget_get_window (GTK_WIDGET (window)));
      if (monitor == NULL)
        monitor = gdk_display_get_primary_monitor (display);
    }
  if (monitor != NULL)
    {
      gdk_monitor_get_workarea (monitor, &work);
      have_work = work.width > 0 && work.height > 0;
    }
  if (have_work)
    {
      *cap_cols = terminal_share_capacity_cells (
          work.width, chrome_w, char_width, cur_cols);
      *cap_rows = terminal_share_capacity_cells (
          work.height, chrome_h, char_height, cur_rows);
    }
  share_debug_log ("capacity %s: cur %ldx%ld char %ldx%ld "
                   "win_px %dx%d chrome_px %dx%d workarea "
                   "%d,%d %dx%d have_work=%d ceiling %ldx%ld",
                   reason, cur_cols, cur_rows, char_width,
                   char_height, win_w, win_h, chrome_w, chrome_h,
                   work.x, work.y, work.width, work.height,
                   have_work, *cap_cols, *cap_rows);
}

static void
share_server_remote_resize_pending (TerminalShareServer *server,
                                    gboolean reset_hard_deadline)
{
  gint64 now = g_get_monotonic_time ();
  server->pending_remote_resize = TRUE;
  server->remote_resize_deadline_us =
      now + TERMINAL_SHARE_REMOTE_RESIZE_SETTLE_US;
  if (reset_hard_deadline
      || server->remote_resize_hard_deadline_us <= now)
    server->remote_resize_hard_deadline_us =
        now + TERMINAL_SHARE_REMOTE_RESIZE_HARD_US;
  if (server->remote_resize_deadline_us
      > server->remote_resize_hard_deadline_us)
    server->remote_resize_deadline_us =
        server->remote_resize_hard_deadline_us;
  server->remote_retry_cols = -1;
  server->remote_retry_rows = -1;
  server->remote_retry_time_us = 0;
}

/* Explicitly resize the host *window* to the remote target
 * grid geometry.  terminal_screen_set_size alone only sets the
 * VTE grid size request; it does not move the window.  After
 * unmaximize the WM restores the pre-maximize geometry -- for
 * a session-script window created then maximized, that is the
 * default 80x23 -- and nothing in the set_size path issues a
 * gtk_window_resize to fight it, so the host landed at 80x23
 * despite a correct 209x45 RESIZE and a 190x42 target (live
 * report 2026-12-22).  force_resize_window computes the exact
 * pixel size from char geometry + chrome and calls
 * gtk_window_resize; here we first clamp the window position
 * into the monitor work area (position only, never the size)
 * so a 190-column window at an old position does not overflow
 * the work area and get clamped/reset by the WM. */
static void
share_server_force_target_geometry (TerminalShareServer *server,
                                    const gchar *reason)
{
  GtkWindow *window;
  glong char_width = 0, char_height = 0;
  glong cur_cols = 0, cur_rows = 0;
  gint xpad = 0, ypad = 0;
  gint win_x = 0, win_y = 0, win_w = 0, win_h = 0;
  gint est_w, est_h, chrome_w, chrome_h;
  GdkDisplay *display;
  GdkMonitor *monitor = NULL;
  GdkRectangle work = { 0, 0, 0, 0 };
  gboolean have_work = FALSE;

  if (server->attached_window == NULL
      || server->attached_screen == NULL
      || !server->remote_grid_valid)
    return;
  window = GTK_WINDOW (server->attached_window);
  if (!gtk_widget_get_realized (GTK_WIDGET (window))
      || !gtk_widget_get_realized (
             GTK_WIDGET (server->attached_screen)))
    {
      share_debug_log ("force-geometry %s: not realized, set_size only",
                       reason);
      terminal_screen_set_size (server->attached_screen,
                                server->remote_grid_cols,
                                server->remote_grid_rows);
      return;
    }

  terminal_screen_get_geometry (server->attached_screen,
                                &char_width, &char_height,
                                &xpad, &ypad);
  terminal_screen_get_size (server->attached_screen,
                            &cur_cols, &cur_rows);
  gtk_window_get_position (window, &win_x, &win_y);
  gtk_window_get_size (window, &win_w, &win_h);
  /* Chrome estimate for logging/clamping; force_resize_window
   * recomputes the exact pixel size itself. */
  chrome_w = win_w - (gint) (char_width * cur_cols) - xpad;
  chrome_h = win_h - (gint) (char_height * cur_rows) - ypad;
  if (chrome_w < 0)
    chrome_w = 0;
  if (chrome_h < 0)
    chrome_h = 0;
  /* Incremental pixel size: current window size plus the cell
   * delta.  The chrome-recomputed size can round a row high
   * after unfullscreen (estimates taken while decorations were
   * absent), landing 190x43 for a 190x42 target and repeating
   * the same wrong request every retry (live 2026-12-22).
   * Incremental re-derives from the observed landing size, so
   * a 43-row landing requests exactly one char_height less. */
  est_w = terminal_share_target_pixel_size (
      win_w, char_width, cur_cols, server->remote_grid_cols);
  est_h = terminal_share_target_pixel_size (
      win_h, char_height, cur_rows, server->remote_grid_rows);

  display = gtk_widget_get_display (GTK_WIDGET (window));
  if (display != NULL)
    monitor = gdk_display_get_monitor_at_window (
        display, gtk_widget_get_window (GTK_WIDGET (window)));
  if (monitor != NULL)
    {
      gdk_monitor_get_workarea (monitor, &work);
      have_work = work.width > 0 && work.height > 0;
    }
  share_debug_log ("force-geometry %s: target %ldx%ld cur %ldx%ld "
                   "char %ldx%ld est_px %dx%d pos %d,%d win %dx%d "
                   "workarea %d,%d %dx%d have_work=%d",
                   reason, server->remote_grid_cols,
                   server->remote_grid_rows, cur_cols, cur_rows,
                   char_width, char_height, est_w, est_h,
                   win_x, win_y, win_w, win_h,
                   work.x, work.y, work.width, work.height,
                   have_work);
  if (have_work)
    {
      gint new_x = win_x, new_y = win_y;
      if (new_x + est_w > work.x + work.width)
        new_x = work.x + work.width - est_w;
      if (new_y + est_h > work.y + work.height)
        new_y = work.y + work.height - est_h;
      if (new_x < work.x)
        new_x = work.x;
      if (new_y < work.y)
        new_y = work.y;
      if (new_x != win_x || new_y != win_y)
        {
          share_debug_log ("force-geometry %s: move %d,%d -> %d,%d "
                           "(work-area clamp, size unchanged)",
                           reason, win_x, win_y, new_x, new_y);
          gtk_window_move (window, new_x, new_y);
        }
    }

  /* Refresh geometry hints (base/inc/min, no max) for the
   * current char geometry before the resize, then issue the
   * explicit window resize.  set_size first so the VTE grid
   * request matches even if the WM rounds the window. */
  terminal_screen_set_window_geometry_hints (server->attached_screen,
                                             window);
  terminal_screen_set_size (server->attached_screen,
                            server->remote_grid_cols,
                            server->remote_grid_rows);
  terminal_screen_force_resize_window (server->attached_screen, window,
                                       server->remote_grid_cols,
                                       server->remote_grid_rows);
  /* Last resize wins: the incremental size above, exact from
   * the observed landing geometry. */
  share_debug_log ("force-geometry %s: gtk_window_resize %dx%d "
                   "(incremental from %dx%d cur %ldx%ld target "
                   "%ldx%ld chrome_est %dx%d)",
                   reason, est_w, est_h, win_w, win_h,
                   cur_cols, cur_rows, server->remote_grid_cols,
                   server->remote_grid_rows, chrome_w, chrome_h);
  gtk_window_resize (window, est_w, est_h);
}

/* Re-apply the remote target grid size while a server-initiated
 * resize sequence is still settling.  One set_size is not enough:
 * it is dropped while the window is still maximized, and a
 * gtk_window_resize issued before the WM delivers the unmaximize
 * geometry can be overridden by that geometry, leaving the host
 * at its small pre-maximize size (live report 2026-12-22).
 * Retries fire from window-state, size-allocate and snapshot
 * observations of a grid that moved but is not at the target yet,
 * bounded by the settle deadline and by only retrying when the
 * grid size actually changed since the last retry.  Never after
 * a genuine local resize. */
static void
share_server_retry_remote_grid_size (TerminalShareServer *server)
{
  glong cur_cols, cur_rows;

  if (server->attached_window == NULL
      || server->attached_screen == NULL
      || !server->remote_grid_valid
      || !server->pending_remote_resize
      || server->local_resized
      || g_get_monotonic_time () > server->remote_resize_deadline_us)
    {
      share_debug_log ("retry: gated off window=%p screen=%p valid=%d "
                       "pending=%d local=%d expired=%d",
                       (void *) server->attached_window,
                       (void *) server->attached_screen,
                       server->remote_grid_valid,
                       server->pending_remote_resize,
                       server->local_resized,
                       g_get_monotonic_time ()
                         > server->remote_resize_deadline_us);
      return;
    }
  if (share_window_maximized_or_fullscreen (server->attached_window))
    {
      /* Still maximized/fullscreen: set_size would be dropped.
       * Unfullscreen can land maximized (190x49 for a 190x42
       * target, live 2026-12-22) and nothing unmaximized
       * again, so the grid stayed there; polling alone also
       * let the settle deadline expire.  Actively undo the
       * state again (restore flags are NOT re-recorded: the
       * original pre-attach state is what detach restores),
       * extend the deadline, and poll for the state to clear. */
      glong cur_cols, cur_rows;
      terminal_screen_get_size (server->attached_screen,
                                &cur_cols, &cur_rows);
      server->remote_resize_deadline_us =
          terminal_share_extend_settle_deadline (
              g_get_monotonic_time (),
              server->remote_resize_deadline_us,
              server->remote_resize_hard_deadline_us);
      share_debug_log ("retry: still maximized/fullscreen cur "
                       "%ldx%ld target %ldx%ld, unfullscreen/"
                       "unmaximize again, restore flags preserved "
                       "(maximized=%d fullscreen=%d) "
                       "deadline_in_ms=%lld",
                       cur_cols, cur_rows, server->remote_grid_cols,
                       server->remote_grid_rows,
                       server->restore_maximized,
                       server->restore_fullscreen,
                       (long long) ((server->remote_resize_deadline_us
                                      - g_get_monotonic_time ())
                                     / 1000));
      gtk_window_unfullscreen (GTK_WINDOW (server->attached_window));
      gtk_window_unmaximize (GTK_WINDOW (server->attached_window));
      share_server_schedule_remote_retry (server);
      share_server_schedule_snapshot (server);
      return;
    }

  terminal_screen_get_size (server->attached_screen,
                            &cur_cols, &cur_rows);
  if (cur_cols == server->remote_grid_cols
      && cur_rows == server->remote_grid_rows)
    {
      server->pending_remote_resize = FALSE;
      return;
    }
  if (cur_cols == server->remote_retry_cols
      && cur_rows == server->remote_retry_rows
      && g_get_monotonic_time () - server->remote_retry_time_us
             < 250 * 1000)
    {
      /* Throttled.  MUST schedule the next attempt: returning
       * bare here killed the whole retry chain (no snapshot, no
       * geometry event follows a stuck grid), leaving the host
       * at the intermediate size (live report 2026-12-22). */
      share_server_schedule_remote_retry (server);
      return;
    }
  server->remote_retry_cols = cur_cols;
  server->remote_retry_rows = cur_rows;
  server->remote_retry_time_us = g_get_monotonic_time ();
  /* Actively retrying: extend the settle deadline (hard-capped)
   * so intermediate/default geometry is never classified local
   * while the sequence is still being driven. */
  server->remote_resize_deadline_us =
      terminal_share_extend_settle_deadline (
          server->remote_retry_time_us,
          server->remote_resize_deadline_us,
          server->remote_resize_hard_deadline_us);
  share_debug_log ("retry: force target %ldx%ld (cur %ldx%ld) "
                   "deadline_in_ms=%lld",
                   server->remote_grid_cols, server->remote_grid_rows,
                   cur_cols, cur_rows,
                   (long long) ((server->remote_resize_deadline_us
                                 - server->remote_retry_time_us)
                                / 1000));
  share_server_force_target_geometry (server, "retry");
  share_server_schedule_snapshot (server);
  share_server_schedule_remote_retry (server);
}

static gboolean
share_server_remote_retry_timeout_cb (gpointer user_data)
{
  TerminalShareServer *server = user_data;
  server->remote_retry_timeout_id = 0;
  share_server_retry_remote_grid_size (server);
  return FALSE;
}

static void
share_server_schedule_remote_retry (TerminalShareServer *server)
{
  if (server->remote_retry_timeout_id != 0
      || !server->pending_remote_resize
      || g_get_monotonic_time () > server->remote_resize_deadline_us)
    return;
  server->remote_retry_timeout_id =
      g_timeout_add (250, share_server_remote_retry_timeout_cb, server);
}

/* Apply the remote's desired grid size to the host.  If the
 * window is maximized/fullscreen and the grid must shrink,
 * unmaximize first: the resize-window handler drops set_size
 * in that state.  The state change is async, so set_size may
 * still be dropped this time; share_window_state_cb and the
 * retry path re-apply the desired size until the grid settles
 * at the target.  Never fight the host user: after a local
 * resize/maximize, leave the window state alone. */
static void
share_server_apply_remote_grid_size (TerminalShareServer *server,
                                     glong grid_cols,
                                     glong grid_rows)
{
  glong cur_cols, cur_rows;

  server->remote_grid_cols = grid_cols;
  server->remote_grid_rows = grid_rows;
  server->remote_grid_valid = TRUE;

  terminal_screen_get_size (server->attached_screen,
                            &cur_cols, &cur_rows);
  share_debug_log ("apply target %ldx%ld cur %ldx%ld local=%d "
                   "maximized_or_fullscreen=%d attach_max=%ldx%ld",
                   grid_cols, grid_rows, cur_cols, cur_rows,
                   server->local_resized,
                   server->attached_window != NULL
                     && share_window_maximized_or_fullscreen (
                          server->attached_window),
                   server->attach_max_cols, server->attach_max_rows);
  if (grid_cols == cur_cols && grid_rows == cur_rows)
    {
      server->pending_remote_resize = FALSE;
      return;
    }

  if (!server->local_resized
      && server->attached_window != NULL
      && (grid_cols < cur_cols || grid_rows < cur_rows)
      && share_window_maximized_or_fullscreen (server->attached_window))
    {
      GdkWindow *gdk_window =
          gtk_widget_get_window (GTK_WIDGET (server->attached_window));
      if (terminal_share_should_record_restore_state (
              server->unmaximized_for_remote))
        {
          server->restore_maximized =
              gtk_window_is_maximized (
                  GTK_WINDOW (server->attached_window));
          server->restore_fullscreen =
              gdk_window != NULL
              && (gdk_window_get_state (gdk_window)
                  & GDK_WINDOW_STATE_FULLSCREEN) != 0;
          share_debug_log ("restore state recorded (first "
                           "unmaximize): restore_maximized=%d "
                           "restore_fullscreen=%d",
                           server->restore_maximized,
                           server->restore_fullscreen);
        }
      else
        share_debug_log ("restore state preserved (not "
                         "re-recorded): restore_maximized=%d "
                         "restore_fullscreen=%d",
                         server->restore_maximized,
                         server->restore_fullscreen);
      share_debug_log ("unmaximizing for remote (restore_maximized=%d "
                       "restore_fullscreen=%d)",
                       server->restore_maximized,
                       server->restore_fullscreen);
      gtk_window_unfullscreen (GTK_WINDOW (server->attached_window));
      gtk_window_unmaximize (GTK_WINDOW (server->attached_window));
      server->unmaximized_for_remote = TRUE;
    }

  share_server_remote_resize_pending (server, TRUE);
  if (!share_window_maximized_or_fullscreen (server->attached_window))
    share_server_force_target_geometry (server, "apply");
  else
    {
      /* Unmaximize still in flight: set_size will be dropped,
       * window-state/allocate/retry force the geometry once
       * the state clears. */
      share_debug_log ("apply: still maximized/fullscreen, "
                       "geometry forced on state clear");
      terminal_screen_set_size (server->attached_screen,
                                grid_cols, grid_rows);
      share_server_schedule_remote_retry (server);
    }
  share_server_schedule_snapshot (server);
}

/* Settled while attached, then the window is maximized or
 * fullscreened (remote menu Fullscreen, host F11): the size
 * rule says the remote target wins while attached, so undo the
 * state change and re-apply the target.  The original restore
 * state is preserved (apply records it only the first time),
 * so detach still returns to the pre-attach state, not to
 * fullscreen.  A plain local drag after settle is not a state
 * change and still wins as a local resize. */
static void
share_server_defend_remote_target (TerminalShareServer *server,
                                   const gchar *reason)
{
  glong cur_cols, cur_rows;

  if (server->attached_window == NULL
      || server->attached_screen == NULL
      || server->pending_remote_resize)
    return;
  terminal_screen_get_size (server->attached_screen,
                            &cur_cols, &cur_rows);
  if (!terminal_share_should_defend_remote_target (
          server->local_resized, server->remote_grid_valid,
          share_window_maximized_or_fullscreen (
              server->attached_window),
          cur_cols, cur_rows,
          server->remote_grid_cols, server->remote_grid_rows))
    return;
  share_debug_log ("defend target (%s): cur %ldx%ld target %ldx%ld "
                   "maximized/fullscreen while attached, undoing; "
                   "restore flags preserved (maximized=%d "
                   "fullscreen=%d)",
                   reason, cur_cols, cur_rows,
                   server->remote_grid_cols, server->remote_grid_rows,
                   server->restore_maximized,
                   server->restore_fullscreen);
  share_server_apply_remote_grid_size (server,
                                       server->remote_grid_cols,
                                       server->remote_grid_rows);
}

/* A maximized/fullscreen window whose grid has grown past the
 * recorded ceiling (geometry was still in flight at attach, so
 * pre_attach was recorded small) must not stay capped small:
 * the maximized grid is the real host maximum.  Checked on
 * RESIZE and on every allocation/state event, since the
 * maximized geometry may land after the RESIZE that computed
 * the target; a raised ceiling recomputes the target from the
 * last client size.  Never after a local resize: then the
 * host user's size is the ceiling. */
static void
share_server_raise_attach_max_if_maximized (TerminalShareServer *server,
                                            gboolean reapply)
{
  glong cur_cols, cur_rows, grid_cols, grid_rows;

  if (server->attached_window == NULL
      || server->attached_screen == NULL
      || server->local_resized
      || !share_window_maximized_or_fullscreen (server->attached_window))
    return;
  /* Only for geometry still in flight at attach (pending, or
   * before the first RESIZE).  Settled, a fullscreen grid past
   * the ceiling is a state change to undo (defend path), not a
   * new ceiling: raising it would let a later RESIZE target
   * exceed the original host maximum. */
  if (!server->pending_remote_resize && server->remote_grid_valid)
    return;
  terminal_screen_get_size (server->attached_screen,
                            &cur_cols, &cur_rows);
  if (cur_cols <= server->attach_max_cols
      && cur_rows <= server->attach_max_rows)
    return;
  if (cur_cols > server->attach_max_cols)
    server->attach_max_cols = cur_cols;
  if (cur_rows > server->attach_max_rows)
    server->attach_max_rows = cur_rows;
  share_debug_log ("attach_max raised to %ldx%ld (maximized grid)",
                   server->attach_max_cols, server->attach_max_rows);
  if (!reapply || server->remote_client_cols < 1
      || server->remote_client_rows <= TERMSHARE_CHROME_ROWS)
    return;
  grid_cols = MIN (server->attach_max_cols, server->remote_client_cols);
  grid_rows = MIN (server->attach_max_rows,
                   server->remote_client_rows - TERMSHARE_CHROME_ROWS);
  if (!server->remote_grid_valid
      || grid_cols != server->remote_grid_cols
      || grid_rows != server->remote_grid_rows)
    share_server_apply_remote_grid_size (server, grid_cols, grid_rows);
}

static gboolean
share_window_state_cb (GtkWidget *widget,
                       GdkEventWindowState *event,
                       gpointer user_data)
{
  TerminalShareServer *server = user_data;

  (void) widget;
  share_debug_log ("window-state event changed=0x%x new=0x%x "
                   "pending=%d local=%d maximized_or_fullscreen=%d",
                   (unsigned) event->changed_mask,
                   (unsigned) event->new_window_state,
                   server->pending_remote_resize, server->local_resized,
                   server->attached_window != NULL
                     && share_window_maximized_or_fullscreen (
                          server->attached_window));
  share_server_raise_attach_max_if_maximized (server, TRUE);
  share_server_defend_remote_target (server, "window-state");
  if (server->attached_window == NULL
      || server->attached_screen == NULL
      || !server->remote_grid_valid
      || !server->pending_remote_resize
      || server->local_resized)
    return FALSE;
  if (share_window_maximized_or_fullscreen (server->attached_window))
    {
      /* Unfullscreen landed maximized, or the state has not
       * cleared yet: retry unmaximizes again and extends the
       * deadline instead of waiting for a clear that the
       * maximized landing will never produce. */
      share_server_retry_remote_grid_size (server);
      return FALSE;
    }

  /* The WM cleared maximized/fullscreen: the unmaximize geometry
   * may still be in flight, so restart the settle window and
   * drive the grid to the remote target. */
  share_server_remote_resize_pending (server, FALSE);
  share_server_retry_remote_grid_size (server);
  return FALSE;
}

static void
share_window_allocate_cb (GtkWidget *widget,
                          GtkAllocation *allocation,
                          gpointer user_data)
{
  TerminalShareServer *server = user_data;
  if (server->pending_remote_resize)
    {
      gint win_x = 0, win_y = 0;
      gtk_window_get_position (GTK_WINDOW (widget), &win_x, &win_y);
      share_debug_log ("allocate: %dx%d at %d,%d pending target "
                       "%ldx%ld local=%d",
                       allocation->width, allocation->height,
                       win_x, win_y, server->remote_grid_cols,
                       server->remote_grid_rows, server->local_resized);
    }
  /* Allocation landed: maximized geometry may have raised the
   * real host maximum past a small recorded ceiling; then, if
   * the grid is still not at the remote target, re-apply
   * set_size now that the WM geometry is in, instead of
   * leaving the host at the intermediate size. */
  share_server_raise_attach_max_if_maximized (user_data, TRUE);
  share_server_defend_remote_target (user_data, "allocate");
  share_server_retry_remote_grid_size (user_data);
}



/* ------------------------------------------------------------------ */
/* Attached session signal handlers                                    */
/* ------------------------------------------------------------------ */

static void
share_contents_changed_cb (VteTerminal *terminal,
                           gpointer user_data)
{
  TerminalShareServer *server = user_data;
  (void) terminal;
  share_server_schedule_snapshot (server);
}

static void
share_title_changed_cb (TerminalScreen *screen,
                        GParamSpec *pspec,
                        gpointer user_data)
{
  TerminalShareServer *server = user_data;
  (void) screen;
  (void) pspec;
  share_server_send_tabbar (server);
}

static void
share_server_connect_screen (TerminalShareServer *server,
                             TerminalScreen *screen)
{
  VteTerminal *terminal = terminal_screen_get_terminal (screen);
  if (terminal != NULL)
    server->contents_handler =
        g_signal_connect (terminal, "contents-changed",
                          G_CALLBACK (share_contents_changed_cb), server);
  server->title_handler =
      g_signal_connect (screen, "notify::title",
                        G_CALLBACK (share_title_changed_cb), server);
}

static void
share_server_disconnect_screen (TerminalShareServer *server)
{
  TerminalScreen *screen = server->attached_screen;
  VteTerminal *terminal;
  if (screen == NULL)
    return;
  terminal = terminal_screen_get_terminal (screen);
  if (terminal != NULL && server->contents_handler != 0)
    g_signal_handler_disconnect (terminal, server->contents_handler);
  if (server->title_handler != 0)
    g_signal_handler_disconnect (screen, server->title_handler);
  server->contents_handler = 0;
  server->title_handler = 0;
}

static void
share_server_switch_to_screen (TerminalShareServer *server,
                               TerminalScreen *screen)
{
  if (server->attached_screen == screen)
    return;
  share_server_disconnect_screen (server);
  if (server->attached_screen != NULL)
    g_object_remove_weak_pointer (G_OBJECT (server->attached_screen),
                                  (gpointer *) &server->attached_screen);
  server->attached_screen = screen;
  if (screen != NULL)
    {
      g_object_add_weak_pointer (G_OBJECT (screen),
                                 (gpointer *) &server->attached_screen);
      share_server_connect_screen (server, screen);
    }
  server->has_snapshot = FALSE;
  if (server->snapshot_timeout_id != 0)
    {
      g_source_remove (server->snapshot_timeout_id);
      server->snapshot_timeout_id = 0;
    }
  terminal_screen_share_snapshot_free (server->last_lines,
                                       server->last_rows);
  server->last_lines = NULL;
}

static void
share_switch_page_cb (GtkNotebook *notebook,
                      GtkWidget *page,
                      guint page_num,
                      gpointer user_data)
{
  TerminalShareServer *server = user_data;
  (void) notebook;
  (void) page_num;
  if (!TERMINAL_IS_SCREEN (page))
    return;
  share_server_switch_to_screen (server, TERMINAL_SCREEN (page));
  share_server_send_tabbar (server);
  share_server_schedule_snapshot (server);
}

static void
share_page_changed_cb (GtkNotebook *notebook,
                       GtkWidget *page,
                       guint page_num,
                       gpointer user_data)
{
  TerminalShareServer *server = user_data;
  (void) notebook;
  (void) page;
  (void) page_num;
  /* A tab was added or removed: the tab bar changed, and if the
   * attached tab itself was removed, follow the new active tab. */
  if (server->attached_window != NULL)
    {
      TerminalScreen *active =
          terminal_window_get_active (server->attached_window);
      if (active != NULL && active != server->attached_screen)
        share_server_switch_to_screen (server, active);
      else if (active == NULL)
        {
          share_server_client_close (server);
          return;
        }
    }
  share_server_send_tabbar (server);
  share_server_schedule_snapshot (server);
}

static void
share_attached_window_destroy_cb (GtkWidget *window,
                                  gpointer user_data)
{
  TerminalShareServer *server = user_data;
  (void) window;
  /* The window is going away: tell the client, then clear state
   * without touching the dying window's notebook or handlers (they
   * die with it) and without trying to restore its size. */
  if (server->client_active)
    {
      GBytes *frame = terminal_share_encode_frame ("BYE Window closed\n",
                                                   strlen ("BYE Window closed\n"));
      gsize size;
      gconstpointer data = g_bytes_get_data (frame, &size);
      GOutputStream *out =
          g_io_stream_get_output_stream (G_IO_STREAM (server->client_conn));
      g_output_stream_write_all (out, data, size, NULL, NULL, NULL);
      g_bytes_unref (frame);
    }
  if (server->snapshot_timeout_id != 0)
    {
      g_source_remove (server->snapshot_timeout_id);
      server->snapshot_timeout_id = 0;
    }
  if (server->remote_retry_timeout_id != 0)
    {
      g_source_remove (server->remote_retry_timeout_id);
      server->remote_retry_timeout_id = 0;
    }
  terminal_screen_share_snapshot_free (server->last_lines,
                                       server->last_rows);
  server->last_lines = NULL;
  server->has_snapshot = FALSE;
  /* Remove the weak pointers first: otherwise the dying window's
   * later finalise would overwrite a newer attachment in this field. */
  if (server->attached_window != NULL)
    g_object_remove_weak_pointer (G_OBJECT (server->attached_window),
                                  (gpointer *) &server->attached_window);
  if (server->attached_screen != NULL)
    g_object_remove_weak_pointer (G_OBJECT (server->attached_screen),
                                  (gpointer *) &server->attached_screen);
  server->attached_window = NULL;
  server->attached_screen = NULL;
  server->switch_handler = 0;
  server->page_added_handler = 0;
  server->page_removed_handler = 0;
  server->contents_handler = 0;
  server->title_handler = 0;
  server->attached_window_destroy_handler = 0;
  server->window_state_handler = 0;
  server->window_allocate_handler = 0;
  server->unmaximized_for_remote = FALSE;
  server->restore_maximized = FALSE;
  server->restore_fullscreen = FALSE;
  server->pending_remote_resize = FALSE;
  server->remote_grid_valid = FALSE;
  server->remote_client_cols = 0;
  server->remote_client_rows = 0;
  share_server_client_close (server);
}

/* ------------------------------------------------------------------ */
/* Client lifecycle                                                    */
/* ------------------------------------------------------------------ */

static void
share_server_detach_session (TerminalShareServer *server,
                             gboolean restore_size)
{
  TerminalScreen *screen = server->attached_screen;
  TerminalWindow *window = server->attached_window;

  share_debug_log ("detach restore_size=%d screen=%p window=%p "
                   "local=%d pending=%d pre_attach=%ldx%ld "
                   "unmaximized_for_remote=%d restore_maximized=%d "
                   "restore_fullscreen=%d",
                   restore_size, (void *) screen, (void *) window,
                   server->local_resized, server->pending_remote_resize,
                   server->pre_attach_cols, server->pre_attach_rows,
                   server->unmaximized_for_remote,
                   server->restore_maximized,
                   server->restore_fullscreen);
  if (server->snapshot_timeout_id != 0)
    {
      g_source_remove (server->snapshot_timeout_id);
      server->snapshot_timeout_id = 0;
    }
  if (server->remote_retry_timeout_id != 0)
    {
      g_source_remove (server->remote_retry_timeout_id);
      server->remote_retry_timeout_id = 0;
    }
  if (server->attached_window != NULL)
    {
      GtkNotebook *notebook = share_window_notebook (server->attached_window);
      if (server->attached_window_destroy_handler != 0)
        g_signal_handler_disconnect (server->attached_window,
                                     server->attached_window_destroy_handler);
      server->attached_window_destroy_handler = 0;
      if (server->window_state_handler != 0)
        g_signal_handler_disconnect (server->attached_window,
                                     server->window_state_handler);
      server->window_state_handler = 0;
      if (server->window_allocate_handler != 0)
        g_signal_handler_disconnect (server->attached_window,
                                     server->window_allocate_handler);
      server->window_allocate_handler = 0;
      if (server->switch_handler != 0)
        g_signal_handler_disconnect (notebook, server->switch_handler);
      if (server->page_added_handler != 0)
        g_signal_handler_disconnect (notebook, server->page_added_handler);
      if (server->page_removed_handler != 0)
        g_signal_handler_disconnect (notebook, server->page_removed_handler);
      server->switch_handler = 0;
      server->page_added_handler = 0;
      server->page_removed_handler = 0;
      g_object_remove_weak_pointer (G_OBJECT (server->attached_window),
                                    (gpointer *) &server->attached_window);
      server->attached_window = NULL;
    }
  share_server_disconnect_screen (server);
  if (server->attached_screen != NULL)
    {
      g_object_remove_weak_pointer (G_OBJECT (server->attached_screen),
                                    (gpointer *) &server->attached_screen);
      server->attached_screen = NULL;
    }

  if (restore_size && screen != NULL && !server->local_resized)
    {
      glong cols, rows;
      terminal_screen_get_size (screen, &cols, &rows);
      share_debug_log ("restore: cur %ldx%ld pre_attach %ldx%ld "
                       "maximized_now=%d", cols, rows,
                       server->pre_attach_cols, server->pre_attach_rows,
                       window != NULL
                         && gtk_window_is_maximized (GTK_WINDOW (window)));
      if (server->unmaximized_for_remote && window != NULL
          && (server->restore_maximized || server->restore_fullscreen))
        {
          /* Re-maximize/fullscreen only: maximized geometry
           * defines the grid, and a set_size to the pre-attach
           * grid first issues a gtk_window_resize that can race
           * and override the maximize request in the WM.
           * Maximize first, fullscreen last: fullscreen-then-
           * maximize ended maximized-only at 190x49 instead of
           * fullscreen 190x53 (live 2026-12-22).  Only states
           * originally present are restored. */
          share_debug_log ("restore: flags maximized=%d "
                           "fullscreen=%d (maximize first, "
                           "fullscreen last)",
                           server->restore_maximized,
                           server->restore_fullscreen);
          if (server->restore_maximized)
            {
              share_debug_log ("restore: gtk_window_maximize");
              gtk_window_maximize (GTK_WINDOW (window));
            }
          if (server->restore_fullscreen)
            {
              share_debug_log ("restore: gtk_window_fullscreen");
              gtk_window_fullscreen (GTK_WINDOW (window));
            }
        }
      else if (cols != server->pre_attach_cols
               || rows != server->pre_attach_rows)
        {
          /* set_size alone does not move the window: a small
           * launcher window grown for the remote must shrink
           * back to its original size, so issue the explicit
           * incremental window resize too. */
          glong char_width = 0, char_height = 0;
          gint win_w = 0, win_h = 0, est_w, est_h;
          terminal_screen_get_geometry (screen, &char_width,
                                        &char_height, NULL, NULL);
          if (window != NULL)
            gtk_window_get_size (GTK_WINDOW (window),
                                 &win_w, &win_h);
          est_w = terminal_share_target_pixel_size (
              win_w, char_width, cols, server->pre_attach_cols);
          est_h = terminal_share_target_pixel_size (
              win_h, char_height, rows, server->pre_attach_rows);
          share_debug_log ("restore: set_size %ldx%ld cur "
                           "%ldx%ld win_px %dx%d resize_px %dx%d",
                           server->pre_attach_cols,
                           server->pre_attach_rows, cols, rows,
                           win_w, win_h, est_w, est_h);
          if (window != NULL
              && gtk_widget_get_realized (GTK_WIDGET (window)))
            terminal_screen_set_window_geometry_hints (
                screen, GTK_WINDOW (window));
          terminal_screen_set_size (screen, server->pre_attach_cols,
                                    server->pre_attach_rows);
          if (window != NULL
              && gtk_widget_get_realized (GTK_WIDGET (window))
              && win_w > 0 && win_h > 0)
            gtk_window_resize (GTK_WINDOW (window), est_w, est_h);
        }
    }
  else
    share_debug_log ("restore: SKIPPED restore_size=%d screen=%p "
                     "local=%d", restore_size, (void *) screen,
                     server->local_resized);
  server->unmaximized_for_remote = FALSE;
  server->restore_maximized = FALSE;
  server->restore_fullscreen = FALSE;
  server->remote_grid_valid = FALSE;
  server->remote_client_cols = 0;
  server->remote_client_rows = 0;

  terminal_screen_share_snapshot_free (server->last_lines,
                                       server->last_rows);
  server->last_lines = NULL;
  server->has_snapshot = FALSE;
  server->pending_remote_resize = FALSE;
  server->local_resized = FALSE;
}

static void
share_server_client_close (TerminalShareServer *server)
{
  gboolean was_active = server->client_active;

  if (server->reader != NULL)
    {
      terminal_share_frame_reader_free (server->reader);
      server->reader = NULL;
    }
  if (server->writer != NULL)
    {
      terminal_share_frame_writer_free (server->writer);
      server->writer = NULL;
    }
  if (server->client_conn != NULL)
    {
      g_io_stream_close (G_IO_STREAM (server->client_conn), NULL, NULL);
      g_clear_object (&server->client_conn);
    }
  server->client_active = FALSE;
  if (was_active)
    share_server_set_client_connected (server, FALSE);
}

static void
share_server_client_frame_cb (const guint8 *data,
                              gsize len,
                              gpointer user_data)
{
  TerminalShareServer *server = user_data;
  gchar *text;

  if (len >= 6 && memcmp (data, "INPUT ", 6) == 0)
    {
      if (server->attached_screen != NULL && len > 6)
        terminal_screen_feed_data (server->attached_screen,
                                   (const gchar *) data + 6, len - 6);
      return;
    }

  /* Text commands: copy to a NUL-terminated buffer for parsing. */
  text = g_strndup ((const gchar *) data, len);

  if (g_str_has_prefix (text, "LIST"))
    {
      GList *windows = gtk_window_list_toplevels ();
      GList *lp;
      GString *s = g_string_new ("LIST\n");
      for (lp = windows; lp != NULL; lp = lp->next)
        {
          GtkWindow *win = GTK_WINDOW (lp->data);
          TerminalWindow *window;
          GtkNotebook *notebook;
          gint n_pages, i;
          guint id;
          gchar *win_title;
          gchar *clean;
          if (!TERMINAL_IS_WINDOW (win))
            continue;
          window = TERMINAL_WINDOW (win);
          id = share_server_register_window (server, window);
          win_title = sanitize_title (gtk_window_get_title (win));
          clean = win_title;
          /* Host maximum capacity as an optional trailing
           * field, so the client picker can show the resulting
           * grid math before attach (local 209x45 capped by
           * host max 190x49 is a 190x42 grid, not "using
           * 209x45"; a small 80x23 launcher window reports the
           * screen capacity it can grow to, not 80x23).  Old
           * clients split on tabs and ignore fields past the
           * title. */
          {
            TerminalScreen *active = terminal_window_get_active (window);
            glong host_cols = 0, host_rows = 0;
            if (active != NULL)
              share_window_capacity (window, active, &host_cols,
                                     &host_rows, "list");
            if (host_cols > 0 && host_rows > 0)
              g_string_append_printf (s, "WINDOW %u\t%s\t%ldx%ld\n",
                                      id, clean, host_cols, host_rows);
            else
              g_string_append_printf (s, "WINDOW %u\t%s\n", id, clean);
          }
          g_free (clean);
          notebook = share_window_notebook (window);
          n_pages = gtk_notebook_get_n_pages (notebook);
          for (i = 0; i < n_pages; i++)
            {
              GtkWidget *page = gtk_notebook_get_nth_page (notebook, i);
              gchar *title, *tclean;
              if (!TERMINAL_IS_SCREEN (page))
                continue;
              title = terminal_screen_get_title (TERMINAL_SCREEN (page));
              tclean = sanitize_title (title);
              g_string_append_printf (
                  s, "TAB %u\t%u\t%d\t%s\n", id,
                  terminal_screen_get_session_id (TERMINAL_SCREEN (page)),
                  (TERMINAL_SCREEN (page)
                       == terminal_window_get_active (window)) ? 1 : 0,
                  tclean);
              g_free (tclean);
              g_free (title);
            }
        }
      g_list_free (windows);
      g_string_append (s, "END\n");
      terminal_share_frame_writer_queue_text (server->writer, s->str);
      g_string_free (s, TRUE);
    }
  else if (g_str_has_prefix (text, "ATTACH "))
    {
      guint id = 0;
      TerminalWindow *window;
      TerminalScreen *screen;
      GtkNotebook *notebook;
      if (sscanf (text, "ATTACH %u", &id) != 1
          || (window = share_server_find_window (server, id)) == NULL)
        {
          terminal_share_frame_writer_queue_text (server->writer,
                                                  "ERROR No such window\n");
          g_free (text);
          return;
        }
      screen = terminal_window_get_active (window);
      if (screen == NULL)
        {
          terminal_share_frame_writer_queue_text (server->writer,
                                                  "ERROR Window has no tabs\n");
          g_free (text);
          return;
        }
      if (server->attached_window != NULL)
        share_server_detach_session (server, TRUE);
      server->attached_window = window;
      g_object_add_weak_pointer (G_OBJECT (window),
                                 (gpointer *) &server->attached_window);
      server->attached_window_destroy_handler =
          g_signal_connect (window, "destroy",
                            G_CALLBACK (share_attached_window_destroy_cb),
                            server);
      notebook = share_window_notebook (window);
      server->switch_handler =
          g_signal_connect (notebook, "switch-page",
                            G_CALLBACK (share_switch_page_cb), server);
      server->page_added_handler =
          g_signal_connect (notebook, "page-added",
                            G_CALLBACK (share_page_changed_cb), server);
      server->page_removed_handler =
          g_signal_connect (notebook, "page-removed",
                            G_CALLBACK (share_page_changed_cb), server);
      server->attached_screen = screen;
      g_object_add_weak_pointer (G_OBJECT (screen),
                                 (gpointer *) &server->attached_screen);
      share_server_connect_screen (server, screen);
      terminal_screen_get_size (screen, &server->pre_attach_cols,
                                &server->pre_attach_rows);
      /* Ceiling is host capacity, not the current window: a
       * small launcher window may grow to the remote size
       * bounded by the screen; pre_attach (restored on
       * detach) stays the original small size. */
      share_window_capacity (window, screen,
                             &server->attach_max_cols,
                             &server->attach_max_rows, "attach");
      server->local_resized = FALSE;
      server->pending_remote_resize = FALSE;
      server->unmaximized_for_remote = FALSE;
      server->restore_maximized = FALSE;
      server->restore_fullscreen = FALSE;
      server->remote_grid_valid = FALSE;
  server->remote_client_cols = 0;
  server->remote_client_rows = 0;
      server->window_state_handler =
          g_signal_connect (window, "window-state-event",
                            G_CALLBACK (share_window_state_cb),
                            server);
      server->window_allocate_handler =
          g_signal_connect (window, "size-allocate",
                            G_CALLBACK (share_window_allocate_cb),
                            server);
      share_debug_log ("attach window_id=%u pre_attach=%ldx%ld "
                       "maximized=%d fullscreen=%d", id,
                       server->pre_attach_cols, server->pre_attach_rows,
                       gtk_window_is_maximized (GTK_WINDOW (window)),
                       share_window_maximized_or_fullscreen (window));
      share_server_set_client_connected (server, TRUE);
      share_server_send_sync (server);
    }
  else if (g_str_has_prefix (text, "RESIZE "))
    {
      glong client_cols = 0, client_rows = 0;
      glong grid_cols, grid_rows;
      if (sscanf (text, "RESIZE %ld %ld", &client_cols,
                  &client_rows) == 2
          && server->attached_screen != NULL)
        {
          if (client_rows <= TERMSHARE_CHROME_ROWS || client_cols < 1)
            {
              terminal_share_frame_writer_queue_text (
                  server->writer, "ERROR Remote terminal too small\n");
            }
          else
            {
              server->remote_client_cols = client_cols;
              server->remote_client_rows = client_rows;
              if (!server->local_resized
                  && server->attached_window != NULL)
                {
                  /* Recompute capacity at RESIZE (window may
                   * have moved monitors); never lower a
                   * ceiling already raised, and never raise
                   * past a local resize, which owns the size. */
                  glong cap_cols, cap_rows;
                  share_window_capacity (
                      server->attached_window,
                      server->attached_screen,
                      &cap_cols, &cap_rows, "resize");
                  if (cap_cols > server->attach_max_cols)
                    server->attach_max_cols = cap_cols;
                  if (cap_rows > server->attach_max_rows)
                    server->attach_max_rows = cap_rows;
                }
              share_server_raise_attach_max_if_maximized (server,
                                                          FALSE);
              grid_cols = MIN (server->attach_max_cols, client_cols);
              grid_rows = MIN (server->attach_max_rows,
                               client_rows - TERMSHARE_CHROME_ROWS);
              share_debug_log ("RESIZE client %ldx%ld attach_max "
                               "%ldx%ld target %ldx%ld local=%d",
                               client_cols, client_rows,
                               server->attach_max_cols,
                               server->attach_max_rows,
                               grid_cols, grid_rows,
                               server->local_resized);
              share_server_apply_remote_grid_size (server, grid_cols,
                                                   grid_rows);
            }
        }
    }
  else if (g_str_has_prefix (text, "GOTO "))
    {
      /* Tab-jump: switch the notebook page directly. Do not
       * forward the key to the host and do not go through the
       * host's tab accelerators (commented out for Jammy). The
       * switch-page signal then sends TABBAR + a fresh SYNC via
       * the existing host-initiated-switch path. <n> is 1-based,
       * as shown by the client's jump-mode indices. Out of range
       * (or no attached window): silently ignore -- tabs may
       * have changed since the TABBAR frame the client used. */
      gint n = 0;
      if (server->attached_window != NULL
          && sscanf (text, "GOTO %d", &n) == 1)
        {
          GtkNotebook *notebook =
              share_window_notebook (server->attached_window);
          gint n_pages = gtk_notebook_get_n_pages (notebook);
          if (n >= 1 && n <= n_pages)
            gtk_notebook_set_current_page (notebook, n - 1);
        }
    }
  else if (g_str_has_prefix (text, "MENU-ACTIVATE "))
    {
      /* Remote menu access: activate one item of the attached
       * window's menu bar. Never reply, not even ERROR: the
       * client leaves menu mode as soon as it sends this, and an
       * ERROR outside menu mode would make it quit. A stale path
       * or label is a silent no-op (validated in
       * terminal_window_share_menu_activate). */
      gchar *rest = text + strlen ("MENU-ACTIVATE ");
      gchar *tab = strchr (rest, '\t');
      if (tab != NULL && server->attached_window != NULL)
        {
          gchar *path = g_strndup (rest, tab - rest);
          gchar *label = g_strdup (tab + 1);
          gsize label_len = strlen (label);
          while (label_len > 0
                 && (label[label_len - 1] == '\n'
                     || label[label_len - 1] == '\r'))
            label[--label_len] = '\0';
          terminal_window_share_menu_activate (
              server->attached_window, path, label);
          g_free (path);
          g_free (label);
        }
    }
  else if (g_strcmp0 (text, "MENU\n") == 0
           || g_strcmp0 (text, "MENU") == 0)
    {
      /* Remote menu access: send the attached window's menu
       * structure. An old server answers ERROR Unknown command
       * here; the client treats ERROR while awaiting a menu as
       * "menu unavailable" and stays attached. */
      if (server->attached_window != NULL)
        {
          gchar *snapshot = terminal_window_share_menu_snapshot (
              server->attached_window);
          if (snapshot != NULL)
            {
              terminal_share_frame_writer_queue_text (server->writer,
                                                      snapshot);
              g_free (snapshot);
            }
        }
      else
        {
          terminal_share_frame_writer_queue_text (
              server->writer, "ERROR No window attached\n");
        }
    }
  else if (g_str_has_prefix (text, "DETACH"))
    {
      share_server_detach_session (server, TRUE);
      share_server_client_close (server);
    }
  else
    {
      terminal_share_frame_writer_queue_text (server->writer,
                                              "ERROR Unknown command\n");
    }

  g_free (text);
}

static void
share_server_client_end_cb (gpointer user_data)
{
  TerminalShareServer *server = user_data;
  /* EOF or read error: the client is gone. This is the one
   * disconnect path that must never touch the host sessions. */
  share_server_detach_session (server, TRUE);
  share_server_client_close (server);
}

static gboolean
share_server_incoming_cb (GSocketService *service,
                          GSocketConnection *connection,
                          GObject *source_object,
                          gpointer user_data)
{
  TerminalShareServer *server = user_data;
  GSocket *sock;
  GCredentials *creds = NULL;
  GError *error = NULL;
  uid_t peer_uid = (uid_t) -1;
  (void) service;
  (void) source_object;

  if (server->client_active)
    {
      /* Single client only: a small synchronous BUSY write, then let
       * the service close this connection (return FALSE). */
      GBytes *frame = terminal_share_encode_frame ("BUSY\n", 5);
      gsize size;
      gconstpointer data = g_bytes_get_data (frame, &size);
      GOutputStream *out =
          g_io_stream_get_output_stream (G_IO_STREAM (connection));
      g_output_stream_write_all (out, data, size, NULL, NULL, NULL);
      g_bytes_unref (frame);
      return FALSE;
    }

  /* Defence in depth on top of the 0700 directory and 0600 socket:
   * only the current user may connect, whatever the permissions. */
  sock = g_socket_connection_get_socket (connection);
  creds = g_socket_get_credentials (sock, &error);
  if (creds == NULL)
    {
      g_clear_error (&error);
      return FALSE;
    }
  peer_uid = g_credentials_get_unix_user (creds, &error);
  g_object_unref (creds);
  if (error != NULL || peer_uid != getuid ())
    {
      g_clear_error (&error);
      return FALSE;
    }

  server->client_conn = g_object_ref (connection);
  server->client_active = TRUE;
  server->writer = terminal_share_frame_writer_new (
      g_io_stream_get_output_stream (G_IO_STREAM (connection)));
  terminal_share_frame_writer_queue_text (server->writer, "WELCOME 1\n");
  server->reader = terminal_share_frame_reader_new (
      g_io_stream_get_input_stream (G_IO_STREAM (connection)),
      share_server_client_frame_cb, share_server_client_end_cb, server);
  terminal_share_frame_reader_start (server->reader);
  return TRUE;
}



/* ------------------------------------------------------------------ */
/* Start / stop                                                        */
/* ------------------------------------------------------------------ */

gboolean
terminal_share_server_start (TerminalShareServer *server,
                             GError **error)
{
  gchar *dir;
  GSocketAddress *address;
  gboolean ok;

  g_return_val_if_fail (TERMINAL_IS_SHARE_SERVER (server), FALSE);
  if (server->sharing)
    return TRUE;

  dir = g_build_filename (g_get_user_runtime_dir (), "termshare",
                          NULL);
  if (g_mkdir_with_parents (dir, 0700) != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Cannot create %s", dir);
      g_free (dir);
      return FALSE;
    }
  /* Tighten an existing directory too; only this user may traverse
   * it, which is what makes the socket private. */
  g_chmod (dir, 0700);
  g_free (server->socket_path);
  server->socket_path =
      g_build_filename (g_get_user_runtime_dir (), "termshare",
                        "share.sock", NULL);

  if (g_file_test (server->socket_path, G_FILE_TEST_EXISTS))
    {
      /* Never unlink a live server's socket: probe it first. */
      GSocketClient *probe = g_socket_client_new ();
      GSocketAddress *probe_addr =
          g_unix_socket_address_new (server->socket_path);
      GSocketConnection *probe_conn =
          g_socket_client_connect (probe,
                                   G_SOCKET_CONNECTABLE (probe_addr),
                                   NULL, NULL);
      g_object_unref (probe_addr);
      g_object_unref (probe);
      if (probe_conn != NULL)
        {
          g_io_stream_close (G_IO_STREAM (probe_conn), NULL, NULL);
          g_object_unref (probe_conn);
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_ADDRESS_IN_USE,
                       "A sharing server is already listening on %s",
                       server->socket_path);
          return FALSE;
        }
      g_unlink (server->socket_path);
    }

  server->service = g_socket_service_new ();
  address = g_unix_socket_address_new (server->socket_path);
  ok = g_socket_listener_add_address (G_SOCKET_LISTENER (server->service),
                                      address, G_SOCKET_TYPE_STREAM,
                                      G_SOCKET_PROTOCOL_DEFAULT,
                                      NULL, NULL, error);
  g_object_unref (address);
  if (!ok)
    {
      g_clear_object (&server->service);
      return FALSE;
    }
  g_chmod (server->socket_path, 0600);
  g_signal_connect (server->service, "incoming",
                    G_CALLBACK (share_server_incoming_cb), server);
  g_socket_service_start (server->service);
  share_server_set_sharing (server, TRUE);
  return TRUE;
}

void
terminal_share_server_stop (TerminalShareServer *server)
{
  g_return_if_fail (TERMINAL_IS_SHARE_SERVER (server));
  if (!server->sharing)
    return;

  if (server->client_active)
    {
      GBytes *frame = terminal_share_encode_frame ("BYE Sharing stopped\n",
                                                   strlen ("BYE Sharing stopped\n"));
      gsize size;
      gconstpointer data = g_bytes_get_data (frame, &size);
      GOutputStream *out =
          g_io_stream_get_output_stream (G_IO_STREAM (server->client_conn));
      g_output_stream_write_all (out, data, size, NULL, NULL, NULL);
      g_bytes_unref (frame);
      share_server_detach_session (server, TRUE);
      share_server_client_close (server);
    }
  else
    {
      share_server_detach_session (server, TRUE);
    }

  if (server->service != NULL)
    {
      g_socket_service_stop (server->service);
      g_clear_object (&server->service);
    }
  if (server->socket_path != NULL)
    {
      g_unlink (server->socket_path);
      g_free (server->socket_path);
      server->socket_path = NULL;
    }
  share_server_set_sharing (server, FALSE);
}



/* ------------------------------------------------------------------ */
/* GObject                                                             */
/* ------------------------------------------------------------------ */

static void
terminal_share_server_get_property (GObject *object,
                                    guint prop_id,
                                    GValue *value,
                                    GParamSpec *pspec)
{
  TerminalShareServer *server = TERMINAL_SHARE_SERVER (object);
  switch (prop_id)
    {
    case PROP_SHARING:
      g_value_set_boolean (value, server->sharing);
      break;
    case PROP_CLIENT_CONNECTED:
      g_value_set_boolean (value, server->client_connected);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
terminal_share_server_finalize (GObject *object)
{
  TerminalShareServer *server = TERMINAL_SHARE_SERVER (object);
  if (server->sharing)
    terminal_share_server_stop (server);
  if (server->window_ids != NULL)
    g_hash_table_destroy (server->window_ids);
  g_free (server->socket_path);
  terminal_screen_share_snapshot_free (server->last_lines,
                                       server->last_rows);
  G_OBJECT_CLASS (terminal_share_server_parent_class)->finalize (object);
}

static void
terminal_share_server_class_init (TerminalShareServerClass *klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
  gobject_class->get_property = terminal_share_server_get_property;
  gobject_class->finalize = terminal_share_server_finalize;

  obj_properties[PROP_SHARING] =
      g_param_spec_boolean ("sharing", "Sharing", "Sharing is on",
                            FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  obj_properties[PROP_CLIENT_CONNECTED] =
      g_param_spec_boolean ("client-connected", "Client connected",
                            "A remote client is attached",
                            FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties (gobject_class, N_PROPERTIES,
                                     obj_properties);
}

static void
terminal_share_server_init (TerminalShareServer *server)
{
  server->window_ids = g_hash_table_new (g_direct_hash, g_direct_equal);
  server->next_window_id = 0;
}

TerminalShareServer *
terminal_share_server_get (void)
{
  if (singleton == NULL)
    singleton = g_object_new (TERMINAL_TYPE_SHARE_SERVER, NULL);
  return singleton;
}

gboolean
terminal_share_server_is_sharing (TerminalShareServer *server)
{
  g_return_val_if_fail (TERMINAL_IS_SHARE_SERVER (server), FALSE);
  return server->sharing;
}

gboolean
terminal_share_server_has_client (TerminalShareServer *server)
{
  g_return_val_if_fail (TERMINAL_IS_SHARE_SERVER (server), FALSE);
  return server->client_connected;
}

const gchar *
terminal_share_server_get_socket_path (TerminalShareServer *server)
{
  g_return_val_if_fail (TERMINAL_IS_SHARE_SERVER (server), NULL);
  return server->socket_path;
}
