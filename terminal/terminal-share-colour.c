/*-
 * Copyright (c) 2026 James Ding
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or (at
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
 * See terminal-share-colour.h for the backend contract.  This file
 * is the only place that knows about VTE colour APIs, HTML, or
 * VteCharAttributes.  The server and the protocol never see them.
 *
 * Two rules that must not be broken by future edits:
 *
 *  1. NEVER call vte_terminal_get_text_range_format() or
 *     vte_terminal_get_text_format() directly, and NEVER use the
 *     VteFormat enum from the headers.  Both the functions and the
 *     enum exist only in VTE >= 0.72, so the Jammy headers (0.68)
 *     do not declare them and the Jammy library does not provide
 *     them.  Direct use would either fail to compile on Jammy or,
 *     worse, make a Noble-built binary fail to load on Jammy with
 *     an undefined symbol.  All access is through the dlsym
 *     function pointers below, with the format passed as a plain
 *     int: 1 = TEXT, 2 = HTML, matching the VteFormat enum
 *     values (VTE_FORMAT_TEXT = 1, VTE_FORMAT_HTML = 2).  The enum
 *     does NOT start at 0: passing 1 for HTML silently returns plain
 *     text, which is exactly how this bug first presented (all runs
 *     default, text correct, no colours).
 *
 *  2. NEVER use a compile-time VTE version check to pick a backend.
 *     The probe in this file runs at runtime, once, and caches its
 *     result.  A binary built on Noble runs on Jammy with an older
 *     library, so a compile-time answer would be wrong there.
 */

#define _GNU_SOURCE

#include "terminal-share-colour.h"

#include <dlfcn.h>
#include <string.h>

/* VteFormat values, as plain ints (see rule 1 above). */
#define TERMSHARE_VTE_FORMAT_TEXT 1
#define TERMSHARE_VTE_FORMAT_HTML 2

typedef char *(*GetTextFormatFn) (VteTerminal *, int);
typedef char *(*GetTextRangeFormatFn) (VteTerminal *, int,
                                       glong, glong, glong, glong,
                                       gsize *);

typedef enum
{
  TERMSHARE_COLOUR_BACKEND_UNKNOWN,
  TERMSHARE_COLOUR_BACKEND_HTML,
  TERMSHARE_COLOUR_BACKEND_ATTRIBUTES,
  TERMSHARE_COLOUR_BACKEND_PLAIN,
} TermshareColourBackend;

static gboolean colour_probed = FALSE;
static TermshareColourBackend colour_backend = TERMSHARE_COLOUR_BACKEND_UNKNOWN;
static GetTextFormatFn colour_get_text_format = NULL;
static GetTextRangeFormatFn colour_get_text_range_format = NULL;

const gchar *
terminal_share_colour_backend_name (void)
{
  if (!colour_probed)
    return "unknown";
  switch (colour_backend)
    {
    case TERMSHARE_COLOUR_BACKEND_HTML:
      return "html";
    case TERMSHARE_COLOUR_BACKEND_ATTRIBUTES:
      return "attributes";
    case TERMSHARE_COLOUR_BACKEND_PLAIN:
      return "plain";
    default:
      return "unknown";
    }
}

static void
colour_probe (void)
{
  void *sym;
  void *handle;

  if (colour_probed)
    return;
  colour_probed = TRUE;

  /* RTLD_DEFAULT first: the VTE library is already loaded, because
   * the host window owns a VteTerminal widget. */
  sym = dlsym (RTLD_DEFAULT, "vte_terminal_get_text_range_format");
  if (sym != NULL)
    {
      colour_get_text_range_format = (GetTextRangeFormatFn) sym;
      sym = dlsym (RTLD_DEFAULT, "vte_terminal_get_text_format");
      if (sym != NULL)
        colour_get_text_format = (GetTextFormatFn) sym;
      colour_backend = TERMSHARE_COLOUR_BACKEND_HTML;
      return;
    }

  /* Fallback: open the library by soname and look the symbol up
   * there.  On Jammy this dlopen succeeds (same soname) but the
   * dlsym fails, which is exactly the detection we want. */
  handle = dlopen ("libvte-2.91.so.0", RTLD_NOW | RTLD_GLOBAL);
  if (handle != NULL)
    {
      sym = dlsym (handle, "vte_terminal_get_text_range_format");
      if (sym != NULL)
        {
          colour_get_text_range_format = (GetTextRangeFormatFn) sym;
          sym = dlsym (handle, "vte_terminal_get_text_format");
          if (sym != NULL)
            colour_get_text_format = (GetTextFormatFn) sym;
          colour_backend = TERMSHARE_COLOUR_BACKEND_HTML;
          /* Keep the handle open for the process lifetime: the
           * function pointers above point into it. */
          return;
        }
      dlclose (handle);
    }

  colour_backend = TERMSHARE_COLOUR_BACKEND_ATTRIBUTES;
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static gint
colour_char_width (gunichar ch)
{
  if (ch == 0)
    return 0;
  /* Zero-width codepoints occupy no cell of their own in VTE:
   * combining marks, joiners, variation selectors.  Counting
   * them as 1 misaligns the wrapped-line chunking in
   * colour_plain_lines() and shifts every following segment,
   * which then fails the attributes backend's text check. */
  if (g_unichar_combining_class (ch) != 0
      || ch == 0x200C /* ZWNJ */ || ch == 0x200D /* ZWJ */
      || (ch >= 0xFE00 && ch <= 0xFE0F) /* variation selectors */
      || (ch >= 0xE0100 && ch <= 0xE01EF))
    return 0;
  return g_unichar_iswide (ch) ? 2 : 1;
}

glong
terminal_share_cursor_visible_row (VteTerminal *terminal,
                                   glong cols,
                                   glong rows,
                                   glong fallback_row)
{
  AtkObject *accessible;
  gchar *text;
  gint caret;
  const gchar *p;
  glong row = 0, col = 0, chars = 0, text_chars = 0;

  if (terminal == NULL || cols < 1 || rows < 1)
    return fallback_row;
  accessible = gtk_widget_get_accessible (GTK_WIDGET (terminal));
  if (accessible == NULL || !ATK_IS_TEXT (accessible))
    return fallback_row;
  text = atk_text_get_text (ATK_TEXT (accessible), 0, -1);
  caret = atk_text_get_caret_offset (ATK_TEXT (accessible));
  if (text == NULL || caret < 0)
    {
      g_free (text);
      return fallback_row;
    }

  /* Walk the visible text up to the caret (a character offset),
   * simulating visual rows: a character that would straddle the
   * right edge starts the next row, a newline ends the row.
   * Pending wrap needs no special case: the caret sits after the
   * last typed character, and a full row of cols cells leaves
   * col == cols on the same row until another character or a
   * newline actually wraps. */
  p = text;
  while (*p != '\0')
    {
      gunichar ch = g_utf8_get_char (p);
      gint w;
      if (chars < caret)
        {
          if (ch == '\n')
            {
              row++;
              col = 0;
            }
          else if (ch != '\r')
            {
              w = colour_char_width (ch);
              if (w > 0 && col + w > cols)
                {
                  row++;
                  col = 0;
                }
              col += w;
            }
        }
      p = g_utf8_next_char (p);
      chars++;
      text_chars++;
    }
  g_free (text);

  /* Cursor below the visible view (host scrolled up): the caret
   * sits at the very end of the visible text, which alone would
   * derive the bottom row -- the old clamp bug in miniature.
   * The adjustment distinguishes it: the view is not at the
   * bottom (value < upper - page) yet the caret has no visible
   * text after it.  A cursor genuinely in the view while
   * scrolled up has text after the caret and keeps its row; a
   * cursor at the bottom prompt has the view at the bottom.
   * Report rows, which the client already treats as hidden. */
  if (caret >= text_chars)
    {
      GtkAdjustment *adjustment =
        gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (terminal));
      if (adjustment != NULL
          && gtk_adjustment_get_value (adjustment)
               < gtk_adjustment_get_upper (adjustment)
                   - gtk_adjustment_get_page_size (adjustment) - 0.5)
        return rows;
    }
  if (row > rows)
    row = rows;
  return row;
}

