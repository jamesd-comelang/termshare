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
 * termshare-client: render a shared termshare window inside any
 * ordinary terminal emulator, using only character cells and ANSI
 * sequences. No GTK, no VTE.
 *
 *   termshare-client
 *   termshare-client list
 *   termshare-client attach [window-id]
 *
 * With no arguments, or with "attach" and no window id, the client
 * prints the available sessions numbered 1, 2, 3, ... and waits for
 * the user to pick a number before attaching. In attach mode the client's own terminal is put in raw
 * mode and switched to the alternate screen, so detaching restores
 * the caller's terminal exactly. Ctrl+] detaches. Ctrl+\ (0x1c)
 * enters tab-jump mode: the tab bar shows an index on each tab
 * ([1], [2], ..., [9], [a], ... up to 35 tabs) and the next
 * index key jumps to that tab (GOTO); Esc cancels, and any other
 * key cancels and is forwarded to the host, so an accidental
 * leader press eats no keystroke. Arrow keys (and Home/End) in
 * jump mode instead move a selection among the tabs, starting
 * at the active tab, and Enter jumps to the selected tab.
 * Ctrl+\ again while in jump
 * mode enters menu mode: the host menu bar is fetched and
 * navigated modally by keyboard (arrows, Enter, index keys, Esc
 * to ascend/leave, Ctrl+\ to leave), and Enter activates the
 * item on the host. The Share Terminal toggle is shown disabled
 * and cannot be activated remotely; sharing stays host-controlled.
 * Everything else typed is forwarded verbatim to the host tab, so
 * arrows, Ctrl-C and so on behave as they do locally.
 *
 * Layout (three chrome rows above the grid):
 *   row 0: menu, dim (highlighted title + submenu overlay in
 *     menu mode)
 *   row 1: indicator, green (this client is connected)
 *   row 2: tab bar, like the host's GtkNotebook strip: padded tabs
 *     separated by │, the active tab bold dark-on-light, inactive
 *     tabs light-on-dark, the strip filled to the full grid width.
 *     Display-only, like the menu: no mouse, no remote close.
 *   row 3+: the shared grid
 */

#include "terminal-share-protocol.h"

#include <glib-unix.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>

/* One item of the host menu tree fetched in menu mode. Children
 * of a top-level item are its submenu items; separators have no
 * label and are never selectable. */
typedef struct _ClientMenuItem ClientMenuItem;
struct _ClientMenuItem
{
  gchar *path; /* dot-separated indices, e.g. "2.5.1" */
  gchar *label; /* raw label, mnemonic markers preserved */
  gboolean separator;
  gboolean sensitive;
  gint checked; /* -1 = not a check item, else 0/1 */
  gboolean has_submenu;
  GPtrArray *children; /* ClientMenuItem */
  ClientMenuItem *parent;
};

typedef struct
{
  GMainLoop *loop;
  GSocketConnection *conn;
  TerminalShareFrameReader *reader;
  TerminalShareFrameWriter *writer;

  gboolean list_mode;
  gboolean attached;
  gboolean raw_mode;
  gboolean alt_screen;
  struct termios saved_termios;

  guint target_window_id;
  gboolean target_set;

  /* Last rendered state. */
  gchar **grid;
  glong grid_cols;
  glong grid_rows;
  /* Host default background from the SYNC header's optional
   * trailing field.  Unset (old host, or host with no recorded
   * defaults) means: skip the outside-grid fill, old behaviour. */
  gboolean host_bg_set;
  guint8 host_bg_r;
  guint8 host_bg_g;
  guint8 host_bg_b;
  glong cursor_col;
  glong cursor_row;
  gchar **tabs;
  gint n_tabs;
  gint active_tab;
  /* Parsed from the TABBAR flag and kept for protocol
   * compatibility, but deliberately not rendered: the user
   * said the × is not necessary. */
  gboolean tabs_close_buttons;
  /* Tab-jump mode (leader Ctrl+\, 0x1c). While set, input is not
   * forwarded; the next key is an index, an arrow/Home/End key
   * moving jump_selected (Enter jumps to it), Esc, the leader
   * again, Ctrl+] (detach), or a key to cancel-and-forward.
   * jump_selected is reset to the active tab each time jump
   * mode opens and clamped when a TABBAR frame arrives. */
  gboolean jump_mode;
  gint jump_selected;
  /* Menu mode (Ctrl+\ again while in jump mode): modal keyboard
   * navigation of the host menu bar. menu_awaiting is set when a
   * MENU request is sent and cleared when its reply (MENU or
   * ERROR) arrives, even if the user already left menu mode, so a
   * late ERROR from an old server is tolerated instead of fatal. */
  gboolean menu_mode;
  gboolean menu_awaiting;
  GPtrArray *menu_roots; /* ClientMenuItem, top-level menus */
  gint menu_top; /* selected top-level menu index */
  GArray *menu_stack; /* gint selection index per depth;
                         depth 0 = selected top menu's items */
  gint menu_scroll; /* first shown row of the current list */
  /* Bytes of an escape sequence split across two reads, held while
   * waiting for the rest of the sequence in jump/menu mode. */
  gchar pending[128];
  gsize pending_len;
  glong client_cols;
  glong client_rows;
  /* Size override (--size COLSxROWS / TERMSHARE_SIZE): some
   * consoles report a lying pty size (web SSH console: 80x23
   * default in a much larger visual area, live 2026-12-22).
   * When set, it replaces the ioctl size for RESIZE and for
   * rendering dimensions.  Rendering beyond the real pty
   * cells may wrap/clip in that console; user's choice. */
  glong override_cols;
  glong override_rows;
  /* Size sources, in precedence order before attach: override
   * (above), then the terminal's own answer to a CSI 18t query
   * (visual truth when the pty size lies), then the ioctl pty
   * size.  Whatever wins is frozen as the session size and
   * printed before attach; that printed size is what RESIZE
   * sends, sticky against later ioctl flips (webssh pty flips
   * 209x45 -> 80x23 during attach, live 2026-12-22, whether
   * 209x45 came from the terminal's answer or from ioctl
   * alone, and the flip must not shrink the host).  SIGWINCH
   * re-queries the terminal and only a fresh answer updates
   * the session size; no answer keeps it.  ioctl_cols/rows
   * is the pty size seen at query time, for the pre-attach
   * print; session_source names where the frozen size came
   * from ("override" / "terminal" / "pty"). */
  glong queried_cols;
  glong queried_rows;
  glong ioctl_cols;
  glong ioctl_rows;
  glong session_cols;
  glong session_rows;
  const gchar *session_source;
  /* A SIGWINCH re-query (CSI 18t) is outstanding: strip the
   * CSI 8;rows;cols t answer from stdin instead of forwarding
   * it as INPUT.  query_timeout_id bounds the wait; on expiry
   * the last queried size is kept. */
  gboolean query_awaiting;
  guint query_timeout_id;
  /* Non-response bytes typed during the size query, replayed
   * as input right after attach so no keystroke is eaten. */
  gchar query_pending[256];
  gsize query_pending_len;
  gchar *exit_message;
  int exit_code;
} Client;

static void client_quit (Client *c, const gchar *message, int code);
static void client_restore_terminal (Client *c);
static void client_render_full (Client *c);
static void client_send_resize (Client *c);
static void client_forward_bytes (Client *c, const gchar *data,
                                  gsize len);



/* ------------------------------------------------------------------ */
/* Terminal size / raw mode                                            */
/* ------------------------------------------------------------------ */

static gboolean
client_parse_size (const gchar *text, glong *cols, glong *rows)
{
  gchar *end = NULL;
  long c, r;
  if (text == NULL)
    return FALSE;
  c = strtol (text, &end, 10);
  if (end == text || (*end != 'x' && *end != 'X'))
    return FALSE;
  r = strtol (end + 1, &end, 10);
  if (*end != '\0' || c < 1 || r <= TERMSHARE_CHROME_ROWS)
    return FALSE;
  *cols = c;
  *rows = r;
  return TRUE;
}

static gboolean
client_ioctl_size (glong *cols, glong *rows)
{
  struct winsize ws;
  int fd = isatty (STDIN_FILENO) ? STDIN_FILENO : STDOUT_FILENO;
  if (ioctl (fd, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0 || ws.ws_row == 0)
    return FALSE;
  *cols = ws.ws_col;
  *rows = ws.ws_row;
  return TRUE;
}

static gboolean
client_get_size (Client *c)
{
  glong cols, rows;
  if (c->override_cols > 0 && c->override_rows > 0)
    {
      c->client_cols = c->override_cols;
      c->client_rows = c->override_rows;
      return TRUE;
    }
  if (c->session_cols > 0 && c->session_rows > 0)
    {
      /* Frozen before attach and printed to the user: this is
       * the session size.  An ioctl change (webssh flips the
       * pty to 80x23 during attach) must not override it,
       * whatever source it came from; SIGWINCH re-queries the
       * terminal and only a fresh answer updates this. */
      c->client_cols = c->session_cols;
      c->client_rows = c->session_rows;
      return TRUE;
    }
  if (c->queried_cols > 0 && c->queried_rows > 0)
    {
      c->client_cols = c->queried_cols;
      c->client_rows = c->queried_rows;
      return TRUE;
    }
  if (!client_ioctl_size (&cols, &rows))
    return FALSE;
  c->client_cols = cols;
  c->client_rows = rows;
  return TRUE;
}

/* Ask the terminal itself how big it is: CSI 18t (report text
 * area size in characters), answered as CSI 8;rows;cols t by
 * xterm and xterm.js-based consoles.  Some consoles report a
 * lying pty size (web SSH: 80x23 in a much larger visual area,
 * 2026-12-22); the terminal's own answer is the visual truth.
 * Runs before attach, before raw mode/alt screen: termios is
 * borrowed and restored, the wait is ~150 ms, and any
 * non-response bytes typed meanwhile are buffered in
 * query_pending and replayed as input after attach.  No
 * answer, garbage, or a non-tty: fall back to ioctl silently. */
static void
client_query_terminal_size (Client *c)
{
  struct termios saved, raw;
  gchar buf[256];
  gsize len = 0;
  gint64 deadline;
  gsize i;

  if (!isatty (STDIN_FILENO) || !isatty (STDOUT_FILENO))
    return;
  if (!client_ioctl_size (&c->ioctl_cols, &c->ioctl_rows))
    c->ioctl_cols = c->ioctl_rows = 0;
  if (tcgetattr (STDIN_FILENO, &saved) != 0)
    return;
  raw = saved;
  cfmakeraw (&raw);
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr (STDIN_FILENO, TCSANOW, &raw) != 0)
    return;
  if (write (STDOUT_FILENO, "\e[18t", 5) != 5)
    {
      tcsetattr (STDIN_FILENO, TCSANOW, &saved);
      return;
    }

  deadline = g_get_monotonic_time () + 150 * 1000;
  while (len < sizeof (buf) - 1)
    {
      fd_set rfds;
      struct timeval tv;
      gint64 remain = deadline - g_get_monotonic_time ();
      int sel;
      ssize_t n;

      if (remain <= 0)
        break;
      FD_ZERO (&rfds);
      FD_SET (STDIN_FILENO, &rfds);
      tv.tv_sec = remain / 1000000;
      tv.tv_usec = remain % 1000000;
      sel = select (STDIN_FILENO + 1, &rfds, NULL, NULL, &tv);
      if (sel <= 0)
        break;
      n = read (STDIN_FILENO, buf + len, sizeof (buf) - 1 - len);
      if (n <= 0)
        break;
      len += (gsize) n;
      buf[len] = '\0';
      if (strstr (buf, "\e[8;") != NULL && strchr (buf, 't') != NULL)
        break; /* full response in hand, stop waiting */
    }
  tcsetattr (STDIN_FILENO, TCSANOW, &saved);
  buf[len] = '\0';

  /* Extract CSI 8;rows;cols t wherever it sits; every other
   * byte is user input typed during the query. */
  for (i = 0; i < len; )
    {
      glong rows = 0, cols = 0;
      int consumed = 0;
      if (buf[i] == '\e'
          && sscanf (buf + i, "\e[8;%ld;%ldt%n",
                     &rows, &cols, &consumed) == 2
          && consumed > 0 && cols >= 1
          && rows > TERMSHARE_CHROME_ROWS)
        {
          c->queried_cols = cols;
          c->queried_rows = rows;
          i += (gsize) consumed;
          continue;
        }
      if (buf[i] == '\e' && i + 1 < len && buf[i + 1] == '['
          && i + 2 < len && buf[i + 2] == '8'
          && strchr (buf + i, 't') == NULL)
        break; /* truncated response at timeout: drop it */
      if (c->query_pending_len < sizeof (c->query_pending))
        c->query_pending[c->query_pending_len++] = buf[i];
      i++;
    }
}

