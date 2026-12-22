# termshare: remote terminal session sharing (prototype)

Share a running termshare window inside another ordinary terminal
emulator, using only character cells and ANSI sequences. No new
process is spawned for the shared session, no shell is restarted, and
no PTY is touched: the server lives inside the termshare process,
reads VTE's visible grid, and feeds input bytes back through VTE.

## Host: turning sharing on and off

Sharing is off by default, and off again on every launch (it is not
persisted). In the host window, Terminal menu -> **Share Terminal**
toggles it for the whole termshare process.

- Off: no socket exists, and a client gets a clear "sharing is off"
  message instead of a connection error.
- On, no client: a 2px line appears directly above the tab bar,
  yellow (`#ffc107`).
- Client connected: the same line turns green (`#00c853`).
- Off again: the line hides, any attached client is sent `BYE
  Sharing stopped`, the socket file is removed, and the host's shells
  are untouched.

The socket is `$XDG_RUNTIME_DIR/termshare/share.sock`. The
directory is created (or tightened) to 0700 and the socket to 0600,
and the server also checks the peer's UID against its own, so only
the current user can connect even if the permissions were widened.
A stale socket from a crashed host is removed only after a connect
probe fails; a live server's socket is never unlinked.

## Client

```
termshare-client
termshare-client list
termshare-client attach [window-id]
```

`list` prints one line per window, as its tab titles joined with
` | `, with `*` on the active tab (for example, `1  vim: foo.c* |
shell`). The window title itself is not shown, except as a fallback
for a window with no tabs. With no arguments, or with `attach` and
no window id, the client prints the same numbered list, waits for
the user to pick a number, and attaches to that window. A bad number
or EOF exits without attaching. `attach <window-id>` still takes an
internal window id directly. The client renders the whole window:

```
 File  Edit  View  Terminal  Tabs  Help      (dim; menu mode below)
 ─────────────────────────────────────          (green while attached)
 tab1 | tab2* | tab3
 $ shared grid...
```

The toolbar is omitted in this prototype (its icons have no
character-cell form). Ctrl+] detaches; Ctrl+\ enters tab-jump
mode (indices `[1]`, `[2]`, … `[9]`, `[a]`, … on the tab bar, up
to 35 tabs; press the index to jump, Esc to cancel, any other key
cancels and is forwarded). In tab-jump mode the arrow keys (and
Home/End) instead move a highlighted selection among the tabs,
starting at the active tab and wrapping at both ends; Enter jumps
to the selected tab. The selected tab is kept visible when the
tab bar overflows. Everything else is forwarded verbatim
to the host tab, so arrows and Ctrl-C work as locally. Detaching
restores the caller's terminal via the alternate screen. While
attached the client disables autowrap (DECAWM, `ESC[?7l`, restored
on detach): a full-width bottom row writes the bottom-right cell,
and some terminals (Windows Terminal) scroll on that cell instead
of deferring the wrap, which shifted the content one line up under
the cursor.

Ctrl+\ again while in tab-jump mode enters menu mode: the client
fetches the host window's menu structure and navigates it modally
by keyboard — Left/Right switch top-level menu (Right also
descends into a submenu, Left ascends), Up/Down move within the
open menu skipping separators and disabled items, Enter descends
or activates the item on the host, index keys (`[1]`, `[2]`, …
counting selectable items only) choose directly, Esc ascends or
leaves, Ctrl+\ leaves, Ctrl+] still detaches. Unrecognised keys
are ignored, never forwarded. The submenu renders as an overlay
under the selected menu title, with check marks, mnemonic
underlines, and `>` on submenu items. Items that open dialogs
(Preferences, Set Title, About) open them on the host. The Share
Terminal toggle is shown disabled and cannot be activated
remotely; sharing stays host-controlled. Against an old server
without menu support, menu mode simply does not open and the
session stays attached.

## Size rule

The client needs 3 chrome rows (menu, indicator, tab bar) above the
grid. "Host maximum" is the host's maximum capacity: the grid the
monitor work area holds at the current char geometry (chrome
included), at least the current host grid. It is not a small
default window size -- a host started from a desktop launcher at
80x23 can grow on attach up to the remote size bounded by the
screen, and detach restores the original 80x23. A local resize
after the remote resize settles moves the ceiling to the host
user's size. On attach and on remote resize, per dimension:

- remote smaller: the host grid shrinks to fit
  (`min(host_max_cols, remote_cols)`,
  `min(host_max_rows, remote_rows - 3)`);
- remote bigger: that dimension keeps the host size, and the client
  fills the extra space (right of the grid, below the grid, menu
  row) with the host background colour, sent as the optional
  trailing `SYNC ... <bg-rrggbb>` field. Grid rows themselves are
  padded to the full grid width server-side, so blank/trailing
  cells paint the host background too. An old host without the
  field leaves the extra space in the remote terminal's own
  background, as before.