static gboolean
colour_attr_equal (const TerminalShareColourRun *a,
                   const TerminalShareColourRun *b)
{
  return a->fg_set == b->fg_set && a->bg_set == b->bg_set
      && a->fg_r == b->fg_r && a->fg_g == b->fg_g && a->fg_b == b->fg_b
      && a->bg_r == b->bg_r && a->bg_g == b->bg_g && a->bg_b == b->bg_b
      && a->bold == b->bold && a->italic == b->italic
      && a->underline == b->underline
      && a->strikethrough == b->strikethrough
      && a->reverse == b->reverse && a->dim == b->dim;
}

static void
colour_run_from_state (TerminalShareColourRun *run,
                       glong start_col,
                       glong end_col,
                       const TerminalShareColourRun *state)
{
  *run = *state;
  run->start_col = start_col;
  run->end_col = end_col;
}

static gboolean
colour_parse_hex (const gchar *s, guint8 *r, guint8 *g, guint8 *b)
{
  unsigned int ri, gi, bi;
  if (s == NULL || s[0] != '#')
    return FALSE;
  if (strlen (s) == 7
      && sscanf (s + 1, "%02x%02x%02x", &ri, &gi, &bi) == 3)
    {
      *r = (guint8) ri;
      *g = (guint8) gi;
      *b = (guint8) bi;
      return TRUE;
    }
  if (strlen (s) == 4
      && sscanf (s + 1, "%01x%01x%01x", &ri, &gi, &bi) == 3)
    {
      /* #RGB expands to #RRGGBB by duplicating each nibble. */
      *r = (guint8) (ri * 17);
      *g = (guint8) (gi * 17);
      *b = (guint8) (bi * 17);
      return TRUE;
    }
  return FALSE;
}

/* Parse one "key: value" pair from a style="..." attribute.  Returns
 * TRUE if it recognised (and applied) the pair. */
static gboolean
colour_apply_style_pair (TerminalShareColourRun *state,
                         const gchar *key, const gchar *value)
{
  gchar *k, *v;
  gboolean handled = FALSE;

  k = g_strstrip (g_ascii_strdown (key, -1));
  v = g_strstrip (g_strdup (value));
  if (g_strcmp0 (k, "color") == 0)
    {
      guint8 r, g, b;
      if (colour_parse_hex (v, &r, &g, &b))
        {
          state->fg_set = TRUE;
          state->fg_r = r;
          state->fg_g = g;
          state->fg_b = b;
          handled = TRUE;
        }
    }
  else if (g_strcmp0 (k, "background-color") == 0)
    {
      guint8 r, g, b;
      if (colour_parse_hex (v, &r, &g, &b))
        {
          state->bg_set = TRUE;
          state->bg_r = r;
          state->bg_g = g;
          state->bg_b = b;
          handled = TRUE;
        }
    }
  else if (g_strcmp0 (k, "text-decoration") == 0)
    {
      if (strstr (v, "line-through") != NULL)
        {
          state->strikethrough = TRUE;
          handled = TRUE;
        }
      else if (strstr (v, "underline") != NULL)
        {
          state->underline = TRUE;
          handled = TRUE;
        }
    }
  g_free (k);
  g_free (v);
  return handled;
}

static void
colour_apply_style (TerminalShareColourRun *state, const gchar *style)
{
  gchar **pairs;
  gint i;

  if (style == NULL)
    return;
  pairs = g_strsplit (style, ";", -1);
  for (i = 0; pairs[i] != NULL; i++)
    {
      gchar *colon = strchr (pairs[i], ':');
      if (colon != NULL)
        {
          *colon = '\0';
          colour_apply_style_pair (state, pairs[i], colon + 1);
        }
    }
  g_strfreev (pairs);
}

/* Extract attr="value" from a tag body (tag body without < >).
 * Returns a newly allocated value, or NULL. */
static gchar *
colour_tag_attr (const gchar *tag, const gchar *name)
{
  const gchar *p = tag;
  gsize name_len = strlen (name);

  while ((p = strstr (p, name)) != NULL)
    {
      const gchar *after = p + name_len;
      /* The name must be a whole attribute name, followed by
       * optional spaces and '='. */
      while (*after == ' ' || *after == '\t')
        after++;
      if (*after != '=')
        {
          p += name_len;
          continue;
        }
      after++;
      while (*after == ' ' || *after == '\t')
        after++;
      if (*after == '"' || *after == '\'')
        {
          gchar quote = *after;
          const gchar *end = strchr (after + 1, quote);
          if (end != NULL)
            return g_strndup (after + 1, end - (after + 1));
          return NULL;
        }
      else
        {
          const gchar *end = after;
          while (*end != '\0' && *end != ' ' && *end != '\t')
            end++;
          return g_strndup (after, end - after);
        }
    }
  return NULL;
}

/* ------------------------------------------------------------------ */
/* HTML parser: one row                                               */
/* ------------------------------------------------------------------ */

typedef struct
{
  gchar *tag; /* lower-case tag name, without '/' */
  TerminalShareColourRun state;
} HtmlFrame;

typedef struct
{
  gunichar ch;
  TerminalShareColourRun state;
} HtmlCell;

/* Decode one HTML entity starting at *p (which points at '&').
 * On success, returns the decoded codepoint and sets *consumed to
 * the number of bytes consumed (including '&' and ';').  On
 * failure, returns 0 and *consumed = 0 (caller copies '&' literally). */
static gunichar
colour_decode_entity (const gchar *p, gsize *consumed)
{
  const gchar *semi;
  gchar *body;
  gunichar ch = 0;

  *consumed = 0;
  semi = strchr (p, ';');
  if (semi == NULL || semi - p > 12)
    return 0;
  body = g_strndup (p + 1, semi - (p + 1));
  if (g_strcmp0 (body, "amp") == 0)
    ch = '&';
  else if (g_strcmp0 (body, "lt") == 0)
    ch = '<';
  else if (g_strcmp0 (body, "gt") == 0)
    ch = '>';
  else if (g_strcmp0 (body, "quot") == 0)
    ch = '"';
  else if (g_strcmp0 (body, "apos") == 0)
    ch = '\'';
  else if (g_strcmp0 (body, "nbsp") == 0)
    ch = ' ';
  else if (body[0] == '#')
    {
      unsigned long v;
      if (body[1] == 'x' || body[1] == 'X')
        v = strtoul (body + 2, NULL, 16);
      else
        v = strtoul (body + 1, NULL, 10);
      if (v > 0 && v < 0x110000 && !(v >= 0xD800 && v <= 0xDFFF))
        ch = (gunichar) v;
    }
  g_free (body);
  if (ch != 0)
    *consumed = (semi - p) + 1;
  return ch;
}