/* Freeze the size determined before attach as the session
 * size.  From here on RESIZE sends exactly this size (until a
 * SIGWINCH re-query gets a fresh terminal answer), however
 * the pty size flips afterwards. */
static gboolean
client_freeze_session_size (Client *c)
{
  if (!client_get_size (c))
    return FALSE;
  c->session_cols = c->client_cols;
  c->session_rows = c->client_rows;
  c->session_source =
      (c->override_cols > 0 && c->override_rows > 0) ? "override"
      : (c->queried_cols > 0 && c->queried_rows > 0) ? "terminal"
      : "pty";
  return TRUE;
}

/* Tell the user, before attach, what size will be sent as
 * RESIZE and where it came from.  The source is always named,
 * even when sources agree, so a repro log is diagnosable. */
static void
client_print_local_size (Client *c)
{
  client_get_size (c);
  g_print ("Local console: %ldx%ld (%s)",
           c->client_cols, c->client_rows,
           c->session_source != NULL ? c->session_source : "pty");
  if (c->ioctl_cols > 0)
    g_print (", pty reports %ldx%ld",
             c->ioctl_cols, c->ioctl_rows);
  if (c->queried_cols > 0 && c->queried_rows > 0)
    g_print (", terminal reports %ldx%ld",
             c->queried_cols, c->queried_rows);
  else
    g_print (", terminal did not answer");
  /* No "-- using WxH" here: the grid is capped by the host
   * size, which the picker/direct-attach math below shows. */
  g_print ("\n");
  fflush (stdout);
}

static void
client_enter_raw (Client *c)
{
  struct termios raw;
  if (!isatty (STDIN_FILENO))
    return;
  if (tcgetattr (STDIN_FILENO, &c->saved_termios) != 0)
    return;
  raw = c->saved_termios;
  cfmakeraw (&raw);
  tcsetattr (STDIN_FILENO, TCSANOW, &raw);
  c->raw_mode = TRUE;
  /* Alternate screen + clear; exiting it restores the caller's
   * terminal content.  Autowrap (DECAWM) is disabled for the
   * whole attach: rows render up to the full client width
   * (full-width TUI status/input rows; server-padded rows and
   * background fill to the panel edge), including the
   * bottom-right cell, and all positioning is absolute, so
   * wrapping is never wanted.  With autowrap on, writing that
   * last cell leaves a pending wrap; VTE/xterm cancel it on
   * the next cursor move, but Windows Terminal scrolls
   * instead -- each render of a full-width bottom row shifted
   * the content up one line under the absolutely-positioned
   * cursor (cursor one line below the prompt, last line
   * visibly scrolling; 2026-12-22, on a pre-bg-fill build:
   * the trigger was full-width row content). */
  write (STDOUT_FILENO, "\e[?1049h\e[?7l\e[2J",
         sizeof ("\e[?1049h\e[?7l\e[2J") - 1);
  c->alt_screen = TRUE;
}

static void
client_restore_terminal (Client *c)
{
  if (c->alt_screen)
    {
      /* Re-enable autowrap before leaving the alternate screen,
       * so the caller's shell gets its terminal back as found. */
      write (STDOUT_FILENO, "\e[?7h\e[?1049l\e[?25h",
             sizeof ("\e[?7h\e[?1049l\e[?25h") - 1);
      c->alt_screen = FALSE;
    }
  if (c->raw_mode)
    {
      tcsetattr (STDIN_FILENO, TCSANOW, &c->saved_termios);
      c->raw_mode = FALSE;
    }
}

static void
client_quit (Client *c, const gchar *message, int code)
{
  client_restore_terminal (c);
  if (message != NULL)
    {
      c->exit_message = g_strdup (message);
      c->exit_code = code;
    }
  if (c->loop != NULL && g_main_loop_is_running (c->loop))
    g_main_loop_quit (c->loop);
}



/* ------------------------------------------------------------------ */
/* Rendering                                                           */
/* ------------------------------------------------------------------ */

static void
client_write (const gchar *data, gsize len)
{
  gsize off = 0;
  while (off < len)
    {
      ssize_t n = write (STDOUT_FILENO, data + off, len - off);
      if (n <= 0)
        return;
      off += (gsize) n;
    }
}

/* Append n spaces painted with the host background, so panel
 * area outside the host grid (right of grid_cols, below the
 * grid, menu row) shows the host background instead of the
 * remote terminal's own.  No-op when the host sent no
 * background (old host) or n <= 0 (client exactly fits, or is
 * smaller than, the grid). */
static void
client_append_bg_fill (GString *out, Client *c, glong n)
{
  glong i;
  if (!c->host_bg_set || n <= 0)
    return;
  g_string_append_printf (out, "\e[48;2;%u;%u;%um",
                          c->host_bg_r, c->host_bg_g, c->host_bg_b);
  for (i = 0; i < n; i++)
    g_string_append_c (out, ' ');
  g_string_append (out, "\e[0m");
}

/* Render one grid row; returns visible cells rendered, so the
 * caller can fill from there to the client width. */
static glong
client_render_row_text (GString *out, glong row, const gchar *text,
                        glong width)
{
  /* Move to the row, erase it, print text truncated to width
   * visible cells.  Grid rows may now contain SGR sequences
   * (\e[...m) from the colour layer: those bytes are copied
   * verbatim, never counted as cells, and never cut in the middle
   * -- cutting inside an escape sequence, or counting its bytes
   * as text, would corrupt the row and shift every following cell.
   * Wide characters count as 2 cells; a wide character that would
   * straddle the width limit is skipped, not split.  A reset is
   * always appended, even if the row was truncated, so SGR state
   * from this row can never leak into the next row. */
  const gchar *p;
  glong cells = 0;

  g_string_append_printf (out, "\e[%ld;1H\e[K", row + 1);
  if (text == NULL)
    text = "";
  p = text;
  while (*p != '\0' && cells < width)
    {
      if (p[0] == '\e' && p[1] == '[')
        {
          /* CSI sequence: copy through its final byte (in the
           * range @ to ~), regardless of the width limit, so a
           * trailing reset is never lost.  SGR is the only CSI the
           * server emits, but copying any CSI this way is safe. */
          const gchar *q = p + 2;
          while (*q != '\0' && !(*q >= 0x40 && *q <= 0x7e))
            q++;
          if (*q != '\0')
            q++;
          g_string_append_len (out, p, q - p);
          p = q;
        }
      else
        {
          gunichar ch = g_utf8_get_char (p);
          const gchar *next = g_utf8_next_char (p);
          glong w = g_unichar_iswide (ch) ? 2 : 1;
          if (cells + w > width)
            break;
          g_string_append_len (out, p, next - p);
          cells += w;
          p = next;
        }
    }
  g_string_append (out, "\e[0m");
  return cells;
}

static void
client_render_menu (GString *out, Client *c)
{
  gchar *menu;
  glong cells;
  if (c->grid_cols > 0
      && (glong) g_utf8_strlen (TERMSHARE_MENU_TEXT, -1) > c->grid_cols)
    menu = g_utf8_substring (TERMSHARE_MENU_TEXT, 0, c->grid_cols);
  else
    menu = g_strdup (TERMSHARE_MENU_TEXT);
  cells = (glong) g_utf8_strlen (menu, -1);
  g_string_append (out, "\e[1;1H\e[K");
  if (c->host_bg_set)
    g_string_append_printf (out, "\e[2;48;2;%u;%u;%um",
                            c->host_bg_r, c->host_bg_g, c->host_bg_b);
  else
    g_string_append (out, "\e[2m");
  g_string_append_printf (out, "%s\e[0m", menu);
  g_free (menu);
  /* Menu row background covers the whole panel width. */
  client_append_bg_fill (out, c, c->client_cols - cells);
}

static void
client_render_indicator (GString *out, Client *c)
{
  glong i, width = c->grid_cols;
  g_string_append (out, "\e[2;1H\e[K");
  if (c->host_bg_set)
    g_string_append_printf (out, "\e[32;48;2;%u;%u;%um",
                            c->host_bg_r, c->host_bg_g, c->host_bg_b);
  else
    g_string_append (out, "\e[32m");
  for (i = 0; i < width; i++)
    g_string_append (out, "─");
  g_string_append (out, "\e[0m");
  client_append_bg_fill (out, c, c->client_cols - width);
}

/* ------------------------------------------------------------------ */
/* Tab bar: host-like GtkNotebook strip in character cells             */
/* ------------------------------------------------------------------ */

/* Visible-cell width of a string: SGR sequences count as 0, wide
 * (CJK etc.) characters count as 2, everything else as 1. The tab
 * bar bypasses client_render_row_text, so it must do its own
 * width accounting or a long bar wraps and corrupts the grid. */
static gboolean
client_char_is_wide (gunichar ch)
{
  return (ch >= 0x1100 && ch <= 0x115F)
      || (ch >= 0x2E80 && ch <= 0x303E)
      || (ch >= 0x3041 && ch <= 0xA4CF)
      || (ch >= 0xAC00 && ch <= 0xD7A3)
      || (ch >= 0xF900 && ch <= 0xFAFF)
      || (ch >= 0xFE10 && ch <= 0xFE19)
      || (ch >= 0xFE30 && ch <= 0xFE6F)
      || (ch >= 0xFF00 && ch <= 0xFF60)
      || (ch >= 0xFFE0 && ch <= 0xFFE6)
      || (ch >= 0x20000 && ch <= 0x2FFFD)
      || (ch >= 0x30000 && ch <= 0x3FFFD);
}

static glong
client_visible_width (const gchar *s)
{
  glong width = 0;
  const gchar *p;
  if (s == NULL)
    return 0;
  for (p = s; *p != '\0';)
    {
      gunichar ch;
      if (p[0] == '\e' && p[1] == '[')
        {
          const gchar *q = p + 2;
          while (*q != '\0' && !(*q >= '@' && *q <= '~'))
            q++;
          if (*q != '\0')
            q++;
          p = q;
          continue;
        }
      ch = g_utf8_get_char (p);
      if (ch == (gunichar) -1)
        {
          width += 1;
          p++;
          continue;
        }
      width += client_char_is_wide (ch) ? 2 : 1;
      p = g_utf8_next_char (p);
    }
  return width;
}

/* Truncate a title to at most max_cells visible cells, appending
 * "…" when truncated. A wide character that would straddle the
 * limit is skipped, never split. */
static gchar *
client_ellipsize_title (const gchar *title, glong max_cells)
{
  GString *s;
  glong cells = 0;
  const gchar *p;
  if (max_cells <= 0)
    return g_strdup ("");
  if (client_visible_width (title) <= max_cells)
    return g_strdup (title);
  if (max_cells == 1)
    return g_strdup ("…");
  s = g_string_new ("");
  for (p = title; *p != '\0' && cells < max_cells - 1;)
    {
      gunichar ch = g_utf8_get_char (p);
      glong cw;
      const gchar *next;
      if (ch == (gunichar) -1)
        {
          cw = 1;
          next = p + 1;
        }
      else
        {
          cw = client_char_is_wide (ch) ? 2 : 1;
          next = g_utf8_next_char (p);
        }
      if (cells + cw > max_cells - 1)
        break;
      g_string_append_len (s, p, next - p);
      cells += cw;
      p = next;
    }
  g_string_append (s, "…");
  return g_string_free (s, FALSE);
}

/* Width of one rendered tab cell: " " + title + " ".  The
 * close_buttons parameter is retained for compatibility but
 * rendering always passes FALSE: the × is not rendered. */
static glong
client_tab_cell_width (glong title_cells, gboolean close_buttons)
{
  return 1 + title_cells + (close_buttons ? 2 : 0) + 1;
}

/* Tab-jump indices: 1-based, '1'-'9' for tabs 1-9, 'a'-'z' for
 * tabs 10-35. Tabs beyond 35 show no index and cannot be jumped
 * to in this version (no two-key indices). */
static gchar
client_jump_index_char (gint i)
{
  if (i < 0 || i >= 35)
    return '\0';
  if (i < 9)
    return (gchar) ('1' + i);
  return (gchar) ('a' + (i - 9));
}

static gint
client_jump_index_for_char (gchar ch)
{
  if (ch >= '1' && ch <= '9')
    return ch - '1';
  if (ch >= 'a' && ch <= 'z')
    return 9 + (ch - 'a');
  if (ch >= 'A' && ch <= 'Z')
    return 9 + (ch - 'A');
  return -1;
}

