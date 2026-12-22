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

/*
 * Classification of host grid size changes while a remote client is
 * attached.  Pure logic, no GTK, so the colour test harness can unit
 * test it without a window manager.
 *
 * A server-initiated resize is not one size change.  Unmaximizing a
 * maximized host window is an async WM round-trip: the window first
 * lands on its pre-maximize geometry (often much smaller than the
 * remote target), then the re-applied set_size resizes it again,
 * possibly in more than one geometry step.  Treating only the first
 * observed change as remote-caused misclassifies the rest as a local
 * resize by the host user, which both caps the remote ceiling at
 * the intermediate size and skips the detach restore (live report
 * 2026-12-22: host ended much smaller than the remote and was not
 * restored on detach).
 *
 * So while a remote resize is pending, every observed size is an
 * intermediate step of that sequence until the grid reaches the
 * remote target (settled).  The pending state is bounded by a
 * deadline: if the target is never reached (WM clamps the window,
 * screen too small), pending expires and a later size change is a
 * genuine local resize again.  A local drag inside the settle
 * window is indistinguishable from a WM geometry step and is
 * treated as remote-caused; the window is a few seconds at most.
 */

#ifndef TERMINAL_SHARE_RESIZE_H
#define TERMINAL_SHARE_RESIZE_H

#include <glib.h>

G_BEGIN_DECLS

/* How long a server-initiated resize sequence may take to settle at
 * the remote target before size changes count as local again. */
#define TERMINAL_SHARE_REMOTE_RESIZE_SETTLE_US (5 * G_USEC_PER_SEC)

/* Hard cap on one resize sequence, however actively it retries:
 * past this, size changes count as local again, so a WM that
 * will never grant the target cannot make the server fight the
 * host user forever. */
#define TERMINAL_SHARE_REMOTE_RESIZE_HARD_US (30 * G_USEC_PER_SEC)

/* While the server is actively retrying (issuing explicit
 * window geometry resizes), each attempt extends the settle
 * deadline: a slow WM geometry sequence must not expire into
 * "local resize" halfway and stop the fight at the default
 * 80x23 geometry (live report 2026-12-22).  Bounded by the
 * hard deadline. */
static inline gint64
terminal_share_extend_settle_deadline (gint64 now_us,
                                       gint64 deadline_us,
                                       gint64 hard_deadline_us)
{
  gint64 extended = now_us + TERMINAL_SHARE_REMOTE_RESIZE_SETTLE_US;
  if (extended < deadline_us)
    extended = deadline_us;
  if (extended > hard_deadline_us)
    extended = hard_deadline_us;
  return extended;
}

typedef enum
{
  /* Host user resized: remote ceiling moves, no detach restore. */
  TERMINAL_SHARE_SIZE_LOCAL,
  /* Grid reached the remote target: sequence settled. */
  TERMINAL_SHARE_SIZE_REMOTE_SETTLED,
  /* Intermediate geometry step of a pending remote resize. */
  TERMINAL_SHARE_SIZE_REMOTE_INTERMEDIATE
} TerminalShareSizeChange;

static inline TerminalShareSizeChange
terminal_share_classify_size_change (gboolean remote_grid_valid,
                                     glong target_cols,
                                     glong target_rows,
                                     gboolean pending_remote_resize,
                                     gint64 now_us,
                                     gint64 deadline_us,
                                     glong cols,
                                     glong rows)
{
  if (remote_grid_valid && cols == target_cols && rows == target_rows)
    return TERMINAL_SHARE_SIZE_REMOTE_SETTLED;
  if (pending_remote_resize && now_us <= deadline_us)
    return TERMINAL_SHARE_SIZE_REMOTE_INTERMEDIATE;
  return TERMINAL_SHARE_SIZE_LOCAL;
}

/* Restore maximized/fullscreen state is recorded only the first
 * time the server unmaximizes/unfullscreens for the remote.
 * Later sequences the server undoes (menu Fullscreen while
 * attached, unfullscreen landing maximized) must not overwrite
 * the original state detach restores (live report 2026-12-22:
 * fullscreen attach detached to maximized-only). */
static inline gboolean
terminal_share_should_record_restore_state (
    gboolean unmaximized_for_remote)
{
  return !unmaximized_for_remote;
}

/* While attached and settled, a maximize/fullscreen state change
 * that moves the grid off the remote target is undone: the
 * remote target wins while attached, the original restore state
 * is preserved.  A plain local drag (no state change) after
 * settle is still a local resize and wins. */
static inline gboolean
terminal_share_should_defend_remote_target (
    gboolean local_resized,
    gboolean remote_grid_valid,
    gboolean maximized_or_fullscreen,
    glong cur_cols, glong cur_rows,
    glong target_cols, glong target_rows)
{
  return !local_resized && remote_grid_valid
         && maximized_or_fullscreen
         && (cur_cols != target_cols || cur_rows != target_rows);
}

/* Target window pixel size from the current window pixel size
 * plus the cell delta.  Recomputing from preferred chrome size
 * can round a row high after unfullscreen (chrome/csd estimates
 * taken while decorations were absent landed 190x43 for a
 * 190x42 target, live 2026-12-22); the incremental form is
 * exact while chrome is unchanged, and each retry re-derives it
 * from the observed landing size, so it self-corrects. */
static inline gint
terminal_share_target_pixel_size (gint window_px,
                                  glong char_px,
                                  glong cur_cells,
                                  glong target_cells)
{
  gint px = window_px + (gint) (char_px * (target_cells - cur_cells));
  return px < 1 ? 1 : px;
}

/* Host capacity in cells along one dimension: how large a grid
 * the monitor work area can hold at the current char geometry,
 * chrome (menubar/tab bar/decorations/padding) included, never
 * below the current grid.  The attach ceiling is this capacity,
 * not the current window size: a host started from a desktop
 * launcher is a small default 80x23 window, and capping the
 * remote at that stuck the grid at 80x23 for a 209x45 remote
 * (live 2026-12-22), while a maximized host worked.  "Host
 * size" in the size rule is the host maximum capacity; attach
 * may grow a small window up to the remote size bounded by the
 * screen, detach restores the original small size.  A
 * fullscreen grid past the work area keeps its size via the
 * current-grid floor.  Invalid inputs fall back to current. */
static inline glong
terminal_share_capacity_cells (gint work_px,
                               gint chrome_px,
                               glong char_px,
                               glong current_cells)
{
  glong capacity;
  if (char_px <= 0 || work_px <= chrome_px || current_cells < 1)
    return current_cells;
  capacity = (work_px - chrome_px) / char_px;
  return capacity > current_cells ? capacity : current_cells;
}

G_END_DECLS

#endif /* TERMINAL_SHARE_RESIZE_H */