static void
colour_html_frame_apply_open (TerminalShareColourRun *state,
                              const gchar *tag,
                              const gchar *tag_body)
{
  gchar *colour;
  gchar *style;

  if (g_strcmp0 (tag, "font") == 0)
    {
      colour = colour_tag_attr (tag_body, "color");
      if (colour != NULL)
        {
          guint8 r, g, b;
          if (colour_parse_hex (colour, &r, &g, &b))
            {
              state->fg_set = TRUE;
              state->fg_r = r;
              state->fg_g = g;
              state->fg_b = b;
            }
          g_free (colour);
        }
    }
  else if (g_strcmp0 (tag, "span") == 0)
    {
      style = colour_tag_attr (tag_body, "style");
      if (style != NULL)
        {
          colour_apply_style (state, style);
          g_free (style);
        }
    }
  else if (g_strcmp0 (tag, "b") == 0 || g_strcmp0 (tag, "strong") == 0)
    {
      state->bold = TRUE;
    }
  else if (g_strcmp0 (tag, "i") == 0 || g_strcmp0 (tag, "em") == 0)
    {
      state->italic = TRUE;
    }
  else if (g_strcmp0 (tag, "u") == 0)
    {
      state->underline = TRUE;
      style = colour_tag_attr (tag_body, "style");
      if (style != NULL)
        colour_apply_style (state, style);
      g_free (style);
    }
  else if (g_strcmp0 (tag, "s") == 0 || g_strcmp0 (tag, "strike") == 0
           || g_strcmp0 (tag, "del") == 0)
    {
      state->strikethrough = TRUE;
    }
  /* <a>, <pre> and anything else: no attribute change, text kept. */
}

gboolean
terminal_share_colour_parse_html_row (const gchar *html,
                                      gchar **text_out,
                                      TerminalShareColourRun **runs_out,
                                      gsize *n_runs_out)
{
  GArray *cells; /* HtmlCell */
  GArray *frames; /* HtmlFrame */
  GString *text;
  GArray *runs; /* TerminalShareColourRun */
  const gchar *p;
  glong col = 0;
  gsize i;

  g_return_val_if_fail (html != NULL, FALSE);
  g_return_val_if_fail (text_out != NULL, FALSE);
  g_return_val_if_fail (runs_out != NULL, FALSE);
  g_return_val_if_fail (n_runs_out != NULL, FALSE);

  cells = g_array_new (FALSE, FALSE, sizeof (HtmlCell));
  frames = g_array_new (FALSE, FALSE, sizeof (HtmlFrame));
  /* Base frame: default attributes, tag "". */
  {
    HtmlFrame base;
    memset (&base, 0, sizeof (base));
    base.tag = g_strdup ("");
    g_array_append_val (frames, base);
  }

  p = html;
  while (*p != '\0')
    {
      if (*p == '<')
        {
          const gchar *gt = strchr (p, '>');
          gchar *body, *tag_name, *space;
          gboolean closing = FALSE;
          if (gt == NULL)
            break; /* unterminated tag: stop, keep what we have */
          body = g_strndup (p + 1, gt - (p + 1));
          g_strstrip (body);
          if (body[0] == '/')
            closing = TRUE;
          tag_name = g_strdup (closing ? body + 1 : body);
          space = strchr (tag_name, ' ');
          if (space != NULL)
            *space = '\0';
          if (tag_name[0] != '\0')
            {
              gchar *lower = g_ascii_strdown (tag_name, -1);
              if (closing)
                {
                  /* Pop up to and including the matching frame.
                   * Never pop the base frame. */
                  gint j;
                  for (j = (gint) frames->len - 1; j > 0; j--)
                    {
                      HtmlFrame *f = &g_array_index (frames, HtmlFrame, j);
                      if (g_strcmp0 (f->tag, lower) == 0)
                        {
                          gint k;
                          for (k = (gint) frames->len - 1; k >= j; k--)
                            {
                              HtmlFrame *d = &g_array_index (frames, HtmlFrame, k);
                              g_free (d->tag);
                            }
                          g_array_set_size (frames, j);
                          break;
                        }
                    }
                }
              else
                {
                  HtmlFrame top = g_array_index (frames, HtmlFrame, frames->len - 1);
                  HtmlFrame nf;
                  nf.tag = g_strdup (lower);
                  nf.state = top.state;
                  colour_html_frame_apply_open (&nf.state, lower, body);
                  g_array_append_val (frames, nf);
                }
              g_free (lower);
            }
          g_free (tag_name);
          g_free (body);
          p = gt + 1;
        }
      else if (*p == '&')
        {
          gsize consumed = 0;
          gunichar ch = colour_decode_entity (p, &consumed);
          if (consumed > 0 && ch != 0)
            {
              HtmlFrame *top = &g_array_index (frames, HtmlFrame, frames->len - 1);
              HtmlCell cell;
              cell.ch = ch;
              cell.state = top->state;
              g_array_append_val (cells, cell);
              p += consumed;
            }
          else
            {
              HtmlFrame *top = &g_array_index (frames, HtmlFrame, frames->len - 1);
              HtmlCell cell;
              cell.ch = '&';
              cell.state = top->state;
              g_array_append_val (cells, cell);
              p++;
            }
        }
      else if (*p == '\n' || *p == '\r')
        {
          /* Row separator in full HTML: a single-row parse stops
           * here; trailing newlines are not content. */
          break;
        }
      else
        {
          gunichar ch = g_utf8_get_char (p);
          const gchar *next = g_utf8_next_char (p);
          HtmlFrame *top = &g_array_index (frames, HtmlFrame, frames->len - 1);
          HtmlCell cell;
          cell.ch = ch;
          cell.state = top->state;
          g_array_append_val (cells, cell);
          p = next;
        }
    }

  /* Build text + runs from cells. */
  text = g_string_new ("");
  runs = g_array_new (FALSE, FALSE, sizeof (TerminalShareColourRun));
  for (i = 0; i < cells->len; i++)
    {
      HtmlCell *cell = &g_array_index (cells, HtmlCell, i);
      gint w = colour_char_width (cell->ch);
      gchar buf[8];
      gint blen;
      if (runs->len > 0)
        {
          TerminalShareColourRun *last = &g_array_index (runs, TerminalShareColourRun, runs->len - 1);
          if (last->end_col == col
              && colour_attr_equal ((const TerminalShareColourRun *) last,
                                    &cell->state))
            {
              last->end_col = col + w;
            }
          else
            {
              TerminalShareColourRun run;
              colour_run_from_state (&run, col, col + w, &cell->state);
              g_array_append_val (runs, run);
            }
        }
      else
        {
          TerminalShareColourRun run;
          colour_run_from_state (&run, col, col + w, &cell->state);
          g_array_append_val (runs, run);
        }
      blen = g_unichar_to_utf8 (cell->ch, buf);
      g_string_append_len (text, buf, blen);
      col += w;
    }

  /* Free frames (tags only). */
  {
    gsize j;
    for (j = 0; j < frames->len; j++)
      g_free (g_array_index (frames, HtmlFrame, j).tag);
  }
  g_array_free (frames, TRUE);
  g_array_free (cells, TRUE);

  *text_out = g_string_free (text, FALSE);
  *n_runs_out = runs->len;
  *runs_out = (TerminalShareColourRun *) g_array_free (runs, FALSE);
  return TRUE;
}