static void
client_render_tabbar (GString *out, Client *c)
{
  /* Fixed 256-colour pair, fg and bg both set explicitly so the
   * strip is readable on dark and light remote terminals alike
   * (the protocol does not carry the host theme, so this is a
   * stylised tab strip, not the host's exact colours). Active:
   * bold dark-on-light, like a raised tab; inactive and filler:
   * light-on-dark, like the host's dimmer tab strip. */
  const gchar *strip_style = "\e[38;5;250;48;5;240m";
  const gchar *active_style = "\e[1;38;5;240;48;5;250m";
  /* Jump-mode arrow selection: bold dark-on-amber, distinct from
   * both the active tab and the strip, so the selection is
   * visible even when it sits on the active tab. */
  const gchar *selected_style = "\e[1;38;5;16;48;5;214m";
  gint selected = c->jump_mode ? c->jump_selected : -1;
  glong width = c->grid_cols;
  gchar **shown = NULL;
  gchar **full = NULL; /* full (untruncated) title, index prefix included */
  glong *shown_width = NULL;
  gboolean *visible = NULL;
  glong total, rendered;
  gint i, n_visible;

  g_string_append (out, "\e[3;1H\e[K");
  if (c->n_tabs <= 0)
    {
      g_string_append (out, "\e[0m");
      client_append_bg_fill (out, c, c->client_cols);
      return;
    }

  if (selected < 0 || selected >= c->n_tabs)
    selected = -1;

  shown = g_new0 (gchar *, c->n_tabs);
  full = g_new0 (gchar *, c->n_tabs);
  shown_width = g_new0 (glong, c->n_tabs);
  visible = g_new0 (gboolean, c->n_tabs);
  for (i = 0; i < c->n_tabs; i++)
    {
      const gchar *title = c->tabs[i] != NULL ? c->tabs[i] : "";
      gchar idx = c->jump_mode ? client_jump_index_char (i) : '\0';
      if (idx != '\0')
        full[i] = g_strdup_printf ("[%c] %s", idx, title);
      else
        full[i] = g_strdup (title);
      shown[i] = g_strdup (full[i]);
      shown_width[i] = client_visible_width (shown[i]);
      visible[i] = TRUE;
    }

  if (width <= 0)
    {
      /* No grid size yet: render untruncated, no filler. */
      for (i = 0; i < c->n_tabs; i++)
        {
          if (i > 0)
            g_string_append (out, strip_style);
          if (i > 0)
            g_string_append (out, "│");
          g_string_append (out, (i == selected ? selected_style
                             : i == c->active_tab ? active_style
                                                  : strip_style));
          g_string_append_printf (out, " %s ", shown[i]);
        }
      g_string_append (out, "\e[0m");
      goto done;
    }

  /* Overflow: shrink inactive tabs first, widest first, down to
   * a minimum cell (" … "), keeping
   * the active tab fully visible. Only if every inactive tab is
   * at its minimum and the bar still does not fit do we ellipsize
   * the active tab, and only after that drop inactive tabs
   * farthest from the active one. The bar never wraps. In jump
   * mode the arrow-selected tab gets the same protection as the
   * active tab (never shrunk first, never dropped), so arrowing
   * to a far tab is never blind. */
  for (;;)
    {
      total = 0;
      n_visible = 0;
      for (i = 0; i < c->n_tabs; i++)
        {
          if (!visible[i])
            continue;
          total += client_tab_cell_width (shown_width[i],
                                          FALSE);
          n_visible++;
        }
      if (n_visible > 1)
        total += n_visible - 1; /* │ separators */
      if (total <= width)
        break;
      {
        gint widest = -1;
        glong widest_width = 0;
        glong min_width = client_tab_cell_width (1, FALSE);
        for (i = 0; i < c->n_tabs; i++)
          {
            glong w;
            if (!visible[i] || i == c->active_tab || i == selected)
              continue;
            w = client_tab_cell_width (shown_width[i],
                                       FALSE);
            if (w > min_width && w > widest_width)
              {
                widest = i;
                widest_width = w;
              }
          }
        if (widest < 0)
          break;
        {
          glong new_max = shown_width[widest] - 1;
          gchar *next;
          if (new_max < 1)
            new_max = 1;
          next = client_ellipsize_title (shown[widest], new_max);
          g_free (shown[widest]);
          shown[widest] = next;
          shown_width[widest] = client_visible_width (next);
        }
      }
    }

  if (total > width)
    {
      /* Active tab alone still too wide: ellipsize it to fit. */
      if (c->active_tab >= 0 && c->active_tab < c->n_tabs
          && visible[c->active_tab])
        {
          glong budget = width
              - client_tab_cell_width (0, FALSE);
          /* title cells available: width minus padding/close */
          gchar *next;
          if (budget < 1)
            budget = 1;
          next = client_ellipsize_title (full[c->active_tab], budget);
          g_free (shown[c->active_tab]);
          shown[c->active_tab] = next;
          shown_width[c->active_tab] =
              client_visible_width (next);
        }
      /* Still too wide (many tabs at minimum): drop inactive
       * tabs farthest from the active one, one at a time. */
      while (total > width)
        {
          gint farthest = -1;
          gint farthest_dist = -1;
          for (i = 0; i < c->n_tabs; i++)
            {
              gint dist;
              if (!visible[i] || i == c->active_tab || i == selected)
                continue;
              dist = i > c->active_tab ? i - c->active_tab
                                       : c->active_tab - i;
              if (selected >= 0)
                {
                  gint sdist = i > selected ? i - selected
                                            : selected - i;
                  if (sdist < dist)
                    dist = sdist;
                }
              /* On a tie, drop the rightmost tab first, so the
               * strip keeps its leftmost tabs and overflows to
               * the right, like a notebook strip. */
              if (dist >= farthest_dist)
                {
                  farthest = i;
                  farthest_dist = dist;
                }
            }
          if (farthest < 0)
            break;
          visible[farthest] = FALSE;
          total = 0;
          n_visible = 0;
          for (i = 0; i < c->n_tabs; i++)
            {
              if (!visible[i])
                continue;
              total += client_tab_cell_width (shown_width[i],
                                              FALSE);
              n_visible++;
            }
          if (n_visible > 1)
            total += n_visible - 1;
        }
      /* Only protected tabs left and still too wide (active and
       * jump-selected, both with long titles, in a narrow
       * terminal): shrink the wider protected tab a cell at a
       * time until the pair fits. */
      while (total > width)
        {
          gint widest = -1;
          for (i = 0; i < c->n_tabs; i++)
            {
              if (!visible[i]
                  || (i != c->active_tab && i != selected)
                  || shown_width[i] <= 1)
                continue;
              if (widest < 0 || shown_width[i] > shown_width[widest])
                widest = i;
            }
          if (widest < 0)
            break;
          {
            gchar *next = client_ellipsize_title (
                shown[widest], shown_width[widest] - 1);
            total -= shown_width[widest]
                - client_visible_width (next);
            g_free (shown[widest]);
            shown[widest] = next;
            shown_width[widest] = client_visible_width (next);
          }
        }
    }

  /* If dropping a tab freed space, give it back to the remaining
   * tabs (up to their full titles), so a dropped tab does not
   * leave the survivors stuck at "…". Protected tabs first
   * (jump-selected, then active: either may have been
   * emergency-ellipsized above), then inactive tabs left to
   * right. */
  if (total < width)
    {
      glong slack = width - total;
      gint pass;
      for (pass = 0; pass < 3 && slack > 0; pass++)
        for (i = 0; i < c->n_tabs && slack > 0; i++)
        {
          glong orig_width, new_max;
          gchar *next;
          if (!visible[i])
            continue;
          if (pass == 0 && i != selected)
            continue;
          if (pass == 1 && i != c->active_tab)
            continue;
          if (pass == 2 && (i == selected || i == c->active_tab))
            continue;
          orig_width = client_visible_width (full[i]);
          if (shown_width[i] >= orig_width)
            continue;
          new_max = shown_width[i] + slack;
          if (new_max > orig_width)
            new_max = orig_width;
          next = client_ellipsize_title (full[i], new_max);
          slack -= client_visible_width (next) - shown_width[i];
          g_free (shown[i]);
          shown[i] = next;
          shown_width[i] = client_visible_width (next);
        }
    }

  /* Expand to fill the width, like the host: every host tab has
   * tab-expand/tab-fill TRUE, so GTK distributes the strip's
   * spare width equally among the tabs instead of leaving a
   * filler strip at the end.  Distribute the remaining slack
   * as extra padding inside each visible tab cell, split as
   * evenly as possible between its left and right padding;
   * the first tabs get the odd remainder cell.  After this,
   * the tabs collectively occupy exactly the grid width. */
  {
    glong *left_pad, *right_pad;
    glong slack, base, rem;
    left_pad = g_new0 (glong, c->n_tabs);
    right_pad = g_new0 (glong, c->n_tabs);
    for (i = 0; i < c->n_tabs; i++)
      { left_pad[i] = 1; right_pad[i] = 1; }
    /* Recompute total after the give-back above. */
    total = 0; n_visible = 0;
    for (i = 0; i < c->n_tabs; i++)
      {
        if (!visible[i]) continue;
        total += client_tab_cell_width (shown_width[i], FALSE);
        n_visible++;
      }
    if (n_visible > 1) total += n_visible - 1;
    slack = (total < width) ? (width - total) : 0;
    base = n_visible > 0 ? slack / n_visible : 0;
    rem = n_visible > 0 ? slack % n_visible : 0;
    for (i = 0; i < c->n_tabs; i++)
      {
        glong extra;
        if (!visible[i]) continue;
        extra = base + (rem > 0 ? 1 : 0);
        if (rem > 0) rem--;
        left_pad[i] += extra / 2;
        right_pad[i] += extra - extra / 2;
      }
    /* Render visible tabs, expanded to the full width.  The
     * filler below is only a safety net (rounding must not
     * leave a gap); normally rendered == width already. */
    rendered = 0;
    n_visible = 0;
    for (i = 0; i < c->n_tabs; i++)
      {
        glong j;
        if (!visible[i]) continue;
        if (n_visible > 0)
          {
            g_string_append (out, strip_style);
            g_string_append (out, "│");
            rendered += 1;
          }
        g_string_append (out, (i == selected ? selected_style
                             : i == c->active_tab ? active_style
                                                  : strip_style));
        for (j = 0; j < left_pad[i]; j++) g_string_append_c (out, ' ');
        g_string_append (out, shown[i]);
        for (j = 0; j < right_pad[i]; j++) g_string_append_c (out, ' ');
        rendered += left_pad[i] + shown_width[i] + right_pad[i];
        n_visible++;
      }
    g_free (left_pad);
    g_free (right_pad);
  }
  /* Safety net only: after expansion rendered should already
   * equal width; fill any rounding gap with strip background. */
  if (rendered < width)
    {
      glong j;
      g_string_append (out, strip_style);
      for (j = rendered; j < width; j++)
        g_string_append_c (out, ' ');
    }
  g_string_append (out, "\e[0m");
  /* Right of the grid: host background, not remote. */
  client_append_bg_fill (out, c, c->client_cols - width);

done:
  for (i = 0; i < c->n_tabs; i++)
    {
      g_free (shown[i]);
      g_free (full[i]);
    }
  g_free (shown);
  g_free (full);
  g_free (shown_width);
  g_free (visible);
}

/* First host grid row shown on screen. Normally 0: the size rule
 * shrinks the host grid to fit a smaller remote. But the host user
 * can enlarge the grid beyond the remote terminal while attached
 * (their resize wins), and the first SYNC can also arrive before
 * the resize round-trip. In that case the bottom lines are the
 * ones that matter -- prompt and latest output -- so the top
 * lines scroll off instead of the bottom being cut. */
static glong
client_first_visible_row (Client *c)
{
  glong visible = c->client_rows - TERMSHARE_CHROME_ROWS;
  if (visible < 0)
    visible = 0;
  if (c->grid_rows > visible)
    return c->grid_rows - visible;
  return 0;
}

static void
client_move_cursor (GString *out, Client *c)
{
  glong first = client_first_visible_row (c);
  glong screen_row = TERMSHARE_CHROME_ROWS + (c->cursor_row - first);
  if (c->grid_cols > 0 && c->grid_rows > 0
      && c->cursor_col < c->grid_cols
      && c->cursor_row >= first
      && c->cursor_row < c->grid_rows
      && screen_row < c->client_rows)
    {
      g_string_append_printf (out, "\e[%ld;%ldH\e[?25h",
                              screen_row + 1,
                              c->cursor_col + 1);
    }
  else
    {
      g_string_append (out, "\e[?25l");
    }
}

