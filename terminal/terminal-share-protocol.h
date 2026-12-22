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
 * termshare wire protocol, version 1.
 *
 * Transport: one Unix domain socket, one client at a time.
 * Framing: every frame is a 4-byte big-endian length followed by that
 * many payload bytes. The payload is not NUL-terminated. Text messages
 * are lines separated by '\n'; fields inside a line are separated by
 * '\t' so that titles containing spaces survive intact.
 *
 * Client -> server:
 *   LIST\n
 *   ATTACH <window-id>\n
 *   INPUT <raw bytes>          (no trailing newline; the frame length
 *                               delimits the bytes, so NULs survive)
 *   RESIZE <cols> <rows>\n     (client terminal size, chrome included)
 *   GOTO <n>\n                 (tab-jump: switch to tab <n>, 1-based,
 *                               as shown by the client's jump-mode
 *                               indices; the server validates
 *                               1 <= n <= page count and silently
 *                               ignores an out-of-range index, which
 *                               can happen if tabs changed since the
 *                               TABBAR frame the client used)
 *   MENU\n                     (remote menu access: request the
 *                               attached window's menu structure;
 *                               answered by one MENU frame below.
 *                               An old server replies ERROR Unknown
 *                               command; the client treats ERROR
 *                               while awaiting a menu as "menu
 *                               unavailable" and stays attached)
 *   MENU-ACTIVATE <path>\t<label>\n
 *                              (activate the menu item at <path>
 *                               in the attached window; <label> is
 *                               the snapshot label with mnemonic
 *                               markers stripped. The server
 *                               revalidates path, visibility,
 *                               sensitivity and label against the
 *                               current menus and silently does
 *                               nothing on any mismatch; it never
 *                               replies, so a stale activation
 *                               cannot error the client. The Share
 *                               Terminal toggle is never remotely
 *                               activatable)
 *   DETACH\n
 *
 * Server -> client:
 *   WELCOME 1\n
 *   LIST\nWINDOW <id>\t<title>[\t<host-max-cols>x<host-max-rows>]\nTAB <window-id>\t<tab-id>\t<active 0/1>\t<title>\nEND\n
 *     (host maximum capacity -- work area at current char
 *     geometry, at least the current grid, so a small host
 *     window reports what it can grow to -- is an optional
 *     trailing WINDOW field so
 *     the client picker can show the resulting grid size before
 *     attach: min(host-cols, local-cols) x
 *     min(host-rows, local-rows - 3).  Old clients ignore it;
 *     new clients parse it when present, an old server simply
 *     omits it and no math is shown)
 *   SYNC <cols> <rows> <cursor-col> <cursor-row> [<bg-rrggbb>]\n
 *   TABBAR <active-index> <close-buttons 0/1>\t<title>\t<title>...\n
 *     (close-buttons is the host's misc-tab-close-buttons
 *     preference, kept for protocol compatibility; current
 *     clients parse it but do not render a close mark, since
 *     the × is not necessary.  Old clients ignore it, since atoi()
 *     stops at the space and titles follow the tab separator)
 *   <grid row 0>\n ... <grid row rows-1>\n
 *     (cols/rows are the grid size; cursor-row is a visible row,
 *     or == rows when the cursor is below the visible view (host
 *     scrolled up), in which case the client hides the cursor;
 *     UPDATE cursor-row follows the same rule;
 *     the TABBAR line and exactly <rows> grid lines follow the SYNC
 *     line in the same frame.  Grid lines are padded to exactly
 *     <cols> cells with spaces carrying the trailing runs'
 *     attributes, so blank/trailing cells paint the host
 *     background.  <bg-rrggbb> is the optional host default
 *     background as 6 hex digits, no '#', omitted when the host
 *     has no recorded defaults: the client fills the panel
 *     outside the grid (right of <cols>, below the grid, menu
 *     row) with it, and skips the fill when absent.  Old clients
 *     sscanf the first 4 SYNC fields and ignore the background)
 *   UPDATE <cursor-col> <cursor-row>\nROW <row>\t<text>\n...
 *     (zero or more ROW lines; no ROW lines means cursor-only move)
 *   SIZE <cols> <rows>\n       (grid size changed; a SYNC follows)
 *   TABBAR <active-index> <close-buttons 0/1>\t<title>...\n
 *   MENU\n                     (menu structure of the attached
 *                               window, in reply to MENU; the whole
 *                               tree in one frame, depth-first)
 *   ITEM <path>\t<sensitive 0/1>\t<checked -1/0/1>\t<submenu 0/1>\t<label>\n
 *   SEP <path>\n
 *   END\n                      (<path> is dot-separated indices
 *                               among visible siblings, separators
 *                               included: top-level menus are 0, 1,
 *                               2, ..., their items 0.0, 0.1, ...,
 *                               deeper 2.5.1. <label> is last, may
 *                               contain spaces, is sanitized of
 *                               tabs/newlines, and keeps mnemonic
 *                               markers: `_x` marks x as the
 *                               mnemonic, `__` is a literal
 *                               underscore. checked is -1 for a
 *                               non-check item, else 0/1. The Share
 *                               Terminal toggle is reported
 *                               sensitive=0)
 *   BUSY\n
 *   ERROR <message>\n
 *   BYE <reason>\n
 *
 * Rendering note: the client draws three chrome rows above the grid:
 * a menu row, an indicator row and a tab-bar row. That is why the
 * server converts a client's total size to a grid size by subtracting
 * TERMSHARE_CHROME_ROWS from the row count (see the server).
 */

#ifndef TERMINAL_SHARE_PROTOCOL_H
#define TERMINAL_SHARE_PROTOCOL_H

#include <gio/gio.h>
/* Explicit, not via gio.h: glib 2.72 on Ubuntu 22.04 does not include
 * gunixsocketaddress.h from gio.h (glib 2.80 on 24.04 does), so without
 * this the Jammy build fails with an implicit declaration of
 * g_unix_socket_address_new, used by both the client and the server. */
#include <gio/gunixsocketaddress.h>

G_BEGIN_DECLS

#define TERMSHARE_PROTOCOL_VERSION 1
#define TERMSHARE_CHROME_ROWS 3
#define TERMSHARE_MAX_FRAME (1024 * 1024)
#define TERMSHARE_MENU_TEXT " File  Edit  View  Terminal  Tabs  Help"

/* --- asynchronous frame reader -------------------------------------- */

/* Called for each complete frame. data is valid only for the call. */
typedef void (*TerminalShareFrameFunc) (const guint8 *data,
                                        gsize len,
                                        gpointer user_data);
/* Called once when the stream ends or errors, after which the reader
 * stops itself. */
typedef void (*TerminalShareFrameEndFunc) (gpointer user_data);

typedef struct _TerminalShareFrameReader TerminalShareFrameReader;

TerminalShareFrameReader *
terminal_share_frame_reader_new (GInputStream *stream,
                                 TerminalShareFrameFunc on_frame,
                                 TerminalShareFrameEndFunc on_end,
                                 gpointer user_data);
void
terminal_share_frame_reader_start (TerminalShareFrameReader *reader);
void
terminal_share_frame_reader_free (TerminalShareFrameReader *reader);

/* --- asynchronous frame writer (ordered queue) ---------------------- */

typedef struct _TerminalShareFrameWriter TerminalShareFrameWriter;

TerminalShareFrameWriter *
terminal_share_frame_writer_new (GOutputStream *stream);
void
terminal_share_frame_writer_queue (TerminalShareFrameWriter *writer,
                                   const gchar *data,
                                   gsize len);
void
terminal_share_frame_writer_queue_text (TerminalShareFrameWriter *writer,
                                        const gchar *text);
void
terminal_share_frame_writer_free (TerminalShareFrameWriter *writer);

/* Encode one frame (length header + payload) into a newly allocated
 * buffer, for callers that build a frame synchronously. */
GBytes *
terminal_share_encode_frame (const gchar *data,
                             gsize len);

G_END_DECLS

#endif /* !TERMINAL_SHARE_PROTOCOL_H */