/* ------------------------------------------------------------------ */
/* Plain text (authoritative text for every backend)                   */
/* ------------------------------------------------------------------ */

static gchar **
colour_plain_lines (VteTerminal *terminal, glong cols, glong rows)
{
  gchar *text;
  gchar **split;
  gchar **lines;
  GArray *segments; /* gchar *, visual-row segments */
  glong i;

  text = vte_terminal_get_text_include_trailing_spaces (terminal,
                                                          NULL, NULL,
                                                          NULL);
  split = (text != NULL) ? g_strsplit (text, "\n", -1) : NULL;

  /* The plain text API joins soft-wrapped lines: a 100-cell line
   * on a 40-column grid comes back as ONE 100-cell line, not as
   * the 3 visual rows it occupies (verified in CI on VTE 0.68 and
   * 0.76).  Taking split[i] as visual row i therefore misaligns
   * every row below a wrapped line, and the attributes backend's
   * text check then mismatched on row after row -- under `find`
   * output with a large scrollback that fed an unbounded alt-
   * screen scan that segfaulted the host (2026-12-17).  Chunk
   * each joined line back into visual-row segments of at most
   * cols cells; a wide character that would straddle the edge
   * starts the next segment (the visual row's last cell is blank,
   * and trailing blanks are ignored by every consumer). */
  segments = g_array_new (FALSE, FALSE, sizeof (gchar *));
  if (split != NULL)
    {
      glong s;
      for (s = 0; split[s] != NULL; s++)
        {
          const gchar *line = split[s];
          gsize len = strlen (line);
          const gchar *seg_start;
          const gchar *p;
          glong seg_cells = 0;
          gboolean any = FALSE;

          if (len > 0 && line[len - 1] == '\r')
            len--;
          seg_start = line;
          p = line;
          while (p < line + (gssize) len)
            {
              gunichar ch = g_utf8_get_char (p);
              gint w = colour_char_width (ch);
              if (seg_cells > 0 && seg_cells + w > cols)
                {
                  gchar *seg = g_strndup (seg_start, p - seg_start);
                  g_array_append_val (segments, seg);
                  seg_start = p;
                  seg_cells = 0;
                  any = TRUE;
                }
              seg_cells += w;
              p = g_utf8_next_char (p);
            }
          {
            gchar *seg = g_strndup (seg_start,
                                    (line + len) - seg_start);
            g_array_append_val (segments, seg);
            any = TRUE;
          }
          (void) any;
        }
    }

  lines = g_new0 (gchar *, rows);
  for (i = 0; i < rows; i++)
    {
      if (i < (glong) segments->len)
        lines[i] = g_array_index (segments, gchar *, i);
      else
        lines[i] = g_strdup ("");
    }
  for (i = rows; i < (glong) segments->len; i++)
    g_free (g_array_index (segments, gchar *, i));
  g_array_free (segments, TRUE);
  g_strfreev (split);
  g_free (text);
  return lines;
}


/* Does html_text agree with plain_text as a prefix (in codepoints),
 * allowing html_text to be shorter only because of trimmed trailing
 * spaces?  Returns TRUE if every codepoint of html_text matches the
 * corresponding codepoint of plain_text, and any remaining plain
 * text is all spaces. */
static gboolean
colour_text_prefix_matches (const gchar *html_text, const gchar *plain_text)
{
  const gchar *h = html_text;
  const gchar *p = plain_text;
  while (*h != '\0')
    {
      gunichar hc = g_utf8_get_char (h);
      gunichar pc;
      if (*p == '\0')
        return FALSE;
      pc = g_utf8_get_char (p);
      if (hc != pc)
        return FALSE;
      h = g_utf8_next_char (h);
      p = g_utf8_next_char (p);
    }
  while (*p != '\0')
    {
      gunichar pc = g_utf8_get_char (p);
      if (pc != ' ')
        return FALSE;
      p = g_utf8_next_char (p);
    }
  return TRUE;
}

static TerminalShareColourRun *
colour_default_runs (glong cols, gsize *n_runs_out)
{
  TerminalShareColourRun *runs = g_new0 (TerminalShareColourRun, 1);
  runs[0].start_col = 0;
  runs[0].end_col = cols;
  *n_runs_out = 1;
  return runs;
}

/* ------------------------------------------------------------------ */
/* HTML backend                                                        */
/* ------------------------------------------------------------------ */

/* Parse one row's HTML fragment and, if its text agrees with the
 * plain line, return its runs.  Otherwise return NULL (caller uses
 * a default run for that row). */
static TerminalShareColourRun *
colour_html_row_runs (const gchar *html_fragment,
                      const gchar *plain_line,
                      gsize *n_runs_out)
{
  gchar *html_text = NULL;
  TerminalShareColourRun *runs = NULL;
  gsize n_runs = 0;

  if (html_fragment == NULL)
    return NULL;
  if (!terminal_share_colour_parse_html_row (html_fragment, &html_text,
                                             &runs, &n_runs))
    {
      g_free (html_text);
      return NULL;
    }
  if (!colour_text_prefix_matches (html_text, plain_line))
    {
      g_free (html_text);
      g_free (runs);
      return NULL;
    }
  g_free (html_text);
  *n_runs_out = n_runs;
  return runs;
}

/* Split a full <pre> HTML document into row fragments.  The caller
 * frees the returned array and each fragment with g_free.  The
 * number of fragments is *n_rows_out (may be less than requested
 * rows if VTE returned fewer lines). */
static gchar **
colour_split_full_html (const gchar *full_html, glong *n_rows_out)
{
  const gchar *start, *end;
  gchar *body;
  gchar **rows;
  glong n = 0;

  *n_rows_out = 0;
  if (full_html == NULL)
    return NULL;
  start = strstr (full_html, "<pre>");
  if (start != NULL)
    start += 5;
  else
    start = full_html;
  end = strstr (start, "</pre>");
  if (end != NULL)
    body = g_strndup (start, end - start);
  else
    body = g_strdup (start);
  /* A trailing newline after the last row is a separator, not a
   * row: strip exactly the final newline(s) so we do not invent an
   * extra empty row.  Interior empty rows are preserved by split. */
  {
    gsize len = strlen (body);
    while (len > 0 && (body[len - 1] == '\n' || body[len - 1] == '\r'))
      body[--len] = '\0';
  }
  if (body[0] == '\0')
    {
      g_free (body);
      return NULL;
    }
  rows = g_strsplit (body, "\n", -1);
  g_free (body);
  while (rows[n] != NULL)
    n++;
  *n_rows_out = n;
  return rows;
}