static void
client_render_full (Client *c)
{
  GString *out = g_string_new ("");
  glong i, first = client_first_visible_row (c);

  if (!c->attached)
    {
      g_string_free (out, TRUE);
      return;
    }
  client_render_menu (out, c);
  client_render_indicator (out, c);
  client_render_tabbar (out, c);
  for (i = first; i < c->grid_rows; i++)
    {
      glong row = TERMSHARE_CHROME_ROWS + (i - first);
      glong cells;
      if (row >= c->client_rows)
        break;
      cells = client_render_row_text (out, row,
                                      (c->grid != NULL) ? c->grid[i] : "",
                                      c->grid_cols);
      /* Right of the grid (remote wider than host maximum):
       * host background.  Within grid_cols the server's padded
       * rows already paint each cell, including any row-specific
       * background. */
      client_append_bg_fill (out, c, c->client_cols - cells);
    }
  /* Below the grid (remote taller than host maximum): whole
   * rows of host background, so no remote-background band is
   * left at the bottom of the panel. */
  {
    glong rendered = c->grid_rows - first;
    glong row;
    if (rendered < 0)
      rendered = 0;
    for (row = TERMSHARE_CHROME_ROWS + rendered;
         row < c->client_rows; row++)
      {
        g_string_append_printf (out, "\e[%ld;1H\e[K", row + 1);
        client_append_bg_fill (out, c, c->client_cols);
      }
  }
  client_move_cursor (out, c);
  client_write (out->str, out->len);
  g_string_free (out, TRUE);
}

static void
client_set_grid (Client *c, glong cols, glong rows, gchar **lines)
{
  glong i;
  if (c->grid != NULL)
    {
      for (i = 0; i < c->grid_rows; i++)
        g_free (c->grid[i]);
      g_free (c->grid);
    }
  c->grid_cols = cols;
  c->grid_rows = rows;
  c->grid = g_new0 (gchar *, rows > 0 ? rows : 1);
  for (i = 0; i < rows; i++)
    c->grid[i] = g_strdup (lines[i]);
}

static void
client_set_tabs (Client *c, gint active, gchar **titles, gint n,
                 gboolean close_buttons)
{
  gint i;
  if (c->tabs != NULL)
    g_strfreev (c->tabs);
  c->tabs = g_new0 (gchar *, n + 1);
  for (i = 0; i < n; i++)
    c->tabs[i] = g_strdup (titles[i]);
  c->n_tabs = n;
  c->active_tab = active;
  c->tabs_close_buttons = close_buttons;
  /* A TABBAR arriving during jump mode (tab opened/closed on the
   * host) must not leave the arrow selection out of range. */
  if (c->jump_selected < 0)
    c->jump_selected = 0;
  if (n > 0 && c->jump_selected >= n)
    c->jump_selected = n - 1;
}



/* ------------------------------------------------------------------ */
/* Menu mode: modal keyboard navigation of the host menu bar          */
/* ------------------------------------------------------------------ */

/* Entered with Ctrl+\ while already in tab-jump mode, left with
 * Esc (ascend first in a submenu), Ctrl+\, activation, or a SYNC
 * frame. Navigation is entirely client-side against the fetched
 * menu tree; the only round trips are the initial MENU request
 * and the final MENU-ACTIVATE. Unlike jump mode, menu mode is
 * modal: unrecognised keys are ignored, never forwarded. */

static void
client_menu_item_free (ClientMenuItem *item)
{
  guint i;
  if (item == NULL)
    return;
  if (item->children != NULL)
    {
      for (i = 0; i < item->children->len; i++)
        client_menu_item_free (g_ptr_array_index (item->children, i));
      g_ptr_array_free (item->children, TRUE);
    }
  g_free (item->path);
  g_free (item->label);
  g_free (item);
}

static void
client_menu_clear (Client *c)
{
  guint i;
  if (c->menu_roots != NULL)
    {
      for (i = 0; i < c->menu_roots->len; i++)
        client_menu_item_free (g_ptr_array_index (c->menu_roots, i));
      g_ptr_array_free (c->menu_roots, TRUE);
      c->menu_roots = NULL;
    }
  if (c->menu_stack != NULL)
    {
      g_array_free (c->menu_stack, TRUE);
      c->menu_stack = NULL;
    }
  c->menu_top = 0;
  c->menu_scroll = 0;
}

static gboolean
client_menu_item_selectable (ClientMenuItem *item)
{
  return !item->separator && item->sensitive;
}

static gint
client_menu_first_selectable (GPtrArray *list)
{
  guint i;
  if (list == NULL)
    return -1;
  for (i = 0; i < list->len; i++)
    if (client_menu_item_selectable (g_ptr_array_index (list, i)))
      return (gint) i;
  return -1;
}

/* The list currently shown: children of the selected top menu,
 * descended by the selection stack. NULL when no structure is
 * loaded (still awaiting the MENU reply). */
static GPtrArray *
client_menu_current_list (Client *c)
{
  ClientMenuItem *owner;
  guint d;

  if (c->menu_roots == NULL || c->menu_stack == NULL
      || c->menu_top < 0
      || c->menu_top >= (gint) c->menu_roots->len)
    return NULL;
  owner = g_ptr_array_index (c->menu_roots, c->menu_top);
  for (d = 0; d + 1 < c->menu_stack->len; d++)
    {
      gint sel = g_array_index (c->menu_stack, gint, d);
      if (sel < 0 || sel >= (gint) owner->children->len)
        return NULL;
      owner = g_ptr_array_index (owner->children, sel);
    }
  return owner->children;
}

static gint
client_menu_selection (Client *c)
{
  if (c->menu_stack == NULL || c->menu_stack->len == 0)
    return -1;
  return g_array_index (c->menu_stack, gint, c->menu_stack->len - 1);
}

static void
client_menu_set_selection (Client *c, gint sel)
{
  if (c->menu_stack != NULL && c->menu_stack->len > 0)
    g_array_index (c->menu_stack, gint, c->menu_stack->len - 1) = sel;
}

/* Strip mnemonic markers: `__` -> `_`, `_x` -> `x`, trailing lone
 * `_` dropped. Must match the server's stripping exactly, since
 * the stripped label is sent back for validation. */
static gchar *
client_menu_strip_label (const gchar *label)
{
  GString *s = g_string_new ("");
  const gchar *p;
  for (p = label; *p != '\0'; p++)
    {
      if (*p == '_' && p[1] != '\0')
        {
          g_string_append_c (s, p[1]);
          p++;
        }
      else if (*p != '_')
        {
          g_string_append_c (s, *p);
        }
    }
  return g_string_free (s, FALSE);
}

/* Display form of a label: markers stripped, the mnemonic
 * character underlined. */
static gchar *
client_menu_display_label (const gchar *label)
{
  GString *s = g_string_new ("");
  const gchar *p;
  for (p = label; *p != '\0'; p++)
    {
      if (*p == '_' && p[1] == '_')
        {
          g_string_append_c (s, '_');
          p++;
        }
      else if (*p == '_' && p[1] != '\0')
        {
          /* Underline one UTF-8 character. */
          const gchar *next = g_utf8_next_char (p + 1);
          g_string_append (s, "\e[4m");
          g_string_append_len (s, p + 1, next - (p + 1));
          g_string_append (s, "\e[24m");
          p = next - 1;
        }
      else if (*p != '_')
        {
          g_string_append_c (s, *p);
        }
    }
  return g_string_free (s, FALSE);
}

/* Append text (may contain SGR) truncated to max_cells visible
 * cells, never cutting inside an escape sequence or a wide
 * character. Returns the visible cells appended. */
static glong
client_menu_append_truncated (GString *out, const gchar *text,
                              glong max_cells)
{
  const gchar *p = text;
  glong cells = 0;
  while (*p != '\0' && cells < max_cells)
    {
      if (p[0] == '\e' && p[1] == '[')
        {
          const gchar *q = p + 2;
          while (*q != '\0' && !(*q >= 0x40 && *q <= 0x7e))
            q++;
          if (*q != '\0')
            q++;
          g_string_append_len (out, p, q - p);
          p = q;
        }
      else
        {
          gunichar ch = g_utf8_get_char (p);
          const gchar *next = g_utf8_next_char (p);
          glong w = (ch != (gunichar) -1 && client_char_is_wide (ch))
                        ? 2
                        : 1;
          if (cells + w > max_cells)
            break;
          g_string_append_len (out, p, next - p);
          cells += w;
          p = next;
        }
    }
  return cells;
}

static void
client_menu_render (Client *c)
{
  /* Same fixed 256-colour pair as the tab bar, so the overlay is
   * readable on dark and light remote terminals alike. */
  const gchar *box_style = "\e[38;5;250;48;5;240m";
  const gchar *sel_style = "\e[1;38;5;240;48;5;250m";
  const gchar *dis_style = "\e[2;38;5;245;48;5;240m";
  GString *out;
  GPtrArray *list;
  glong *title_x;
  glong x = 0, box_left, box_width, inner, avail;
  gint sel, i, shown;
  guint t;

  if (!c->attached || !c->menu_mode || c->menu_roots == NULL
      || c->menu_roots->len == 0)
    return;

  /* Full re-render first, then the overlay on top: switching
   * menus or ascending can shrink the box, and this is the
   * simple way to leave no stale overlay rows behind. */
  client_render_full (c);
  out = g_string_new ("");

  /* Menu row: top-level titles, selected highlighted, others dim.
   * Cell layout matches TERMSHARE_MENU_TEXT (" File  Edit  ...")
   * so the row does not jump when menu mode opens. */
  title_x = g_new0 (glong, c->menu_roots->len);
  g_string_append (out, "\e[1;1H\e[K");
  for (t = 0; t < c->menu_roots->len; t++)
    {
      ClientMenuItem *top = g_ptr_array_index (c->menu_roots, t);
      gchar *display = client_menu_display_label (top->label);
      gchar *plain = client_menu_strip_label (top->label);
      glong cell_width = client_visible_width (plain) + 2;
      title_x[t] = x;
      if ((gint) t == c->menu_top)
        g_string_append (out, "\e[1;7m");
      else if (c->host_bg_set)
        g_string_append_printf (out, "\e[2;48;2;%u;%u;%um",
                                c->host_bg_r, c->host_bg_g,
                                c->host_bg_b);
      else
        g_string_append (out, "\e[2m");
      g_string_append_c (out, ' ');
      client_menu_append_truncated (
          out, display,
          MAX (0, c->client_cols - x - 1));
      g_string_append (out, " \e[0m");
      x += cell_width;
      g_free (display);
      g_free (plain);
    }
  /* The erase above cleared the menu row; repaint the rest of
   * it with the host background. */
  client_append_bg_fill (out, c, c->client_cols - x);

  list = client_menu_current_list (c);
  if (list == NULL || list->len == 0)
    {
      g_string_append (out, "\e[?25l");
      client_write (out->str, out->len);
      g_string_free (out, TRUE);
      g_free (title_x);
      return;
    }

  /* Box geometry: width from the widest item, clamped to the
   * terminal; left edge under the selected title, clamped so the
   * box fits. */
  inner = 0;
  for (t = 0; t < list->len; t++)
    {
      ClientMenuItem *item = g_ptr_array_index (list, t);
      gchar *plain;
      glong w;
      if (item->separator)
        continue;
      plain = client_menu_strip_label (item->label);
      /* "[n] " + check + label + optional submenu marker */
      w = 4 + 2 + client_visible_width (plain)
          + (item->has_submenu ? 2 : 0);
      inner = MAX (inner, w);
      g_free (plain);
    }
  box_width = MIN (inner + 2, MAX (1, c->client_cols));
  inner = box_width - 2;
  box_left = title_x[c->menu_top];
  if (box_left + box_width > c->client_cols)
    box_left = MAX (0, c->client_cols - box_width);
  g_free (title_x);

  /* Vertical window around the selection. */
  sel = client_menu_selection (c);
  avail = MAX (1, c->client_rows - 1);
  if (sel >= 0)
    {
      if (sel < c->menu_scroll)
        c->menu_scroll = sel;
      if (sel >= c->menu_scroll + avail)
        c->menu_scroll = sel - (gint) avail + 1;
    }
  c->menu_scroll = CLAMP (c->menu_scroll, 0,
                          MAX (0, (gint) list->len - (gint) avail));

  shown = 0;
  for (i = c->menu_scroll;
       i < (gint) list->len && shown < avail; i++, shown++)
    {
      ClientMenuItem *item = g_ptr_array_index (list, i);
      glong row = 1 + shown;
      g_string_append_printf (out, "\e[%ld;%ldH", row + 1,
                              box_left + 1);
      if (item->separator)
        {
          glong j;
          g_string_append (out, box_style);
          for (j = 0; j < box_width; j++)
            g_string_append (out, "─");
          g_string_append (out, "\e[0m");
          continue;
        }
      {
        const gchar *style = i == sel ? sel_style
                             : !item->sensitive ? dis_style
                                                : box_style;
        gchar *display = client_menu_display_label (item->label);
        GString *content = g_string_new ("");
        glong cells, pad;
        gint ordinal = -1;
        guint k;

        if (client_menu_item_selectable (item))
          {
            ordinal = 0;
            for (k = 0; k < (guint) i; k++)
              if (client_menu_item_selectable (
                      g_ptr_array_index (list, k)))
                ordinal++;
          }
        if (ordinal >= 0 && client_jump_index_char (ordinal) != '\0')
          g_string_append_printf (content, "[%c] ",
                                  client_jump_index_char (ordinal));
        else
          g_string_append (content, "    ");
        g_string_append (content, item->checked == 1 ? "✓ " : "  ");
        g_string_append (content, display);
        g_free (display);

        g_string_append (out, style);
        g_string_append_c (out, ' ');
        cells = client_menu_append_truncated (out, content->str,
                                              inner);
        g_string_free (content, TRUE);
        pad = inner - cells;
        if (item->has_submenu && pad >= 1)
          {
            glong j;
            for (j = 0; j < pad - 1; j++)
              g_string_append_c (out, ' ');
            g_string_append_c (out, '>');
          }
        else
          {
            glong j;
            for (j = 0; j < pad; j++)
              g_string_append_c (out, ' ');
          }
        g_string_append (out, " \e[0m");
      }
    }

  g_string_append (out, "\e[?25l");
  client_write (out->str, out->len);
  g_string_free (out, TRUE);
}