A maximized/fullscreen host window ignores grid resize requests
(the VTE resize-window handler drops them in that state), so when
a smaller remote needs the grid to shrink, the server unmaximizes
the host window first and re-applies the size until the grid
settles at the remote target: unmaximizing lands on the small
pre-maximize geometry first (for a window created then
maximized, the default 80x23), and that intermediate size is
part of the server-initiated sequence, not a local resize, so
it neither caps the remote ceiling nor cancels the restore.
Setting the VTE grid size alone does not move the window, so
the server explicitly resizes the window to the target pixel
geometry (clamping the window position, never the size, into
the monitor work area) and retries from window-state,
allocation and snapshot observations until the grid reaches
the target; each retry extends the settle deadline, hard-
capped, so a slow WM sequence cannot expire into a "local
resize" halfway.  `TERMSHARE_DEBUG=1` logs the computed
pixel size, window position/allocation, work area and each
retry outcome to `~/.cache/termshare/resize.log`. On
disconnect, the host grid is restored to its pre-attach size and
the window is re-maximized/re-fullscreened if the server
unmaximized it (maximize first, fullscreen last; only states
originally present), unless the host user resized locally
while the remote was attached (after the remote resize
settled), in which case their resize wins and no restore
happens. The restore state is recorded only the first time
the server unmaximizes for the remote. Maximizing or
fullscreening the host window while attached (including the
remote menu's Fullscreen item) does not stick: the remote
target wins while attached, the server undoes the state
change, and detach still returns to the original pre-attach
state. Unfullscreen landing maximized is unmaximized again,
and the window pixel size is derived incrementally from the
observed landing geometry, so landings a row off target
self-correct on retry. If the host
user enlarges the grid beyond the remote terminal while attached,
the client crops to its own size from the top: the bottom lines
(prompt and latest output) stay visible and the top lines scroll
off. That is a host-owner override, not a remote resize.

Some consoles report a pty size that lies about the visual area
(a web SSH console reported 80x23 in a much larger area, so the
host faithfully shrank to 80x20).  Before attaching, the client
asks the terminal itself (CSI 18t, answered
`CSI 8;rows;cols t` by xterm/xterm.js) and prints its local
console size with its source (`override`, `terminal`, or
`pty`), both reported sizes, and the size it will use.  The
terminal's answer wins over the pty size; no answer within
~150 ms falls back to the pty size, and keystrokes typed
during the query are replayed after attach.  The server
reports each window's host maximum capacity in the session list,
so the picker (and direct attach) shows the math before
attaching, e.g. local console 209x45, host max 190x49, grid will
be 190x42 -- the local size alone is not the grid size.  Whatever size is
determined and printed before attach is frozen as the session
size and is what `RESIZE` sends, sticky against later pty
size flips (the web console flips its pty to 80x23 during
attach, whether the printed size came from the terminal's
answer or from the pty alone).  SIGWINCH re-queries the
terminal, updating the session size only from a fresh answer
(the answer is stripped from input, never forwarded); no
answer keeps the session size.  Tradeoff: a genuine browser
resize follows only if the terminal answers the re-query;
with a non-answering terminal the size stays at the initial
printed size for the session, and `--size` is the manual
control.
`termshare-client --size COLSxROWS` (or
`TERMSHARE_SIZE=COLSxROWS`) overrides both for the `RESIZE`
sent to the host and the client's rendering dimensions.
Rendering beyond the real pty cells may wrap or clip in that
console; that is the user's choice.
`TERMSHARE_DEBUG=1` in the host environment logs the
resize/restore chain to `~/.cache/termshare/resize.log`; in the
client it prints each sent `RESIZE` to stderr.

## Protocol

See `terminal/terminal-share-protocol.h` for the full frame list.
In short: 4-byte big-endian length frames over the Unix socket.
Client sends `LIST`, `ATTACH <window-id>`, `INPUT <raw bytes>`,
`RESIZE <cols> <rows>` (total client size, chrome included),
`GOTO <n>` (1-based tab index from tab-jump mode; the server
validates it and silently ignores an out-of-range index),
`MENU` (request the attached window's menu structure),
`MENU-ACTIVATE <path>\t<label>` (activate a menu item; the server
revalidates path and label and silently does nothing on mismatch)
and `DETACH`. The server sends `WELCOME`, `LIST`, `SYNC` (full
grid + tab bar), `UPDATE` (only changed rows + cursor), `SIZE`,
`TABBAR`, `MENU` (the menu tree as `ITEM`/`SEP` lines with
dot-separated paths), `BUSY`, `ERROR` and `BYE`. One client at a time: a second connection
gets `BUSY` and is closed. Reconnecting is a fresh `ATTACH` plus a
full `SYNC`; disconnecting (EOF, DETACH, or sharing off) never
signals the host PTY.

## What this prototype does not do yet

- **No colour, bold, or other attributes in the shared grid.** On
  VTE >= 0.72 the public text-attributes array is deprecated and
  returns NULL, so the public VTE API only yields plain text. The
  client's own chrome (dim menu, green indicator, reverse-video
  active tab) does use ANSI colours, but the grid itself is plain.
  Colour for existing tabs needs a different capture path (see the
  Phase 4 research item in the plan); it is not a matter of adding
  an SGR pass to this code.
- **Cursor row** is derived from VTE's ATK text caret over the
  visible text, chunked into visual rows. The obvious conversion
  (absolute cursor row minus adjustment value) desyncs once the
  scrollback cap trims old lines and in the alternate screen,
  where the absolute row carries an arbitrary ring-buffer base;
  clamping it put the remote cursor on the bottom row (below a
  TUI input row, or far below a shell prompt). When the host view
  is scrolled up, the server sends cursor-row == rows and the
  client hides the cursor instead of clamping it into view.
- **Build status:** `termshare-client` plus the shared protocol code
  compile cleanly with `-Wall -Wextra` and were tested against a
  mock server (list, attach, SYNC, row UPDATE, RESIZE, Ctrl+]
  detach). The host side (`termshare` itself, GTK/VTE) could
  not be built in the development VM used for this prototype, which
  has no GTK/VTE development packages, so the server, screen
  snapshot, window indicator and toggle have been code-reviewed
  but not compiled or run end to end. That is the first thing to
  verify on a machine with the termshare build dependencies.
- Tab bars longer than the grid width, and grid rows containing
  very wide characters, may wrap in the remote terminal; both are
  accepted prototype limitations.
- Mouse forwarding, scrollback, and remote tab switching are not
  implemented. Host tab switches are followed (the remote shows
  the new active tab), but the remote cannot switch tabs itself.
