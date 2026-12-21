/*-
 * Copyright (c) 2004 os-cillation e.K.
 *
 * Written by Benedikt Meurer <benny@xfce.org>.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 2 of the License, or (at your option)
 * any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef TERMINAL_SCREEN_H
#define TERMINAL_SCREEN_H

#include <gtk/gtk.h>

#include "terminal-options.h"
#include "terminal-private.h"

G_BEGIN_DECLS

#define TERMINAL_TYPE_SCREEN (terminal_screen_get_type ())
G_DECLARE_FINAL_TYPE (TerminalScreen, terminal_screen, TERMINAL, SCREEN, GtkOverlay)

TerminalScreen *
terminal_screen_new (TerminalTabAttr *attr,
                     glong columns,
                     glong rows);

void
terminal_screen_launch_child (TerminalScreen *screen);

const gchar *
terminal_screen_get_custom_title (TerminalScreen *screen);
void
terminal_screen_set_custom_title (TerminalScreen *screen,
                                  const gchar *title);

void
terminal_screen_get_size (TerminalScreen *screen,
                          glong *width_chars,
                          glong *height_chars);
void
terminal_screen_set_size (TerminalScreen *screen,
                          glong width_chars,
                          glong height_chars);

void
terminal_screen_get_geometry (TerminalScreen *screen,
                              glong *char_width,
                              glong *char_height,
                              gint *xpad,
                              gint *ypad);

void
terminal_screen_set_window_geometry_hints (TerminalScreen *screen,
                                           GtkWindow *window);

void
terminal_screen_force_resize_window (TerminalScreen *screen,
                                     GtkWindow *window,
                                     glong force_columns,
                                     glong force_rows);

gchar *
terminal_screen_get_title (TerminalScreen *screen);

const gchar *
terminal_screen_get_working_directory (TerminalScreen *screen);
void
terminal_screen_set_working_directory (TerminalScreen *screen,
                                       const gchar *directory);

gboolean
terminal_screen_has_selection (TerminalScreen *screen);

void
terminal_screen_copy_clipboard (TerminalScreen *screen);
void
terminal_screen_copy_clipboard_html (TerminalScreen *screen);
void
terminal_screen_paste_clipboard (TerminalScreen *screen);
void
terminal_screen_paste_primary (TerminalScreen *screen);

void
terminal_screen_select_all (TerminalScreen *screen);

void
terminal_screen_reset (TerminalScreen *screen,
                       gboolean clear);

GSList *
terminal_screen_get_restart_command (TerminalScreen *screen);

void
terminal_screen_reset_activity (TerminalScreen *screen);

GtkWidget *
terminal_screen_get_tab_label (TerminalScreen *screen);

void
terminal_screen_focus (TerminalScreen *screen);

const gchar *
terminal_screen_get_encoding (TerminalScreen *screen);
void
terminal_screen_set_encoding (TerminalScreen *screen,
                              const gchar *charset);

void
terminal_screen_search_set_gregex (TerminalScreen *screen,
                                   VteRegex *regex,
                                   gboolean wrap_around);
gboolean
terminal_screen_search_has_gregex (TerminalScreen *screen);

void
terminal_screen_search_find_next (TerminalScreen *screen);
void
terminal_screen_search_find_previous (TerminalScreen *screen);

void
terminal_screen_update_scrolling_bar (TerminalScreen *screen);

void
terminal_screen_update_font (TerminalScreen *screen);

gboolean
terminal_screen_get_input_enabled (TerminalScreen *screen);
void
terminal_screen_set_input_enabled (TerminalScreen *screen,
                                   gboolean enabled);

gboolean
terminal_screen_get_scroll_on_output (TerminalScreen *screen);
void
terminal_screen_set_scroll_on_output (TerminalScreen *screen,
                                      gboolean enabled);

void
terminal_screen_save_contents (TerminalScreen *screen,
                               GOutputStream *stream,
                               GError *error);

gboolean
terminal_screen_has_foreground_process (TerminalScreen *screen);

void
terminal_screen_feed_text (TerminalScreen *screen,
                           const char *text);

/* termshare: feed exactly len bytes (may contain NULs) to the child. */
void
terminal_screen_feed_data (TerminalScreen *screen,
                           const char *data,
                           gsize len);

/* termshare: the VTE widget behind this screen, borrowed. */
VteTerminal *
terminal_screen_get_terminal (TerminalScreen *screen);

/* termshare: the process-lifetime session id already assigned to this
 * screen at creation time. */
guint
terminal_screen_get_session_id (TerminalScreen *screen);

/* termshare: snapshot of the visible grid for remote rendering.
 * On success, *lines_out holds exactly *rows strings (possibly
 * empty), *cursor_row is a visible row, and the caller frees the
 * array with terminal_screen_share_snapshot_free(). */
gboolean
terminal_screen_get_share_snapshot (TerminalScreen *screen,
                                    glong *cols,
                                    glong *rows,
                                    glong *cursor_col,
                                    glong *cursor_row,
                                    gchar ***lines_out);
void
terminal_screen_share_snapshot_free (gchar **lines,
                                     glong rows);

/* termshare: coloured snapshot, same contract as
 * terminal_screen_get_share_snapshot(), except *lines_out holds
 * SGR-encoded rows (see terminal-share-colour.h) instead of plain
 * text.  The colour layer falls back to plain text internally when
 * neither colour backend produces runs, so the server has a single
 * code path: call this, send what it returns.  SGR rows contain no
 * tab or newline, so the wire protocol is unchanged. */
gboolean
terminal_screen_get_share_snapshot_coloured (TerminalScreen *screen,
                                             glong *cols,
                                             glong *rows,
                                             glong *cursor_col,
                                             glong *cursor_row,
                                             gchar ***lines_out);

/* termshare: the host default background colour recorded for the
 * coloured snapshot (same source as apply_defaults), for the
 * SYNC frame's optional background field: the client fills the
 * panel outside the grid with it.  FALSE when the host has no
 * recorded defaults; the server then omits the field. */
gboolean
terminal_screen_get_share_background (TerminalScreen *screen,
                                      guint8 *bg_r,
                                      guint8 *bg_g,
                                      guint8 *bg_b);

const gchar *
terminal_screen_get_custom_fg_color (TerminalScreen *screen);

const gchar *
terminal_screen_get_custom_bg_color (TerminalScreen *screen);

const gchar *
terminal_screen_get_custom_title_color (TerminalScreen *screen);
void
terminal_screen_set_custom_title_color (TerminalScreen *screen,
                                        const gchar *color);
void
terminal_screen_send_signal (TerminalScreen *screen,
                             int signum);
void
terminal_screen_widget_append_accels (TerminalScreen *screen,
                                      GtkAccelGroup *accel_group);

G_END_DECLS

#endif /* !TERMINAL_SCREEN_H */