/* Leave menu mode. With rerender, the stored grid is redrawn so
 * the overlay disappears; SYNC handling passes FALSE because the
 * SYNC render follows immediately. menu_awaiting is deliberately
 * left alone: a MENU/ERROR reply may still be in flight. */
static void
client_menu_exit (Client *c, gboolean rerender)
{
  c->menu_mode = FALSE;
  client_menu_clear (c);
  if (rerender && c->attached)
    client_render_full (c);
}

static void
client_menu_enter (Client *c)
{
  c->jump_mode = FALSE;
  c->menu_mode = TRUE;
  if (!c->menu_awaiting)
    {
      terminal_share_frame_writer_queue_text (c->writer, "MENU\n");
      c->menu_awaiting = TRUE;
    }
  /* Clear the jump indices from the tab bar while waiting. */
  client_render_full (c);
}

/* Parse a MENU frame payload into the item tree and enter the
 * initial navigation state. Returns FALSE on an empty/garbled
 * structure (caller exits menu mode). */
static gboolean
client_menu_parse (Client *c, gchar **lines, gsize n_lines)
{
  GHashTable *by_path;
  gsize i;

  client_menu_clear (c);
  c->menu_roots = g_ptr_array_new ();
  by_path = g_hash_table_new (g_str_hash, g_str_equal);

  for (i = 1; i < n_lines; i++)
    {
      ClientMenuItem *item;
      gchar *path = NULL;

      if (g_strcmp0 (lines[i], "END") == 0)
        break;
      item = g_new0 (ClientMenuItem, 1);
      item->checked = -1;
      item->sensitive = TRUE;
      item->children = g_ptr_array_new ();

      if (g_str_has_prefix (lines[i], "SEP "))
        {
          item->separator = TRUE;
          item->sensitive = FALSE;
          path = g_strdup (lines[i] + 4);
          item->label = g_strdup ("");
        }
      else if (g_str_has_prefix (lines[i], "ITEM "))
        {
          gchar **f = g_strsplit (lines[i] + 5, "\t", 5);
          if (g_strv_length (f) < 5)
            {
              g_strfreev (f);
              client_menu_item_free (item);
              continue;
            }
          path = g_strdup (f[0]);
          item->sensitive = atoi (f[1]) != 0;
          item->checked = atoi (f[2]);
          item->has_submenu = atoi (f[3]) != 0;
          item->label = g_strdup (f[4]);
          g_strfreev (f);
        }
      else
        {
          client_menu_item_free (item);
          continue;
        }
      item->path = path;

      {
        gchar *dot = strrchr (path, '.');
        ClientMenuItem *parent = NULL;
        if (dot != NULL)
          {
            gchar *parent_path = g_strndup (path, dot - path);
            parent = g_hash_table_lookup (by_path, parent_path);
            g_free (parent_path);
          }
        item->parent = parent;
        if (parent != NULL)
          g_ptr_array_add (parent->children, item);
        else
          g_ptr_array_add (c->menu_roots, item);
        g_hash_table_insert (by_path, item->path, item);
      }
    }
  g_hash_table_destroy (by_path);

  if (c->menu_roots->len == 0)
    return FALSE;

  c->menu_top = 0;
  c->menu_stack = g_array_new (FALSE, FALSE, sizeof (gint));
  {
    ClientMenuItem *top = g_ptr_array_index (c->menu_roots, 0);
    gint sel = client_menu_first_selectable (top->children);
    g_array_append_val (c->menu_stack, sel);
  }
  c->menu_scroll = 0;
  return TRUE;
}

static void
client_menu_reset_to_top (Client *c)
{
  ClientMenuItem *top;
  gint sel;
  if (c->menu_stack != NULL)
    g_array_set_size (c->menu_stack, 0);
  else
    c->menu_stack = g_array_new (FALSE, FALSE, sizeof (gint));
  top = g_ptr_array_index (c->menu_roots, c->menu_top);
  sel = client_menu_first_selectable (top->children);
  g_array_append_val (c->menu_stack, sel);
  c->menu_scroll = 0;
}

static void
client_menu_descend (Client *c, ClientMenuItem *item)
{
  gint sel = client_menu_first_selectable (item->children);
  g_array_append_val (c->menu_stack, sel);
  c->menu_scroll = 0;
  client_menu_render (c);
}

static void
client_menu_activate_item (Client *c, ClientMenuItem *item)
{
  gchar *label = client_menu_strip_label (item->label);
  gchar *frame = g_strdup_printf ("MENU-ACTIVATE %s\t%s\n",
                                  item->path, label);
  terminal_share_frame_writer_queue_text (c->writer, frame);
  g_free (frame);
  g_free (label);
  client_menu_exit (c, TRUE);
}

/* Enter/index on an item: descend into its submenu, or activate
 * it on the host and leave menu mode. */
static void
client_menu_choose (Client *c, ClientMenuItem *item)
{
  if (item->has_submenu && item->children->len > 0)
    client_menu_descend (c, item);
  else if (!item->has_submenu)
    client_menu_activate_item (c, item);
  /* A submenu item with no children in the snapshot (depth cap)
   * does nothing. */
}

static void
client_menu_move (Client *c, gint delta)
{
  GPtrArray *list = client_menu_current_list (c);
  gint sel, n, i;
  if (list == NULL || list->len == 0)
    return;
  if (client_menu_first_selectable (list) < 0)
    return;
  n = (gint) list->len;
  sel = client_menu_selection (c);
  for (i = 0; i < n; i++)
    {
      sel = (sel + delta + n) % n;
      if (client_menu_item_selectable (
              g_ptr_array_index (list, sel)))
        break;
    }
  client_menu_set_selection (c, sel);
  client_menu_render (c);
}

static void
client_menu_left (Client *c)
{
  gint n;
  if (c->menu_roots == NULL || c->menu_roots->len == 0)
    return;
  if (c->menu_stack != NULL && c->menu_stack->len > 1)
    {
      g_array_set_size (c->menu_stack, c->menu_stack->len - 1);
      c->menu_scroll = 0;
      client_menu_render (c);
      return;
    }
  n = (gint) c->menu_roots->len;
  c->menu_top = (c->menu_top - 1 + n) % n;
  client_menu_reset_to_top (c);
  client_menu_render (c);
}

static void
client_menu_right (Client *c)
{
  GPtrArray *list = client_menu_current_list (c);
  gint sel = client_menu_selection (c), n;
  if (c->menu_roots == NULL || c->menu_roots->len == 0)
    return;
  if (list != NULL && sel >= 0 && sel < (gint) list->len)
    {
      ClientMenuItem *item = g_ptr_array_index (list, sel);
      if (item->has_submenu && item->children->len > 0)
        {
          client_menu_descend (c, item);
          return;
        }
    }
  n = (gint) c->menu_roots->len;
  c->menu_top = (c->menu_top + 1) % n;
  client_menu_reset_to_top (c);
  client_menu_render (c);
}

static void
client_menu_escape (Client *c)
{
  if (c->menu_stack != NULL && c->menu_stack->len > 1)
    {
      g_array_set_size (c->menu_stack, c->menu_stack->len - 1);
      c->menu_scroll = 0;
      client_menu_render (c);
    }
  else
    {
      client_menu_exit (c, TRUE);
    }
}

static void
client_menu_enter_key (Client *c)
{
  GPtrArray *list = client_menu_current_list (c);
  gint sel = client_menu_selection (c);
  if (list == NULL || sel < 0 || sel >= (gint) list->len)
    return;
  client_menu_choose (c, g_ptr_array_index (list, sel));
}

static void
client_menu_index_key (Client *c, gint ordinal)
{
  GPtrArray *list = client_menu_current_list (c);
  guint i;
  gint seen = 0;
  if (list == NULL)
    return;
  for (i = 0; i < list->len; i++)
    {
      ClientMenuItem *item = g_ptr_array_index (list, i);
      if (!client_menu_item_selectable (item))
        continue;
      if (seen == ordinal)
        {
          client_menu_set_selection (c, (gint) i);
          client_menu_choose (c, item);
          return;
        }
      seen++;
    }
  /* Out-of-range index: stay in menu mode, do nothing. */
}



/* ------------------------------------------------------------------ */
/* Line parsing helpers (payload is not NUL-terminated)                */
/* ------------------------------------------------------------------ */

/* Split payload into lines, keeping empty lines. Returns a NULL-
 * terminated array of newly allocated strings, and the count. */
static gchar **
client_split_lines (const guint8 *data, gsize len, gsize *n_out)
{
  GPtrArray *arr = g_ptr_array_new ();
  gsize start = 0, i;
  for (i = 0; i <= len; i++)
    {
      if (i == len || data[i] == '\n')
        {
          g_ptr_array_add (arr, g_strndup ((const gchar *) data + start,
                                           i - start));
          start = i + 1;
        }
    }
  /* A trailing newline produces a final empty element from the loop
   * above only when i == len after that newline; drop it so a frame
   * ending in '\n' does not gain a phantom line. */
  if (len > 0 && data[len - 1] == '\n' && arr->len > 0)
    {
      g_free (g_ptr_array_index (arr, arr->len - 1));
      g_ptr_array_remove_index (arr, arr->len - 1);
    }
  g_ptr_array_add (arr, NULL);
  if (n_out != NULL)
    *n_out = arr->len - 1;
  return (gchar **) g_ptr_array_free (arr, FALSE);
}

static gboolean
client_parse_tabbar_line (Client *c, const gchar *line)
{
  /* TABBAR <active> <close-buttons 0/1>\t<title>\t...
   * The close flag rides in the header field, after a space, so
   * an old client still parses it: atoi() stops at the space and
   * titles (fields+1) are unchanged. An old server sends only
   * "<active>", in which case the flag is absent and defaults
   * to no close mark. */
  gchar **fields;
  gint i, n, active = -1;
  gboolean close_buttons = FALSE;
  const gchar *space;
  if (!g_str_has_prefix (line, "TABBAR "))
    return FALSE;
  fields = g_strsplit (line + 7, "\t", -1);
  n = g_strv_length (fields);
  if (n < 1)
    {
      g_strfreev (fields);
      return FALSE;
    }
  active = atoi (fields[0]);
  space = strchr (fields[0], ' ');
  if (space != NULL)
    close_buttons = atoi (space + 1) != 0;
  client_set_tabs (c, active, fields + 1, n - 1, close_buttons);
  for (i = 0; i < n; i++)
    (void) i;
  g_strfreev (fields);
  return TRUE;
}



/* ------------------------------------------------------------------ */
/* Server frames                                                       */
/* ------------------------------------------------------------------ */

static void
client_send_resize (Client *c)
{
  gchar *text;
  if (c->writer == NULL || !client_get_size (c))
    return;
  if (g_getenv ("TERMSHARE_DEBUG") != NULL)
    g_printerr ("termshare-client: RESIZE %ldx%ld (%s)\n",
                c->client_cols, c->client_rows,
                c->session_source != NULL ? c->session_source
                                           : "pty");
  text = g_strdup_printf ("RESIZE %ld %ld\n", c->client_cols,
                          c->client_rows);
  terminal_share_frame_writer_queue_text (c->writer, text);
  g_free (text);
}


/* Host maximum capacity from a WINDOW line's optional trailing
 * "<cols>x<rows>" field.  FALSE for an old server. */