/* Normalize a row text for comparison: tabs expand to spaces up
 * to the next multiple-of-8 column (the plain-text API and
 * get_text_range do not agree on whether a tab cell comes back
 * as '\t' or as spaces), NBSP becomes a plain space, and
 * trailing whitespace is dropped. */
static gchar *
colour_normalize_row_text (const gchar *text)
{
  GString *out = g_string_new ("");
  const gchar *p = text;
  glong col = 0;
  gsize len;

  while (*p != '\0')
    {
      gunichar ch = g_utf8_get_char (p);
      const gchar *next = g_utf8_next_char (p);
      if (ch == '\t')
        {
          glong spaces = 8 - (col % 8);
          glong s;
          for (s = 0; s < spaces; s++)
            g_string_append_c (out, ' ');
          col += spaces;
        }
      else if (ch == '\r' || ch == '\n')
        break;
      else if (ch == 0x00A0)
        {
          g_string_append_c (out, ' ');
          col += 1;
        }
      else
        {
          g_string_append_len (out, p, next - p);
          col += colour_char_width (ch);
        }
      p = next;
    }
  len = out->len;
  while (len > 0 && out->str[len - 1] == ' ')
    out->str[--len] = '\0';
  g_string_set_size (out, len);
  return g_string_free (out, FALSE);
}

/* Does range_text (as returned by get_text_range, possibly with a
 * trailing newline) describe the same row as plain_line?  Compared
 * after normalization (tabs, NBSP, trailing whitespace); any other
 * difference means a different row. */
static gboolean
colour_range_text_matches (const gchar *range_text,
                           const gchar *plain_line)
{
  gchar *r, *pl;
  gboolean ok;
  if (range_text == NULL || plain_line == NULL)
    return FALSE;
  r = colour_normalize_row_text (range_text);
  pl = colour_normalize_row_text (plain_line);
  ok = (g_strcmp0 (r, pl) == 0);
  g_free (r);
  g_free (pl);
  return ok;
}

static gboolean
colour_html_snapshot (VteTerminal *terminal,
                      glong first_visible,
                      glong cols,
                      glong rows,
                      TerminalShareColourRow *out_rows)
{
  gchar **full_fragments = NULL;
  glong n_fragments = 0;
  glong i;
  gboolean used_full = FALSE;

  if (colour_get_text_format != NULL)
    {
      gchar *full = colour_get_text_format (terminal,
                                            TERMSHARE_VTE_FORMAT_HTML);
      if (full != NULL)
        {
          full_fragments = colour_split_full_html (full, &n_fragments);
          if (full_fragments != NULL)
            used_full = TRUE;
          g_free (full);
        }
    }

  for (i = 0; i < rows; i++)
    {
      TerminalShareColourRun *runs = NULL;
      gsize n_runs = 0;
      gboolean ok = FALSE;

      if (used_full && i < n_fragments)
        {
          runs = colour_html_row_runs (full_fragments[i], out_rows[i].text,
                                       &n_runs);
          ok = (runs != NULL);
        }
      if (!ok && colour_get_text_range_format != NULL)
        {
          /* Per-row HTML, absolute row, with an end-column fallback:
           * try cols-1 first (inclusive last column); if the
           * decoded text does not match the plain line, retry with
           * cols (exclusive end).  Only one of the two can be right
           * for a full-width row, and the text check tells us which. */
          glong abs_row = first_visible + i;
          gchar *h = colour_get_text_range_format (terminal,
                                                   TERMSHARE_VTE_FORMAT_HTML,
                                                   abs_row, 0, abs_row,
                                                   cols - 1, NULL);
          if (h != NULL)
            {
              runs = colour_html_row_runs (h, out_rows[i].text, &n_runs);
              g_free (h);
              ok = (runs != NULL);
            }
          if (!ok)
            {
              h = colour_get_text_range_format (terminal,
                                                TERMSHARE_VTE_FORMAT_HTML,
                                                abs_row, 0, abs_row,
                                                cols, NULL);
              if (h != NULL)
                {
                  runs = colour_html_row_runs (h, out_rows[i].text, &n_runs);
                  g_free (h);
                  ok = (runs != NULL);
                }
            }
          /* Alt screen: the scrollback offset does not apply there,
           * so first_visible + i can point at the wrong row.  Retry
           * with the visible row number; the text check in
           * colour_html_row_runs tells the two cases apart. */
          if (!ok && first_visible != 0)
            {
              glong vis_row = i;
              gchar *h = colour_get_text_range_format (terminal,
                                                       TERMSHARE_VTE_FORMAT_HTML,
                                                       vis_row, 0, vis_row,
                                                       cols, NULL);
              if (h != NULL)
                {
                  runs = colour_html_row_runs (h, out_rows[i].text, &n_runs);
                  g_free (h);
                  ok = (runs != NULL);
                }
            }
        }
      if (!ok)
        runs = colour_default_runs (cols, &n_runs);
      out_rows[i].runs = runs;
      out_rows[i].n_runs = n_runs;
    }

  if (full_fragments != NULL)
    g_strfreev (full_fragments);
  return TRUE;
}

/* ------------------------------------------------------------------ */
/* Attributes backend (VTE < 0.72)                                     */
/* ------------------------------------------------------------------ */

/* Alt screen on VTE 0.68: get_text_range does NOT see the alt
 * screen at first_visible + i (that returned empty text in the CI
 * test, even though the visible-only text API returned the alt
 * row).  A row scan found the alt row at absolute row 23 for
 * visible row 11 in that test (base 12, the row count), so the
 * alt screen lives at some other absolute base that depends on
 * VTE internals, not on first_visible.
 *
 * The base is therefore discovered ONCE per snapshot, by probing:
 * first_visible first (normal screen, the overwhelmingly common
 * case, one fetch), then a cached alt base, then a bounded
 * candidate window.  Work is O(rows) candidates regardless of
 * scrollback size, and get_text_range is never called with a row
 * beyond first_visible + 3*rows.
 *
 * This replaces a per-row scan from row 0 to
 * first_visible + rows*4 + 200 that ran on EVERY mismatching row:
 * under `find` output (wrapped long paths misaligning the plain
 * lines, large scrollback) that was a scan storm ending in calls
 * hundreds of rows past the end of the scrollback, which
 * segfaulted the host on VTE 0.68 (and the same flood segfaulted
 * the HTML backend through the plain-line misalignment alone).
 * Reproduced in CI 2026-12-17 on ubuntu-22.04 and ubuntu-24.04.
 * If no base validates, fall back to first_visible and let the
 * per-row text check decide row by row: validation failure must
 * never strip colour from the whole screen. */

/* Cached alt base for one terminal, validated by probe on every
 * snapshot that uses it, cleared when the terminal dies. */
static VteTerminal *colour_alt_cache_term = NULL;
static glong colour_alt_cache_base = -1;

static void
colour_alt_cache_clear (gpointer data, GObject *where_the_object_was)
{
  (void) data;
  (void) where_the_object_was;
  colour_alt_cache_term = NULL;
  colour_alt_cache_base = -1;
}