static gboolean
client_parse_window_host_size (const gchar *line,
                               glong *host_cols, glong *host_rows)
{
  gchar **f = g_strsplit (line, "\t", -1);
  gboolean ok = FALSE;
  if (f[2] != NULL
      && sscanf (f[2], "%ldx%ld", host_cols, host_rows) == 2
      && *host_cols > 0 && *host_rows > 0)
    ok = TRUE;
  g_strfreev (f);
  return ok;
}

/* "host max 190x49, grid will be 190x42" for a local console
 * of session_cols x session_rows: grid cols cap at the host
 * maximum capacity (a small host window can grow to it), grid
 * rows cap at local rows minus the 3 chrome rows. */
static void
client_print_grid_math (Client *c, glong host_cols, glong host_rows)
{
  if (c->session_cols > 0 && c->session_rows > TERMSHARE_CHROME_ROWS)
    g_print (" [host max %ldx%ld, grid will be %ldx%ld]",
             host_cols, host_rows,
             MIN (host_cols, c->session_cols),
             MIN (host_rows,
                  c->session_rows - TERMSHARE_CHROME_ROWS));
  else
    g_print (" [host max %ldx%ld]", host_cols, host_rows);
}

/* Print one line per window: "<label>  <tab1>* | <tab2> | ...".
 * The label is the sequential number when numbered is TRUE, else
 * the window id from the WINDOW line. Tab titles are what the user
 * recognises a session by, so the window title is not shown, except
 * as a fallback for a window with no tabs at all. The active tab
 * gets a trailing "*".  When the server reports the host grid
 * size, the resulting grid math rides on the same line. */
static void
client_print_session_list (Client *c, gchar **lines, gsize n_lines,
                           gboolean numbered)
{
  guint number = 0;
  guint window_id = 0;
  gchar *window_title = NULL;
  glong host_cols = 0, host_rows = 0;
  gboolean have_host = FALSE;
  GString *tabs = NULL;
  gsize i;

  for (i = 1; i < n_lines; i++)
    {
      if (g_str_has_prefix (lines[i], "WINDOW "))
        {
          /* Flush the previous window. */
          if (tabs != NULL)
            {
              {
                gchar *label = g_strdup_printf ("%u", numbered ? number : window_id);
                g_print ("%s  %s", label,
                         tabs->len > 0 ? tabs->str
                                       : (window_title != NULL ? window_title : ""));
                if (have_host)
                  client_print_grid_math (c, host_cols, host_rows);
                g_print ("\n");
                g_free (label);
              }
              g_string_free (tabs, TRUE);
              tabs = NULL;
              g_free (window_title);
              window_title = NULL;
            }
          number++;
          window_id = (guint) atoi (lines[i] + 7);
          have_host = client_parse_window_host_size (lines[i],
                                                     &host_cols,
                                                     &host_rows);
          {
            gchar **f = g_strsplit (lines[i], "\t", -1);
            window_title = g_strdup (f[1] != NULL ? f[1] : "");
            g_strfreev (f);
          }
          tabs = g_string_new ("");
        }
      else if (g_str_has_prefix (lines[i], "TAB ") && tabs != NULL)
        {
          gchar **f = g_strsplit (lines[i], "\t", -1);
          if (f[3] != NULL)
            {
              if (tabs->len > 0)
                g_string_append (tabs, " | ");
              g_string_append (tabs, f[3]);
              if (g_strcmp0 (f[2], "1") == 0)
                g_string_append_c (tabs, '*');
            }
          g_strfreev (f);
        }
    }
  if (tabs != NULL)
    {
      {
        gchar *label = g_strdup_printf ("%u", numbered ? number : window_id);
        g_print ("%s  %s", label,
                 tabs->len > 0 ? tabs->str
                               : (window_title != NULL ? window_title : ""));
        if (have_host)
          client_print_grid_math (c, host_cols, host_rows);
        g_print ("\n");
        g_free (label);
      }
      g_string_free (tabs, TRUE);
      g_free (window_title);
    }
}

/* Attach mode, after a LIST frame arrives: if a window id was given
 * on the command line, attach to it; otherwise print the sessions
 * numbered 1, 2, 3, ... (in list order, not by internal window id),
 * wait for the user to pick a number in normal mode, and attach to
 * the window behind that number. Returns after attaching or after
 * quitting on a bad / missing pick. */
static void
client_pick_and_attach (Client *c, gchar **lines, gsize n_lines)
{
  GArray *ids = g_array_new (FALSE, FALSE, sizeof (guint));
  gsize i;
  guint window_number = 0;

  for (i = 1; i < n_lines; i++)
    {
      if (g_str_has_prefix (lines[i], "WINDOW "))
        {
          guint id = (guint) atoi (lines[i] + 7);
          g_array_append_val (ids, id);
        }
    }

  if (ids->len == 0)
    {
      g_array_free (ids, TRUE);
      client_quit (c, "No shared windows are available.", 1);
      return;
    }

  if (c->target_set)
    {
      gboolean found = FALSE;
      guint j;
      for (j = 0; j < ids->len; j++)
        if (g_array_index (ids, guint, j) == c->target_window_id)
          found = TRUE;
      g_array_free (ids, TRUE);
      if (!found)
        {
          client_quit (c, "No such shared window.", 1);
          return;
        }
      {
        gchar *attach = g_strdup_printf ("ATTACH %u\n",
                                         c->target_window_id);
        /* Host/grid math before attach, same as the picker. */
        for (i = 1; i < n_lines; i++)
          {
            glong host_cols = 0, host_rows = 0;
            if (g_str_has_prefix (lines[i], "WINDOW ")
                && (guint) atoi (lines[i] + 7) == c->target_window_id
                && client_parse_window_host_size (lines[i], &host_cols,
                                                  &host_rows))
              {
                g_print ("Host max: %ldx%ld; grid will be %ldx%ld\n",
                         host_cols, host_rows,
                         MIN (host_cols, c->session_cols),
                         MIN (host_rows,
                              c->session_rows
                                - TERMSHARE_CHROME_ROWS));
                fflush (stdout);
                break;
              }
          }
        client_enter_raw (c);
        c->attached = TRUE;
        terminal_share_frame_writer_queue_text (c->writer, attach);
        g_free (attach);
        client_send_resize (c);
        if (c->query_pending_len > 0)
          {
            client_forward_bytes (c, c->query_pending,
                                  c->query_pending_len);
            c->query_pending_len = 0;
          }
      }
      return;
    }

  /* Numbered list, one line per window, tab titles joined
   * with " | ". window_number counts windows in list order, which
   * is the same order the ids array above was built in, so picking
   * number N maps to ids[N-1]. */
  client_print_local_size (c);
  client_print_session_list (c, lines, n_lines, TRUE);
  window_number = ids->len;

  {
    gchar buf[64];
    guint choice = 0;
    guint attach_id;
    gchar *attach;

    g_print ("Pick a session (1-%u): ", window_number);
    fflush (stdout);
    if (fgets (buf, sizeof (buf), stdin) == NULL)
      {
        g_array_free (ids, TRUE);
        client_quit (c, "No session picked.", 1);
        return;
      }
    choice = (guint) atoi (buf);
    if (choice < 1 || choice > ids->len)
      {
        g_array_free (ids, TRUE);
        client_quit (c, "No such session.", 1);
        return;
      }
    attach_id = g_array_index (ids, guint, choice - 1);
    g_array_free (ids, TRUE);
    attach = g_strdup_printf ("ATTACH %u\n", attach_id);
    client_enter_raw (c);
    c->attached = TRUE;
    terminal_share_frame_writer_queue_text (c->writer, attach);
    g_free (attach);
    client_send_resize (c);
    if (c->query_pending_len > 0)
      {
        client_forward_bytes (c, c->query_pending,
                              c->query_pending_len);
        c->query_pending_len = 0;
      }
  }
}

static void
client_frame_cb (const guint8 *data, gsize len, gpointer user_data)
{
  Client *c = user_data;
  gchar *text;
  gsize n_lines = 0;
  gchar **lines;

  if (len >= 7 && memcmp (data, "WELCOME", 7) == 0)
    return;
  if (len >= 4 && memcmp (data, "BUSY", 4) == 0)
    {
      client_quit (c, "Another client is already attached.", 1);
      return;
    }
  if (len >= 3 && memcmp (data, "BYE", 3) == 0)
    {
      text = g_strndup ((const gchar *) data, len);
      g_strchomp (text);
      client_quit (c, (g_str_has_prefix (text, "BYE ") && text[4] != '\0')
                          ? text + 4 : "Sharing stopped.", 0);
      g_free (text);
      return;
    }
  if (len >= 5 && memcmp (data, "ERROR", 5) == 0)
    {
      if (c->menu_mode || c->menu_awaiting)
        {
          /* Menu unavailable (e.g. an old server that does not
           * know MENU): leave menu mode and stay attached. */
          c->menu_awaiting = FALSE;
          if (c->menu_mode)
            client_menu_exit (c, TRUE);
          return;
        }
      text = g_strndup ((const gchar *) data, len);
      g_strchomp (text);
      client_quit (c, (g_str_has_prefix (text, "ERROR ") && text[6] != '\0')
                          ? text + 6 : "Server error.", 1);
      g_free (text);
      return;
    }

  lines = client_split_lines (data, len, &n_lines);
  if (n_lines == 0)
    {
      g_strfreev (lines);
      return;
    }

  if (g_str_has_prefix (lines[0], "LIST"))
    {
      if (c->list_mode)
        {
          client_print_session_list (c, lines, n_lines, FALSE);
          client_quit (c, NULL, 0);
          g_strfreev (lines);
          return;
        }

      client_pick_and_attach (c, lines, n_lines);
      g_strfreev (lines);
      return;
    }

  if (g_strcmp0 (lines[0], "MENU") == 0)
    {
      c->menu_awaiting = FALSE;
      if (c->menu_mode)
        {
          if (client_menu_parse (c, lines, n_lines))
            client_menu_render (c);
          else
            client_menu_exit (c, TRUE);
        }
      /* A late reply after the user already left menu mode is
       * simply dropped. */
      g_strfreev (lines);
      return;
    }

  if (g_str_has_prefix (lines[0], "SYNC "))
    {
      /* A SYNC (tab switch, resize) ends menu mode; the render
       * below replaces the overlay. */
      if (c->menu_mode)
        client_menu_exit (c, FALSE);
      glong cols = 0, rows = 0, cur_col = 0, cur_row = 0;
      gchar bg_hex[7] = "";
      gint n_fields = sscanf (lines[0], "SYNC %ld %ld %ld %ld %6s",
                              &cols, &rows, &cur_col, &cur_row,
                              bg_hex);
      if (n_fields >= 4
          && n_lines >= 2
          && client_parse_tabbar_line (c, lines[1]))
        {
          /* Optional host background (rrggbb): absent or garbled
           * means old host / no recorded defaults -- skip the
           * outside-grid fill, old behaviour. */
          c->host_bg_set = FALSE;
          if (n_fields == 5 && strlen (bg_hex) == 6)
            {
              gchar *end = NULL;
              gulong v = strtoul (bg_hex, &end, 16);
              if (end != NULL && *end == '\0')
                {
                  c->host_bg_r = (guint8) ((v >> 16) & 0xff);
                  c->host_bg_g = (guint8) ((v >> 8) & 0xff);
                  c->host_bg_b = (guint8) (v & 0xff);
                  c->host_bg_set = TRUE;
                }
            }
          /* Grid lines are lines[2 .. 2+rows-1]; missing lines are
           * treated as empty, extra lines are ignored. */
          gchar **grid = g_new0 (gchar *, rows > 0 ? rows : 1);
          glong i;
          for (i = 0; i < rows; i++)
            grid[i] = g_strdup ((2 + i < (glong) n_lines)
                                    ? lines[2 + i] : "");
          client_set_grid (c, cols, rows, grid);
          for (i = 0; i < rows; i++)
            g_free (grid[i]);
          g_free (grid);
          c->cursor_col = cur_col;
          c->cursor_row = cur_row;
          c->attached = TRUE;
          client_render_full (c);
        }
      g_strfreev (lines);
      return;
    }

  if (g_str_has_prefix (lines[0], "UPDATE "))
    {
      glong cur_col = 0, cur_row = 0;
      GString *out;
      gsize i;
      gboolean changed = FALSE;
      if (sscanf (lines[0], "UPDATE %ld %ld", &cur_col, &cur_row) != 2)
        {
          g_strfreev (lines);
          return;
        }
      out = g_string_new ("");
      for (i = 1; i < n_lines; i++)
        {
          if (g_str_has_prefix (lines[i], "ROW "))
            {
              gchar *tab = strchr (lines[i] + 4, '\t');
              glong row;
              if (tab == NULL)
                continue;
              row = atol (lines[i] + 4);
              if (row >= 0 && row < c->grid_rows)
                {
                  glong first = client_first_visible_row (c);
                  g_free (c->grid[row]);
                  c->grid[row] = g_strdup (tab + 1);
                  /* Rows above the visible window are scrolled
                   * off (host grid taller than this terminal);
                   * keep the stored copy current but do not
                   * render them. In menu mode nothing renders:
                   * the overlay owns the screen, and the stored
                   * grid is redrawn when menu mode exits. */
                  if (row >= first && !c->menu_mode)
                    {
                      glong cells = client_render_row_text (
                          out, TERMSHARE_CHROME_ROWS + (row - first),
                          tab + 1, c->grid_cols);
                      /* Keep the right-of-grid host background
                       * (the row erase above cleared it). */
                      client_append_bg_fill (out, c,
                                             c->client_cols - cells);
                    }
                  changed = TRUE;
                }
            }
        }
      if (cur_col != c->cursor_col || cur_row != c->cursor_row)
        changed = TRUE;
      c->cursor_col = cur_col;
      c->cursor_row = cur_row;
      if (changed && !c->menu_mode)
        {
          client_move_cursor (out, c);
          client_write (out->str, out->len);
        }
      g_string_free (out, TRUE);
      g_strfreev (lines);
      return;
    }

  if (g_str_has_prefix (lines[0], "SIZE "))
    {
      /* A SIZE frame is always followed by a SYNC, which does the
       * actual re-render; nothing to do here. */
      g_strfreev (lines);
      return;
    }

  if (g_str_has_prefix (lines[0], "TABBAR "))
    {
      /* Stored state always updates; rendering is suppressed in
       * menu mode so the overlay is not overwritten. */
      if (client_parse_tabbar_line (c, lines[0]) && c->attached
          && !c->menu_mode)
        {
          GString *out = g_string_new ("");
          client_render_tabbar (out, c);
          client_move_cursor (out, c);
          client_write (out->str, out->len);
          g_string_free (out, TRUE);
        }
      g_strfreev (lines);
      return;
    }

  g_strfreev (lines);
}

static void
client_end_cb (gpointer user_data)
{
  Client *c = user_data;
  if (c->list_mode && !c->attached)
    client_quit (c, "Sharing is off on the host.", 1);
  else if (c->attached)
    client_quit (c, "Host disconnected.", 0);
  else
    client_quit (c, "Connection closed.", 1);
}

/* Re-render only the tab bar (and cursor), e.g. on entering or
 * leaving jump mode, without waiting for a server frame. */
static void
client_rerender_tabbar (Client *c)
{
  GString *out;
  if (!c->attached)
    return;
  out = g_string_new ("");
  client_render_tabbar (out, c);
  client_move_cursor (out, c);
  client_write (out->str, out->len);
  g_string_free (out, TRUE);
}

static void
client_send_goto (Client *c, gint n_1based)
{
  gchar *text = g_strdup_printf ("GOTO %d\n", n_1based);
  terminal_share_frame_writer_queue_text (c->writer, text);
  g_free (text);
}

/* If input[i] starts a CSI/SS3 escape sequence, return its
 * length; -1 if it is split across reads (the caller holds the
 * bytes in c->pending until the final byte arrives); 0 if it is
 * not a sequence (a lone ESC, or any other byte). A split
 * sequence whose ESC lands exactly on a read boundary reads as a
 * lone ESC -- accepted, since interactive keypresses arrive in
 * one read. */
static gssize
client_escape_seq_len (const gchar *input, gsize i, gsize total)
{
  gsize j;
  if (input[i] != 0x1b || i + 1 >= total)
    return 0;
  if (input[i + 1] != '[' && input[i + 1] != 'O')
    return 0;
  j = i + 2;
  while (j < total && !(input[j] >= 0x40 && input[j] <= 0x7e))
    j++;
  if (j >= total)
    return -1;
  return (gssize) (j - i + 1);
}

static void
client_forward_bytes (Client *c, const gchar *data, gsize len)
{
  GString *frame;
  if (len == 0)
    return;
  frame = g_string_new ("INPUT ");
  g_string_append_len (frame, data, len);
  terminal_share_frame_writer_queue (c->writer, frame->str, frame->len);
  g_string_free (frame, TRUE);
}

/* Is this escape sequence a jump-mode navigation key (arrow,
 * Home, End)? On TRUE, *delta is -1/+1 for arrows, or *home /
 * *end is set. CSI and SS3 forms, modified or not (Ctrl+Right
 * counts as Right, as in menu mode). Anything else returns
 * FALSE and keeps its old jump-mode meaning: cancel and forward
 * the whole sequence. */
static gboolean
client_jump_nav_key (const gchar *input, gsize i, gsize seq,
                     gint *delta, gboolean *home, gboolean *end)
{
  gchar final;
  *delta = 0;
  *home = FALSE;
  *end = FALSE;
  if (seq < 3)
    return FALSE;
  final = input[i + seq - 1];
  if (input[i + 1] == 'O')
    {
      if (seq != 3)
        return FALSE;
    }
  else if (final == '~')
    {
      /* CSI <n>~ : 1/7 Home, 4/8 End (first parameter, so
       * modified forms like 1;5~ count too). */
      gint n = atoi (input + i + 2);
      if (n == 1 || n == 7)
        *home = TRUE;
      else if (n == 4 || n == 8)
        *end = TRUE;
      else
        return FALSE;
      return TRUE;
    }
  else
    {
      /* CSI arrows/Home/End: parameters are digits/semicolons
       * only (a private marker like '?' or '>' is some other
       * sequence, e.g. a device reply, not a key). */
      gsize j;
      for (j = i + 2; j < i + seq - 1; j++)
        if (!g_ascii_isdigit (input[j]) && input[j] != ';')
          return FALSE;
    }
  switch (final)
    {
    case 'A': /* Up */
    case 'D': /* Left */
      *delta = -1;
      return TRUE;
    case 'B': /* Down */
    case 'C': /* Right */
      *delta = 1;
      return TRUE;
    case 'H':
      *home = TRUE;
      return TRUE;
    case 'F':
      *end = TRUE;
      return TRUE;
    default:
      return FALSE;
    }
}

/* Process one chunk of stdin bytes: detach leader, jump/menu
 * modes, forwarding.  Split escape sequences are held in
 * c->pending.  Returns FALSE when the client is quitting. */
static gboolean
client_process_input (Client *c, const gchar *input, gsize total)
{
  gsize i = 0;
  GString *forward = g_string_new ("");

  while (i < total)
    {
      guchar b = (guchar) input[i];
      /* Ctrl+] detaches, in jump mode too. It is checked before
       * anything else so that the byte never reaches the host
       * shell; bytes already collected for forwarding in this
       * read are discarded, as in the pre-jump-mode code. */
      if (b == 0x1d)
        {
          GBytes *frame = terminal_share_encode_frame ("DETACH\n", 7);
          gsize size;
          gconstpointer data = g_bytes_get_data (frame, &size);
          GOutputStream *out =
              g_io_stream_get_output_stream (G_IO_STREAM (c->conn));
          g_output_stream_write_all (out, data, size, NULL, NULL, NULL);
          g_bytes_unref (frame);
          g_string_free (forward, TRUE);
          client_quit (c, NULL, 0);
          return FALSE;
        }
      if (c->menu_mode)
        {
          /* Menu mode is modal: keys navigate, nothing is
           * forwarded, unrecognised keys are ignored. Ctrl+]
           * above still detaches; Ctrl+\ leaves to normal. */
          if (b == 0x1c)
            {
              client_menu_exit (c, TRUE);
              i++;
              continue;
            }
          if (b == 0x1b)
            {
              gssize seq = client_escape_seq_len (input, i, total);
              if (seq < 0)
                {
                  if (total - i < sizeof (c->pending))
                    {
                      memcpy (c->pending, input + i, total - i);
                      c->pending_len = total - i;
                    }
                  break;
                }
              if (seq > 0)
                {
                  /* Arrow keys by final byte, CSI or SS3,
                   * modified or not. Anything else is ignored. */
                  switch (input[i + seq - 1])
                    {
                    case 'A':
                      client_menu_move (c, -1);
                      break;
                    case 'B':
                      client_menu_move (c, 1);
                      break;
                    case 'C':
                      client_menu_right (c);
                      break;
                    case 'D':
                      client_menu_left (c);
                      break;
                    default:
                      break;
                    }
                  i += (gsize) seq;
                  continue;
                }
              /* Lone ESC: ascend, or leave menu mode at top. */
              client_menu_escape (c);
              i++;
              continue;
            }
          if (b == '\r' || b == '\n')
            {
              client_menu_enter_key (c);
              i++;
              continue;
            }
          {
            gint idx = client_jump_index_for_char ((gchar) b);
            if (idx >= 0)
              client_menu_index_key (c, idx);
          }
          i++;
          continue;
        }
      if (c->jump_mode)
        {
          if (b == 0x1c)
            {
              /* Leader again: menu mode (when attached). Before
               * attach completes it just cancels, as before. */
              if (c->attached)
                client_menu_enter (c);
              else
                {
                  c->jump_mode = FALSE;
                  client_rerender_tabbar (c);
                }
              i++;
              continue;
            }
          if (b == 0x1b)
            {
              /* Arrow/Home/End: move the selection among tabs,
               * wrapping, and stay in jump mode (consumed, never
               * forwarded). Any other escape sequence: forward
               * the whole sequence and cancel jump mode. A lone
               * ESC cancels and forwards nothing. */
              gssize seq = client_escape_seq_len (input, i, total);
              gint delta;
              gboolean home, end;
              if (seq < 0)
                {
                  if (total - i < sizeof (c->pending))
                    {
                      memcpy (c->pending, input + i, total - i);
                      c->pending_len = total - i;
                    }
                  break;
                }
              if (seq > 0
                  && client_jump_nav_key (input, i, (gsize) seq,
                                          &delta, &home, &end))
                {
                  if (c->n_tabs > 0)
                    {
                      if (home)
                        c->jump_selected = 0;
                      else if (end)
                        c->jump_selected = c->n_tabs - 1;
                      else
                        c->jump_selected =
                            (c->jump_selected + delta + c->n_tabs)
                            % c->n_tabs;
                      client_rerender_tabbar (c);
                    }
                  i += (gsize) seq;
                  continue;
                }
              c->jump_mode = FALSE;
              if (seq > 0)
                g_string_append_len (forward, input + i, (gsize) seq);
              client_rerender_tabbar (c);
              i += seq > 0 ? (gsize) seq : 1;
              continue;
            }
          if (b == '\r' || b == '\n')
            {
              /* Enter: jump to the arrow-selected tab. Sending
               * GOTO for the already-active tab is harmless: the
               * server switches to the same page and resyncs. */
              if (c->n_tabs > 0 && c->jump_selected >= 0
                  && c->jump_selected < c->n_tabs)
                {
                  client_send_goto (c, c->jump_selected + 1);
                  c->jump_mode = FALSE;
                  client_rerender_tabbar (c);
                }
              i++;
              continue;
            }
          {
            gint idx = client_jump_index_for_char ((gchar) b);
            if (idx >= 0)
              {
                if (idx < c->n_tabs)
                  {
                    client_send_goto (c, idx + 1);
                    c->jump_mode = FALSE;
                    client_rerender_tabbar (c);
                  }
                /* Out-of-range index: send no GOTO, stay in jump
                 * mode, forward nothing -- the user can press
                 * another index or Esc. */
                i++;
                continue;
              }
          }
          /* Any other key: cancel jump mode and forward it, so
           * an accidental leader press eats no keystroke. */
          c->jump_mode = FALSE;
          g_string_append_c (forward, (gchar) b);
          client_rerender_tabbar (c);
          i++;
          continue;
        }
      /* Not in jump mode. */
      if (b == 0x1c)
        {
          c->jump_mode = TRUE;
          /* Arrow selection starts at the active tab. */
          c->jump_selected = c->active_tab;
          if (c->jump_selected < 0)
            c->jump_selected = 0;
          if (c->n_tabs > 0 && c->jump_selected >= c->n_tabs)
            c->jump_selected = c->n_tabs - 1;
          client_rerender_tabbar (c);
          i++;
          continue;
        }
      g_string_append_c (forward, (gchar) b);
      i++;
    }

  if (forward->len > 0)
    client_forward_bytes (c, forward->str, forward->len);
  g_string_free (forward, TRUE);
  return TRUE;
}

/* Re-render at the current client size even if the host grid
 * did not change (e.g. the remote grew: the window stays
 * top-left and the extra space must be cleared of stale rows).
 * In menu mode the overlay is redrawn at the new size; the
 * SYNC that usually follows a resize exits menu mode. */