static void
colour_alt_cache_store (VteTerminal *terminal, glong base)
{
  if (colour_alt_cache_term != terminal)
    {
      if (colour_alt_cache_term != NULL)
        g_object_weak_unref (G_OBJECT (colour_alt_cache_term),
                             colour_alt_cache_clear, NULL);
      colour_alt_cache_term = terminal;
      g_object_weak_ref (G_OBJECT (terminal),
                         colour_alt_cache_clear, NULL);
    }
  colour_alt_cache_base = base;
}

static gboolean
colour_plain_row_nonempty (const gchar *text)
{
  const gchar *q = text;
  while (q != NULL && *q != '\0')
    {
      if (*q != ' ' && *q != '\t')
        return TRUE;
      q++;
    }
  return FALSE;
}

/* Does absolute row abs_row hold the plain line?  One fetch. */
static gboolean
colour_range_row_matches (VteTerminal *terminal, glong abs_row,
                          glong cols, const gchar *plain_line)
{
  gchar *text = vte_terminal_get_text_range (terminal, abs_row, 0,
                                             abs_row, cols,
                                             NULL, NULL, NULL);
  gboolean ok = colour_range_text_matches (text, plain_line);
  g_free (text);
  return ok;
}

/* Validate a candidate base against the probe row and, when a
 * second non-empty row exists, against that too, so a coincidental
 * text match in the scrollback cannot pick a wrong base. */
static gboolean
colour_base_validates (VteTerminal *terminal, glong base,
                       glong cols, glong probe_i, glong second_i,
                       TerminalShareColourRow *out_rows)
{
  if (base < 0)
    return FALSE;
  if (!colour_range_row_matches (terminal, base + probe_i, cols,
                                 out_rows[probe_i].text))
    return FALSE;
  if (second_i >= 0
      && !colour_range_row_matches (terminal, base + second_i, cols,
                                    out_rows[second_i].text))
    return FALSE;
  return TRUE;
}

/* A row of plain printable ASCII: its text representation is
 * identical in every VTE text API, so it makes a reliable probe
 * for base discovery.  Rows with wide/combining/ambiguous glyphs
 * or tabs can mismatch at the CORRECT base through representation
 * differences alone; probing with them must not be allowed to
 * reject the right base (2026-12-17: colour missing on a real
 * 22.04 host while ASCII CI content passed). */
static gboolean
colour_plain_row_simple (const gchar *text)
{
  const gchar *q = text;
  gboolean any = FALSE;
  while (q != NULL && *q != '\0')
    {
      if (*q < 0x20 || *q > 0x7E)
        return FALSE;
      if (*q != ' ')
        any = TRUE;
      q++;
    }
  return any;
}

/* Pick probe rows for base validation: prefer simple ASCII rows;
 * fall back to any non-empty row when the screen has none.  One
 * simple row only: probe with it alone (second_i stays -1) rather
 * than letting an exotic second row veto the correct base. */
static void
colour_probe_rows (glong rows, TerminalShareColourRow *out_rows,
                   glong *probe_i_out, glong *second_i_out)
{
  glong probe_i = -1, second_i = -1;
  glong i;
  int pass;

  for (pass = 0; pass < 2 && probe_i < 0; pass++)
    {
      for (i = 0; i < rows; i++)
        {
          gboolean usable = (pass == 0)
              ? colour_plain_row_simple (out_rows[i].text)
              : colour_plain_row_nonempty (out_rows[i].text);
          if (!usable)
            continue;
          if (probe_i < 0)
            probe_i = i;
          else
            {
              second_i = i;
              break;
            }
        }
    }
  *probe_i_out = probe_i;
  *second_i_out = second_i;
}

/* Effective absolute base of the visible rows.
 *
 * first_visible comes from the scroll adjustment value.  That
 * value caps at the scrollback size: once the ring fills (a
 * `find` flood), adjustment value/upper stop growing while VTE's
 * absolute row numbering -- what get_text_range and
 * get_cursor_position use -- keeps counting.  Reproduced in CI
 * 2026-12-22, both backends: scrollback 1000, adjustment
 * value=988 upper=1000 page=12, cursor abs_row=9003, true base
 * 8992.  Probing near 988 fetches empty rows, every row then
 * mismatches, and the whole screen falls back to default runs
 * (host background correct via apply_defaults, all foreground
 * colour gone -- the reported signature).
 *
 * The cursor's absolute row anchors the true base: the cursor is
 * on some visible row when the view is at the bottom, so the
 * base lies in [abs_row-rows+1, abs_row].  Scrolled up by d rows
 * (adjustment max minus value) shifts that window down by d.
 * O(rows) candidates, each validated against probe rows; fetches
 * stay within rows of abs_row, never an unbounded scan.  When
 * first_visible already validates (ring not full, the common
 * case) or nothing validates (alt screen, where abs_row counts
 * the normal screen), first_visible is returned unchanged and
 * the backends' own fallbacks decide. */
static glong
colour_effective_base (VteTerminal *terminal,
                       glong first_visible,
                       glong cols,
                       glong rows,
                       TerminalShareColourRow *out_rows)
{
  glong probe_i, second_i;
  glong col = -1, abs_row = -1;
  glong scrolled_up = 0;
  glong base;
  GtkAdjustment *adj;

  colour_probe_rows (rows, out_rows, &probe_i, &second_i);
  if (probe_i < 0)
    return first_visible;
  if (colour_base_validates (terminal, first_visible, cols,
                             probe_i, second_i, out_rows))
    return first_visible;

  vte_terminal_get_cursor_position (terminal, &col, &abs_row);
  if (abs_row < 0)
    return first_visible;
  adj = gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (terminal));
  if (adj != NULL)
    {
      glong max_value = (glong) (gtk_adjustment_get_upper (adj)
                                 - gtk_adjustment_get_page_size (adj));
      scrolled_up = max_value - (glong) gtk_adjustment_get_value (adj);
      if (scrolled_up < 0)
        scrolled_up = 0;
    }
  for (base = abs_row - rows + 1 - scrolled_up;
       base <= abs_row - scrolled_up; base++)
    {
      if (base < 0 || base == first_visible)
        continue;
      if (colour_base_validates (terminal, base, cols,
                                 probe_i, second_i, out_rows))
        return base;
    }
  return first_visible;
}

static glong
colour_attributes_base (VteTerminal *terminal,
                        glong first_visible,
                        glong cols,
                        glong rows,
                        TerminalShareColourRow *out_rows)
{
  glong probe_i = -1, second_i = -1;
  glong base;

  colour_probe_rows (rows, out_rows, &probe_i, &second_i);
  if (probe_i < 0)
    {
      /* Nothing to probe with (blank screen): normal base, and
       * per-row fetches still pick up background-only rows. */
      return first_visible;
    }

  /* Normal screen. */
  if (colour_base_validates (terminal, first_visible, cols,
                             probe_i, second_i, out_rows))
    return first_visible;

  /* Cached alt base from an earlier snapshot of this terminal. */
  if (colour_alt_cache_term == terminal && colour_alt_cache_base >= 0
      && colour_alt_cache_base != first_visible
      && colour_base_validates (terminal, colour_alt_cache_base, cols,
                                probe_i, second_i, out_rows))
    return colour_alt_cache_base;

  /* Bounded alt-base search: near the start of the ring and near
   * the visible window.  O(rows) candidates, independent of
   * scrollback size; the highest row ever fetched is
   * (first_visible + 2*rows) + (rows - 1). */
  for (base = 0; base <= 2 * rows; base++)
    {
      if (base == first_visible)
        continue;
      if (colour_base_validates (terminal, base, cols,
                                 probe_i, second_i, out_rows))
        {
          colour_alt_cache_store (terminal, base);
          return base;
        }
    }
  for (base = MAX (0, first_visible - rows);
       base <= first_visible + 2 * rows; base++)
    {
      if (base == first_visible || base <= 2 * rows)
        continue;
      if (colour_base_validates (terminal, base, cols,
                                 probe_i, second_i, out_rows))
        {
          colour_alt_cache_store (terminal, base);
          return base;
        }
    }

  /* No candidate validated.  Do NOT return -1: that stripped
   * colour from EVERY row (default runs + host-default fill =
   * correct background, all foreground colour gone -- reported
   * 2026-12-17 on a real 22.04 host).  Fall back to the normal
   * base anyway: rows whose text matches there get their
   * attributes, mismatching rows get default runs.  Worst case
   * is the old monochrome, never worse, and in the common
   * representation-mismatch case most rows colour correctly. */
  return first_visible;
}