static void
client_resize_render (Client *c)
{
  if (!c->attached)
    return;
  client_write ("\e[2J", 4);
  if (c->menu_mode && c->menu_roots != NULL)
    client_menu_render (c);
  else
    client_render_full (c);
}

/* Match a CSI 8;rows;cols t size-query answer at input[i].
 * Returns 1 (consumed/rows/cols set) on a complete exact
 * answer, -1 if input[i..total) is a prefix of one (split
 * across reads: hold it), 0 otherwise.  Only the exact answer
 * shape matches, so user escape sequences are never eaten. */
static gint
client_size_answer_match (const gchar *input, gsize i, gsize total,
                          gsize *consumed, glong *rows, glong *cols)
{
  static const gchar head[] = "\e[8;";
  gsize j = i;
  gint part;

  for (part = 0; part < 4; part++)
    {
      if (j >= total)
        return -1;
      if (input[j] != head[part])
        return 0;
      j++;
    }
  *rows = 0;
  if (j >= total)
    return -1;
  if (!g_ascii_isdigit (input[j]))
    return 0;
  while (j < total && g_ascii_isdigit (input[j]))
    {
      *rows = *rows * 10 + (input[j] - '0');
      if (*rows > 100000)
        return 0;
      j++;
    }
  if (j >= total)
    return -1;
  if (input[j] != ';')
    return 0;
  j++;
  *cols = 0;
  if (j >= total)
    return -1;
  if (!g_ascii_isdigit (input[j]))
    return 0;
  while (j < total && g_ascii_isdigit (input[j]))
    {
      *cols = *cols * 10 + (input[j] - '0');
      if (*cols > 100000)
        return 0;
      j++;
    }
  if (j >= total)
    return -1;
  if (input[j] != 't')
    return 0;
  *consumed = j - i + 1;
  return 1;
}

static gboolean
client_stdin_cb (GIOChannel *source, GIOCondition condition,
                 gpointer user_data)
{
  Client *c = user_data;
  gchar buf[4096];
  /* Combined input: any bytes held over from the previous
   * read, then this read. */
  gchar input[4096 + 128];
  gsize total = 0;
  ssize_t n;
  (void) source;
  if ((condition & (G_IO_HUP | G_IO_ERR)) != 0)
    {
      client_quit (c, NULL, 0);
      return FALSE;
    }
  n = read (STDIN_FILENO, buf, sizeof (buf));
  if (n <= 0)
    {
      client_quit (c, NULL, 0);
      return FALSE;
    }
  if (c->pending_len > 0)
    {
      memcpy (input, c->pending, c->pending_len);
      total = c->pending_len;
      c->pending_len = 0;
    }
  memcpy (input + total, buf, (gsize) n);
  total += (gsize) n;

  if (c->query_awaiting)
    {
      /* A SIGWINCH re-query is outstanding: strip its exact
       * CSI 8;rows;cols t answer wherever it sits, hold a
       * split answer prefix at the end for the next read, and
       * process every other byte as normal input. */
      gchar cleaned[4096 + 128];
      gsize cleaned_len = 0;
      gsize i = 0;
      gboolean answered = FALSE;
      while (i < total)
        {
          gsize consumed = 0;
          glong rows = 0, cols = 0;
          gint match = input[i] == '\e'
            ? client_size_answer_match (input, i, total,
                                        &consumed, &rows, &cols)
            : 0;
          if (match > 0)
            {
              if (cols >= 1 && rows > TERMSHARE_CHROME_ROWS)
                {
                  c->queried_cols = cols;
                  c->queried_rows = rows;
                  c->session_cols = cols;
                  c->session_rows = rows;
                  c->session_source = "terminal";
                }
              answered = TRUE;
              i += consumed;
              continue;
            }
          if (match < 0 && total - i < sizeof (c->pending))
            {
              /* Possible split answer: hold the tail.  The
               * query timeout flushes it as input if no answer
               * completes it. */
              memcpy (c->pending, input + i, total - i);
              c->pending_len = total - i;
              break;
            }
          cleaned[cleaned_len++] = input[i++];
        }
      if (answered)
        {
          c->query_awaiting = FALSE;
          if (c->query_timeout_id != 0)
            {
              g_source_remove (c->query_timeout_id);
              c->query_timeout_id = 0;
            }
        }
      if (!client_process_input (c, cleaned, cleaned_len))
        return FALSE;
      if (answered)
        {
          client_send_resize (c);
          client_resize_render (c);
        }
      return TRUE;
    }
  return client_process_input (c, input, total);
}

/* SIGWINCH re-query went unanswered: keep the last queried
 * size, flush any held split-answer prefix as input, and
 * re-send RESIZE/render as a plain SIGWINCH would. */
static gboolean
client_query_timeout_cb (gpointer user_data)
{
  Client *c = user_data;
  c->query_timeout_id = 0;
  c->query_awaiting = FALSE;
  if (c->pending_len > 0)
    {
      gchar held[128];
      gsize held_len = c->pending_len;
      memcpy (held, c->pending, held_len);
      c->pending_len = 0;
      if (!client_process_input (c, held, held_len))
        return FALSE;
    }
  client_send_resize (c);
  client_resize_render (c);
  return FALSE;
}

static gboolean
client_sigwinch_cb (gpointer user_data)
{
  Client *c = user_data;
  if (c->attached && c->override_cols <= 0
      && c->session_cols > 0 && c->session_rows > 0)
    {
      /* The frozen session size -- not the ioctl size, which
       * webssh flips to 80x23 -- is authoritative, whatever
       * source it came from.  Re-query the terminal; a fresh
       * answer (stripped in client_stdin_cb) updates the
       * session size, the timeout keeps it.  RESIZE/render
       * happen then. */
      if (!c->query_awaiting)
        {
          c->query_awaiting = TRUE;
          client_write ("\e[18t", 5);
          c->query_timeout_id =
              g_timeout_add (200, client_query_timeout_cb, c);
        }
      return TRUE;
    }
  client_send_resize (c);
  client_resize_render (c);
  return TRUE;
}

static gboolean
client_signal_cb (gpointer user_data)
{
  Client *c = user_data;
  client_quit (c, NULL, 0);
  return FALSE;
}



int
main (int argc, char **argv)
{
  Client c;
  gchar *socket_path;
  GSocketClient *socket_client;
  GSocketAddress *address;
  GError *error = NULL;
  GIOChannel *stdin_channel;

  memset (&c, 0, sizeof (c));
  c.loop = g_main_loop_new (NULL, FALSE);
  c.exit_code = 0;

  /* No arguments means: show the numbered session list and wait
   * for the user to pick one (the same as "attach" with no id).
   * --size COLSxROWS (or TERMSHARE_SIZE=COLSxROWS) overrides the
   * reported terminal size, for consoles whose pty size lies
   * about the visual area. */
  {
    const gchar *positional[2] = { NULL, NULL };
    int n_positional = 0;
    int i;
    const gchar *env_size = g_getenv ("TERMSHARE_SIZE");
    if (env_size != NULL
        && !client_parse_size (env_size, &c.override_cols,
                               &c.override_rows))
      {
        g_printerr ("termshare-client: bad TERMSHARE_SIZE '%s' "
                    "(want COLSxROWS, rows > %d)\n",
                    env_size, TERMSHARE_CHROME_ROWS);
        return 2;
      }
    for (i = 1; i < argc; i++)
      {
        if (g_strcmp0 (argv[i], "--size") == 0)
          {
            if (i + 1 >= argc
                || !client_parse_size (argv[i + 1], &c.override_cols,
                                       &c.override_rows))
              {
                g_printerr ("Usage: %s [list | attach [window-id]] "
                            "[--size COLSxROWS]\n", argv[0]);
                return 2;
              }
            i++;
          }
        else if (g_str_has_prefix (argv[i], "--size="))
          {
            if (!client_parse_size (argv[i] + 7, &c.override_cols,
                                    &c.override_rows))
              {
                g_printerr ("Usage: %s [list | attach [window-id]] "
                            "[--size COLSxROWS]\n", argv[0]);
                return 2;
              }
          }
        else if (n_positional < 2)
          positional[n_positional++] = argv[i];
        else
          {
            g_printerr ("Usage: %s [list | attach [window-id]] "
                        "[--size COLSxROWS]\n", argv[0]);
            return 2;
          }
      }
    if (n_positional >= 1 && g_strcmp0 (positional[0], "list") != 0
        && g_strcmp0 (positional[0], "attach") != 0)
      {
        g_printerr ("Usage: %s [list | attach [window-id]] "
                    "[--size COLSxROWS]\n", argv[0]);
        return 2;
      }
    c.list_mode = (n_positional >= 1
                   && g_strcmp0 (positional[0], "list") == 0);
    if (!c.list_mode && n_positional >= 2)
      {
        c.target_window_id = (guint) atoi (positional[1]);
        c.target_set = TRUE;
      }
  }

  if (!c.list_mode)
    {
      /* Tell the user the local console size before attach:
       * ask the terminal itself (CSI 18t) in case the pty size
       * lies, then print what RESIZE will send. */
      client_query_terminal_size (&c);
      if (!client_freeze_session_size (&c))
        {
          g_printerr ("termshare-client: cannot determine "
                      "terminal size\n");
          return 1;
        }
      if (c.target_set)
        client_print_local_size (&c);
      /* Otherwise the session picker prints it above the list. */
    }
  if (!c.list_mode && c.client_rows <= TERMSHARE_CHROME_ROWS)
    {
      g_printerr ("termshare-client: terminal too small for the shared "
                  "window (needs more than %d rows)\n",
                  TERMSHARE_CHROME_ROWS);
      return 1;
    }

  socket_path = g_build_filename (g_get_user_runtime_dir (),
                                  "termshare", "share.sock", NULL);
  if (!g_file_test (socket_path, G_FILE_TEST_EXISTS))
    {
      g_printerr ("termshare-client: sharing is off on the host "
                  "(no socket at %s)\n", socket_path);
      g_free (socket_path);
      return 1;
    }

  socket_client = g_socket_client_new ();
  address = g_unix_socket_address_new (socket_path);
  c.conn = g_socket_client_connect (socket_client,
                                    G_SOCKET_CONNECTABLE (address),
                                    NULL, &error);
  g_object_unref (address);
  g_object_unref (socket_client);
  g_free (socket_path);
  if (c.conn == NULL)
    {
      g_printerr ("termshare-client: cannot connect to the host: %s\n",
                  error != NULL ? error->message : "unknown error");
      g_clear_error (&error);
      return 1;
    }

  c.writer = terminal_share_frame_writer_new (
      g_io_stream_get_output_stream (G_IO_STREAM (c.conn)));
  c.reader = terminal_share_frame_reader_new (
      g_io_stream_get_input_stream (G_IO_STREAM (c.conn)),
      client_frame_cb, client_end_cb, &c);
  terminal_share_frame_reader_start (c.reader);

  /* The server sends WELCOME first; LIST is the first real exchange
   * in both modes. */
  terminal_share_frame_writer_queue_text (c.writer, "LIST\n");

  if (!c.list_mode)
    {
      stdin_channel = g_io_channel_unix_new (STDIN_FILENO);
      g_io_channel_set_encoding (stdin_channel, NULL, NULL);
      g_io_add_watch (stdin_channel, G_IO_IN | G_IO_HUP | G_IO_ERR,
                      client_stdin_cb, &c);
      g_io_channel_unref (stdin_channel);
      g_unix_signal_add (SIGWINCH, client_sigwinch_cb, &c);
      g_unix_signal_add (SIGINT, client_signal_cb, &c);
      g_unix_signal_add (SIGTERM, client_signal_cb, &c);
    }

  g_main_loop_run (c.loop);

  /* Flush any queued DETACH before closing, best effort. */
  if (c.writer != NULL)
    {
      /* The writer queue is asynchronous; a short main-loop iteration
       * is not guaranteed to flush it, so a DETACH already queued is
       * best effort. The server also learns of the disconnect from
       * EOF, which restores the host size the same way. */
    }
  client_restore_terminal (&c);
  if (c.reader != NULL)
    terminal_share_frame_reader_free (c.reader);
  if (c.writer != NULL)
    terminal_share_frame_writer_free (c.writer);
  if (c.conn != NULL)
    {
      g_io_stream_close (G_IO_STREAM (c.conn), NULL, NULL);
      g_object_unref (c.conn);
    }
  if (c.exit_message != NULL)
    {
      g_printerr ("termshare-client: %s\n", c.exit_message);
      g_free (c.exit_message);
    }
  g_main_loop_unref (c.loop);
  return c.exit_code;
}