static gboolean
colour_attributes_snapshot (VteTerminal *terminal,
                            glong first_visible,
                            glong cols,
                            glong rows,
                            TerminalShareColourRow *out_rows)
{
  glong i;
  glong base = colour_attributes_base (terminal, first_visible,
                                       cols, rows, out_rows);

  for (i = 0; i < rows; i++)
    {
      GArray *attrs;
      gchar *text;
      TerminalShareColourRun *runs = NULL;
      gsize n_runs = 0;

      if (base < 0)
        {
          runs = colour_default_runs (cols, &n_runs);
          out_rows[i].runs = runs;
          out_rows[i].n_runs = n_runs;
          continue;
        }

      attrs = g_array_new (FALSE, FALSE, sizeof (VteCharAttributes));
      /* end_col is exclusive: cols (not cols-1) covers the last
       * cell of a full-width row.  With cols-1 the last cell had
       * no attribute entry and fell back to default, so a full-width
       * coloured row rendered its last cell in default colours. */
      text = vte_terminal_get_text_range (terminal, base + i, 0,
                                          base + i, cols,
                                          NULL, NULL, attrs);
      /* Text mismatch means this absolute row is not the visible
       * row (base discovery failed or the screen changed under
       * us): default runs for this row, never a rescan.  Empty
       * attrs with matching text is a plain default-colour row,
       * also default runs. */
      if (text == NULL || attrs->len == 0
          || !colour_range_text_matches (text, out_rows[i].text))
        {
          g_free (text);
          g_array_free (attrs, TRUE);
          runs = colour_default_runs (cols, &n_runs);
          out_rows[i].runs = runs;
          out_rows[i].n_runs = n_runs;
          continue;
        }

      /* Per-cell attributes, indexed by visible column.  A cell
       * with no attribute entry stays default. */
      {
        typedef struct
        {
          gboolean has_attr;
          TerminalShareColourRun attr;
        } CellAttr;
        CellAttr *cells = g_new0 (CellAttr, cols > 0 ? cols : 1);
        gsize j;
        glong col;
        const gchar *p;

        for (j = 0; j < attrs->len; j++)
          {
            VteCharAttributes *a = &g_array_index (attrs, VteCharAttributes, j);
            glong ccol = a->column;
            if (ccol < 0 || ccol >= cols)
              continue;
            cells[ccol].has_attr = TRUE;
            cells[ccol].attr.fg_set = TRUE;
            cells[ccol].attr.bg_set = TRUE;
            cells[ccol].attr.fg_r = (guint8) (a->fore.red >> 8);
            cells[ccol].attr.fg_g = (guint8) (a->fore.green >> 8);
            cells[ccol].attr.fg_b = (guint8) (a->fore.blue >> 8);
            cells[ccol].attr.bg_r = (guint8) (a->back.red >> 8);
            cells[ccol].attr.bg_g = (guint8) (a->back.green >> 8);
            cells[ccol].attr.bg_b = (guint8) (a->back.blue >> 8);
            cells[ccol].attr.underline = a->underline ? TRUE : FALSE;
            cells[ccol].attr.strikethrough = a->strikethrough ? TRUE : FALSE;
            /* Bold/italic: NOT in VteCharAttributes.  Left FALSE,
             * never invented (see header). */
            cells[ccol].attr.bold = FALSE;
            cells[ccol].attr.italic = FALSE;
            cells[ccol].attr.reverse = FALSE;
            cells[ccol].attr.dim = FALSE;
          }

        /* Wide characters: the second cell of a wide character
         * must carry the first cell's attributes (notably the
         * background), or the remote terminal would show a
         * default-background gap in the middle of the glyph. */
        {
          glong c = 0;
          p = out_rows[i].text;
          while (*p != '\0')
            {
              gunichar ch = g_utf8_get_char (p);
              gint w = colour_char_width (ch);
              if (w == 2 && c + 1 < cols && cells[c].has_attr)
                cells[c + 1] = cells[c];
              c += w;
              p = g_utf8_next_char (p);
            }
        }

        /* Coalesce cells into runs. */
        {
          GArray *run_arr = g_array_new (FALSE, FALSE,
                                         sizeof (TerminalShareColourRun));
          for (col = 0; col < cols; col++)
            {
              TerminalShareColourRun cur;
              memset (&cur, 0, sizeof (cur));
              if (cells[col].has_attr)
                cur = cells[col].attr;
              if (run_arr->len > 0)
                {
                  TerminalShareColourRun *last = &g_array_index (run_arr, TerminalShareColourRun, run_arr->len - 1);
                  if (last->end_col == col
                      && colour_attr_equal (last, &cur))
                    {
                      last->end_col = col + 1;
                      continue;
                    }
                }
              cur.start_col = col;
              cur.end_col = col + 1;
              g_array_append_val (run_arr, cur);
            }
          n_runs = run_arr->len;
          runs = (TerminalShareColourRun *) g_array_free (run_arr, FALSE);
        }
        g_free (cells);
      }
      g_free (text);
      g_array_free (attrs, TRUE);
      out_rows[i].runs = runs;
      out_rows[i].n_runs = n_runs;
    }
  return TRUE;
}

/* ------------------------------------------------------------------ */
/* Public snapshot + SGR conversion                                    */
/* ------------------------------------------------------------------ */

gboolean
terminal_share_colour_snapshot (VteTerminal *terminal,
                                glong first_visible,
                                glong cols,
                                glong rows,
                                TerminalShareColourRow **rows_out)
{
  gchar **plain_lines;
  TerminalShareColourRow *out_rows;
  glong i;

  g_return_val_if_fail (VTE_IS_TERMINAL (terminal), FALSE);
  g_return_val_if_fail (cols >= 1 && rows >= 1, FALSE);
  g_return_val_if_fail (rows_out != NULL, FALSE);

  colour_probe ();

  plain_lines = colour_plain_lines (terminal, cols, rows);
  out_rows = g_new0 (TerminalShareColourRow, rows);
  for (i = 0; i < rows; i++)
    out_rows[i].text = plain_lines[i];
  g_free (plain_lines);

  /* After the scrollback ring fills, first_visible (adjustment
   * value) no longer names the visible rows in absolute terms;
   * re-anchor on the cursor's absolute row.  No-op when
   * first_visible already validates. */
  first_visible = colour_effective_base (terminal, first_visible,
                                         cols, rows, out_rows);

  if (colour_backend == TERMSHARE_COLOUR_BACKEND_HTML)
    {
      colour_html_snapshot (terminal, first_visible, cols, rows, out_rows);
    }
  else if (colour_backend == TERMSHARE_COLOUR_BACKEND_ATTRIBUTES)
    {
      colour_attributes_snapshot (terminal, first_visible, cols, rows,
                                  out_rows);
    }
  else
    {
      for (i = 0; i < rows; i++)
        {
          gsize n_runs = 0;
          out_rows[i].runs = colour_default_runs (cols, &n_runs);
          out_rows[i].n_runs = n_runs;
        }
    }

  *rows_out = out_rows;
  return TRUE;
}

void
terminal_share_colour_snapshot_free (TerminalShareColourRow *rows,
                                     glong n_rows)
{
  glong i;
  if (rows == NULL)
    return;
  for (i = 0; i < n_rows; i++)
    {
      g_free (rows[i].text);
      g_free (rows[i].runs);
    }
  g_free (rows);
}

/* Find the run covering column col, or NULL for default.  Runs are
 * sorted and non-overlapping; the search is a linear walk because
 * rows are short and run changes are rare, and the caller walks
 * columns in order, so we keep a hint via *idx. */
static const TerminalShareColourRun *
colour_run_at (const TerminalShareColourRow *row, glong col, gsize *idx)
{
  while (*idx < row->n_runs && row->runs[*idx].end_col <= col)
    (*idx)++;
  if (*idx < row->n_runs && row->runs[*idx].start_col <= col
      && col < row->runs[*idx].end_col)
    return &row->runs[*idx];
  return NULL;
}

static void
colour_append_run_sgr (GString *out, const TerminalShareColourRun *run)
{
  GString *params = g_string_new ("");
  if (run->fg_set)
    g_string_append_printf (params, "%s38;2;%u;%u;%u",
                            params->len ? ";" : "",
                            run->fg_r, run->fg_g, run->fg_b);
  if (run->bg_set)
    g_string_append_printf (params, "%s48;2;%u;%u;%u",
                            params->len ? ";" : "",
                            run->bg_r, run->bg_g, run->bg_b);
  if (run->bold)
    g_string_append_printf (params, "%s1", params->len ? ";" : "");
  if (run->italic)
    g_string_append_printf (params, "%s3", params->len ? ";" : "");
  if (run->underline)
    g_string_append_printf (params, "%s4", params->len ? ";" : "");
  if (run->strikethrough)
    g_string_append_printf (params, "%s9", params->len ? ";" : "");
  if (run->reverse)
    g_string_append_printf (params, "%s7", params->len ? ";" : "");
  if (run->dim)
    g_string_append_printf (params, "%s2", params->len ? ";" : "");
  /* The caller already emitted \e[0m before calling this for a run
   * change, so a default run needs nothing more. */
  if (params->len > 0)
    g_string_append_printf (out, "\e[%sm", params->str);
  g_string_free (params, TRUE);
}

void
terminal_share_colour_apply_defaults (TerminalShareColourRow *rows,
                                      glong n_rows,
                                      guint8 fg_r, guint8 fg_g, guint8 fg_b,
                                      guint8 bg_r, guint8 bg_g, guint8 bg_b)
{
  glong i;
  gsize j;
  if (rows == NULL)
    return;
  for (i = 0; i < n_rows; i++)
    for (j = 0; j < rows[i].n_runs; j++)
      {
        TerminalShareColourRun *run = &rows[i].runs[j];
        if (!run->fg_set)
          {
            run->fg_set = TRUE;
            run->fg_r = fg_r;
            run->fg_g = fg_g;
            run->fg_b = fg_b;
          }
        if (!run->bg_set)
          {
            run->bg_set = TRUE;
            run->bg_r = bg_r;
            run->bg_g = bg_g;
            run->bg_b = bg_b;
          }
      }
}

/* Emit a run change (including to/from default): reset, then the
 * new run's SGR if it is not default.  No-op when run already
 * matches the current state. */
static void
colour_emit_run_change (GString *out,
                        const TerminalShareColourRun *run,
                        const TerminalShareColourRun **cur,
                        gboolean *have_cur)
{
  if (!*have_cur || run != *cur
      || (run == NULL && *cur != NULL)
      || (run != NULL && *cur == NULL)
      || (run != NULL && *cur != NULL
          && !colour_attr_equal (run, *cur)))
    {
      g_string_append (out, "\e[0m");
      if (run != NULL)
        colour_append_run_sgr (out, run);
      *cur = run;
      *have_cur = TRUE;
    }
}

gchar *
terminal_share_colour_row_to_sgr (const TerminalShareColourRow *row,
                                  glong cols)
{
  GString *out;
  const gchar *p;
  glong col = 0;
  gsize idx = 0;
  const TerminalShareColourRun *cur = NULL;
  gboolean have_cur = FALSE;

  g_return_val_if_fail (row != NULL, NULL);
  g_return_val_if_fail (row->text != NULL, NULL);
  g_return_val_if_fail (cols >= 0, NULL);

  out = g_string_new (""); /* first run change adds the leading reset */
  p = row->text;
  while (*p != '\0')
    {
      gunichar ch = g_utf8_get_char (p);
      const gchar *next = g_utf8_next_char (p);
      const TerminalShareColourRun *run = colour_run_at (row, col, &idx);
      gint w = colour_char_width (ch);

      /* Never emit past cols cells: a wide character straddling
       * the edge is dropped and the padding below fills its cell
       * with a space, exactly as the host grid shows it. */
      if (w > 0 && col + w > cols)
        break;

      colour_emit_run_change (out, run, &cur, &have_cur);

      /* Control characters other than printable text would corrupt
       * the wire protocol (tab/newline delimit fields/lines) or
       * inject escapes, so render them as spaces.  Plain VTE text
       * should not contain them, but never trust that here. */
      if (ch < 0x20 || ch == 0x7f)
        {
          g_string_append_c (out, ' ');
        }
      else
        {
          g_string_append_len (out, p, next - p);
        }
      col += w;
      p = next;
    }

  /* Pad to exactly cols cells with spaces carrying the attributes
   * of the run covering each trailing cell (the last run extends
   * if runs end before cols; a blank row's default run, filled
   * with the host colours by apply_defaults, paints the whole
   * row host-background).  Without this, trailing/blank cells
   * emit nothing and the client erases them with the REMOTE
   * terminal's background, so the grid background only covered
   * text cells (2026-12-21). */
  while (col < cols)
    {
      const TerminalShareColourRun *run = colour_run_at (row, col, &idx);
      if (run == NULL && row->n_runs > 0 && idx >= row->n_runs)
        run = &row->runs[row->n_runs - 1];
      colour_emit_run_change (out, run, &cur, &have_cur);
      g_string_append_c (out, ' ');
      col++;
    }

  g_string_append (out, "\e[0m");
  return g_string_free (out, FALSE);
}
