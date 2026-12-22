#define _GNU_SOURCE
/* colour_impl_test.c -- test the production colour abstraction layer.
 *
 * NOT production code, test only.  Creates a VteTerminal with no
 * child process, feeds known coloured ANSI with vte_terminal_feed(),
 * then calls terminal_share_colour_snapshot() -- the same function
 * the sharing server uses -- and checks the runs and the SGR output.
 *
 * Run under xvfb:  xvfb-run -a ./colour_impl_test
 * Exit status: 0 if all hard checks pass, else 1.  Soft checks
 * (dim, scrolled-up) print NOTE and do not fail the run, because
 * they are known open questions, not regressions.
 *
 * Backend expectation: on VTE >= 0.72 this must select "html"; on
 * VTE < 0.72 (Jammy 0.68) it must select "attributes" (dlsym fails)
 * and colour checks must still pass for colours (bold/italic are
 * expected to be absent there, and are checked accordingly).
 */
#include <dlfcn.h>
#include <gtk/gtk.h>
#include <stdio.h>
#include <string.h>
#include <vte/vte.h>

#include "terminal-share-colour.h"
#include "terminal-share-resize.h"

static int failures = 0;
static int notes = 0;

static void
pump (void)
{
  int i;
  for (i = 0; i < 50; i++)
    {
      while (g_main_context_iteration (NULL, FALSE))
        ;
      g_usleep (10000);
    }
}

static void
check (int ok, const char *label)
{
  printf ("%s: %s\n", ok ? "PASS" : "FAIL", label);
  fflush (stdout);
  if (!ok)
    failures++;
}

static void
note (const char *label)
{
  printf ("NOTE: %s\n", label);
  fflush (stdout);
  notes++;
}

static const TerminalShareColourRow *
find_row_text (TerminalShareColourRow *rows, glong n_rows, const char *needle)
{
  glong i;
  for (i = 0; i < n_rows; i++)
    if (rows[i].text != NULL && strstr (rows[i].text, needle) != NULL)
      return &rows[i];
  return NULL;
}

static int
run_has_fg (const TerminalShareColourRow *row, guint8 r, guint8 g, guint8 b)
{
  gsize i;
  for (i = 0; i < row->n_runs; i++)
    if (row->runs[i].fg_set && row->runs[i].fg_r == r
        && row->runs[i].fg_g == g && row->runs[i].fg_b == b)
      return 1;
  return 0;
}

static int
run_fg_dominant (const TerminalShareColourRow *row, char channel)
{
  gsize i;
  for (i = 0; i < row->n_runs; i++)
    {
      if (!row->runs[i].fg_set)
        continue;
      if (channel == 'r' && row->runs[i].fg_r > row->runs[i].fg_g
          && row->runs[i].fg_r > row->runs[i].fg_b
          && row->runs[i].fg_r > 150)
        return 1;
      if (channel == 'g' && row->runs[i].fg_g > row->runs[i].fg_r
          && row->runs[i].fg_g > row->runs[i].fg_b
          && row->runs[i].fg_g > 150)
        return 1;
      if (channel == 'b' && row->runs[i].fg_b > row->runs[i].fg_r
          && row->runs[i].fg_b > row->runs[i].fg_g
          && row->runs[i].fg_b > 150)
        return 1;
    }
  return 0;
}

/* Two channels high, third low: yellow (r+g), cyan (g+b),
 * magenta (r+b). */
static int
run_fg_mix (const TerminalShareColourRow *row, char a, char b)
{
  gsize i;
  for (i = 0; i < row->n_runs; i++)
    {
      guint8 v[3];
      int hi_a, hi_b, lo;
      if (!row->runs[i].fg_set)
        continue;
      v[0] = row->runs[i].fg_r;
      v[1] = row->runs[i].fg_g;
      v[2] = row->runs[i].fg_b;
      hi_a = v[a == 'r' ? 0 : a == 'g' ? 1 : 2] > 150;
      hi_b = v[b == 'r' ? 0 : b == 'g' ? 1 : 2] > 150;
      lo = 1;
      {
        int k;
        for (k = 0; k < 3; k++)
          {
            char c = "rgb"[k];
            if (c != a && c != b && v[k] >= 120)
              lo = 0;
          }
      }
      if (hi_a && hi_b && lo)
        return 1;
    }
  return 0;
}

static int
run_has_bg_dominant (const TerminalShareColourRow *row, char channel)
{
  gsize i;
  for (i = 0; i < row->n_runs; i++)
    {
      if (!row->runs[i].bg_set)
        continue;
      if (channel == 'r' && row->runs[i].bg_r > row->runs[i].bg_g
          && row->runs[i].bg_r > row->runs[i].bg_b
          && row->runs[i].bg_r > 150)
        return 1;
    }
  return 0;
}

static int
run_has_flag (const TerminalShareColourRow *row, const char *flag)
{
  gsize i;
  for (i = 0; i < row->n_runs; i++)
    {
      if (strcmp (flag, "bold") == 0 && row->runs[i].bold)
        return 1;
      if (strcmp (flag, "italic") == 0 && row->runs[i].italic)
        return 1;
      if (strcmp (flag, "underline") == 0 && row->runs[i].underline)
        return 1;
      if (strcmp (flag, "strikethrough") == 0 && row->runs[i].strikethrough)
        return 1;
    }
  return 0;
}

static glong
row_cells (const char *text)
{
  glong cells = 0;
  const gchar *p = text;
  if (p == NULL)
    return 0;
  while (*p)
    {
      cells += g_unichar_iswide (g_utf8_get_char (p)) ? 2 : 1;
      p = g_utf8_next_char (p);
    }
  return cells;
}

/* Visible cells in an SGR-encoded row: CSI sequences count 0,
 * wide characters 2, everything else 1. */
static glong
sgr_cells (const char *sgr)
{
  glong cells = 0;
  const gchar *p = sgr;
  if (p == NULL)
    return 0;
  while (*p)
    {
      if (p[0] == '\e' && p[1] == '[')
        {
          p += 2;
          while (*p && !(*p >= 0x40 && *p <= 0x7e))
            p++;
          if (*p)
            p++;
        }
      else
        {
          cells += g_unichar_iswide (g_utf8_get_char (p)) ? 2 : 1;
          p = g_utf8_next_char (p);
        }
    }
  return cells;
}

static glong
term_first_visible (VteTerminal *term)
{
  GtkAdjustment *adj = gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (term));
  return adj ? (glong) gtk_adjustment_get_value (adj) : 0;
}

static void
print_row (const char *label, const TerminalShareColourRow *row)
{
  gsize i;
  printf ("--- %s text=[%s] n_runs=%zu ---\n", label,
          row->text ? row->text : "(null)", row->n_runs);
  for (i = 0; i < row->n_runs; i++)
    {
      TerminalShareColourRun *r = &row->runs[i];
      printf ("  run %ld-%ld fg=%s#%02X%02X%02X bg=%s#%02X%02X%02X "
              "b=%d i=%d u=%d s=%d\n",
              r->start_col, r->end_col,
              r->fg_set ? "" : "(def)", r->fg_r, r->fg_g, r->fg_b,
              r->bg_set ? "" : "(def)", r->bg_r, r->bg_g, r->bg_b,
              r->bold, r->italic, r->underline, r->strikethrough);
    }
  {
    gchar *sgr = terminal_share_colour_row_to_sgr (row, 40);
    printf ("  sgr=[%s]\n", sgr ? sgr : "(null)");
    g_free (sgr);
  }
  fflush (stdout);
}

int
main (int argc, char **argv)
{
  GtkWidget *window, *term_widget;
  VteTerminal *term;
  GtkAdjustment *adj;
  glong cols, rows, first_visible;
  TerminalShareColourRow *snap = NULL;
  const char *backend;
  int is_html;

  gtk_init (&argc, &argv);
  window = gtk_window_new (GTK_WINDOW_TOPLEVEL);
  term_widget = vte_terminal_new ();
  term = VTE_TERMINAL (term_widget);
  vte_terminal_set_size (term, 40, 12);
  vte_terminal_set_scrollback_lines (term, 100);
  gtk_container_add (GTK_CONTAINER (window), term_widget);
  gtk_widget_show_all (window);
  pump ();

  /* Feed 12 rows, one per visible row, each SGR-reset at the end. */
  {
    const char *feed[] = {
      "plain",
      "\x1b[31mRED\x1b[0m plain",
      "\x1b[1;32mBOLDGREEN\x1b[0m",
      "\x1b[38;5;196mPAL196\x1b[0m \x1b[38;2;10;20;30mTRUE\x1b[0m",
      "\x1b[41mBGRED\x1b[0m \x1b[4mUNDER\x1b[0m \x1b[3mITAL\x1b[0m",
      "\x1b[31mRED   \x1b[0m",
      "\x1b[33m\xe4\xb8\xad\xe6\x96\x87\x1b[0m",
      "\x1b[9mSTRIKE\x1b[0m \x1b[7mREV\x1b[0m \x1b[2mDIM\x1b[0m",
      "ABC   ",
      "\x1b]8;;https://example.com\x1b\\LINK\x1b]8;;\x1b\\",
      "1234567890123456789012345678901234567890",
      "\x1b[31mFULLRED123456789012345678901234567890123\x1b[0m",
    };
    int i;
    for (i = 0; i < 12; i++)
      {
        vte_terminal_feed (term, feed[i], -1);
        if (i < 11)
          vte_terminal_feed (term, "\r\n", -1);
      }
    pump ();
  }

  cols = vte_terminal_get_column_count (term);
  rows = vte_terminal_get_row_count (term);
  printf ("cols=%ld rows=%ld\n", cols, rows);
  adj = gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (term));
  first_visible = adj ? (glong) gtk_adjustment_get_value (adj) : 0;
  printf ("first_visible=%ld\n", first_visible);

  if (!terminal_share_colour_snapshot (term, first_visible, cols, rows, &snap))
    {
      printf ("FAIL: snapshot returned FALSE\n");
      return 1;
    }
  backend = terminal_share_colour_backend_name ();
  printf ("backend=%s\n", backend);
  /* Parser unit check (no terminal needed): if this fails, the
   * HTML parser itself is broken, independent of what VTE returns. */
  {
    gchar *ptext = NULL;
    TerminalShareColourRun *pruns = NULL;
    gsize pn = 0;
    if (terminal_share_colour_parse_html_row (
            "<font color=\"#C00000\">RED</font> plain",
            &ptext, &pruns, &pn)
        && ptext != NULL && strcmp (ptext, "RED plain") == 0
        && pn >= 1 && pruns[0].fg_set && pruns[0].fg_r == 0xC0
        && pruns[0].fg_g == 0x00 && pruns[0].fg_b == 0x00)
      printf ("PASS: HTML parser unit check (font colour)\n");
    else
      {
        printf ("FAIL: HTML parser unit check text=[%s] n=%zu\n",
                ptext ? ptext : "(null)", pn);
        failures++;
      }
    g_free (ptext);
    g_free (pruns);
  }
  /* Raw HTML diagnostic (test only, not a check): print what VTE
   * actually returns, so a backend failure can be told apart from
   * a parser failure in CI logs. */
  {
    typedef char *(*FmtFn) (VteTerminal *, int);
    typedef char *(*RangeFmtFn) (VteTerminal *, int, glong, glong,
                                 glong, glong, gsize *);
    FmtFn fmt = (FmtFn) dlsym (RTLD_DEFAULT, "vte_terminal_get_text_format");
    RangeFmtFn rfmt = (RangeFmtFn) dlsym (
        RTLD_DEFAULT, "vte_terminal_get_text_range_format");
    if (fmt != NULL)
      {
        char *raw = fmt (term, 2); /* VTE_FORMAT_HTML = 2 */
        printf ("--- RAW FULL HTML ---\n%s\n--- END RAW FULL HTML ---\n",
                raw ? raw : "(NULL)");
        g_free (raw);
      }
    else
      printf ("--- RAW FULL HTML: dlsym get_text_format failed ---\n");
    if (rfmt != NULL)
      {
        char *raw = rfmt (term, 2, 1, 0, 1, 39, NULL); /* HTML = 2 */
        printf ("--- RAW ROW 1 HTML ---\n%s\n--- END RAW ROW 1 HTML ---\n",
                raw ? raw : "(NULL)");
        g_free (raw);
      }
    else
      printf ("--- RAW ROW 1 HTML: dlsym get_text_range_format failed ---\n");
    fflush (stdout);
  }
  is_html = strcmp (backend, "html") == 0;
  check (is_html || strcmp (backend, "attributes") == 0,
         "backend is html or attributes (not plain/unknown)");

  {
    const TerminalShareColourRow *r;
    gchar *sgr;
    glong i;
    for (i = 0; i < rows; i++)
      {
        char label[32];
        snprintf (label, sizeof (label), "row %ld", i);
        print_row (label, &snap[i]);
      }

    r = find_row_text (snap, rows, "RED");
    check (r != NULL, "red row found");
    if (r != NULL)
      {
        if (is_html)
          check (run_has_fg (r, 0xC0, 0x00, 0x00),
                 "red fg is #C00000 on HTML backend");
        else
          check (run_fg_dominant (r, 'r'), "red fg is red-dominant");
      }
    r = find_row_text (snap, rows, "BOLDGREEN");
    check (r != NULL, "bold-green row found");
    if (r != NULL)
      {
        check (run_fg_dominant (r, 'g'), "bold-green fg green-dominant");
        if (is_html)
          check (run_has_flag (r, "bold"), "bold flag set (HTML)");
        else
          note ("bold flag not expected on attributes backend (not in VteCharAttributes)");
      }
    r = find_row_text (snap, rows, "PAL196");
    check (r != NULL && run_fg_dominant (r, 'r'), "palette 196 red-dominant");
    r = find_row_text (snap, rows, "TRUE");
    check (r != NULL && run_has_fg (r, 10, 20, 30),
           "truecolor fg is exactly 10,20,30");
    r = find_row_text (snap, rows, "BGRED");
    check (r != NULL && run_has_bg_dominant (r, 'r'), "bg red dominant");
    r = find_row_text (snap, rows, "UNDER");
    check (r != NULL && run_has_flag (r, "underline"), "underline flag set");
    r = find_row_text (snap, rows, "ITAL");
    check (r != NULL, "italic row found");
    if (r != NULL && is_html)
      check (run_has_flag (r, "italic"), "italic flag set (HTML)");
    r = find_row_text (snap, rows, "STRIKE");
    check (r != NULL && run_has_flag (r, "strikethrough"),
           "strikethrough flag set");
    r = find_row_text (snap, rows, "REV");
    if (r != NULL)
      {
        /* Reverse must not vanish: either swapped colours or a
         * reverse flag.  Plain default runs would mean it was lost. */
        int any = 0;
        gsize j;
        for (j = 0; j < r->n_runs; j++)
          if (r->runs[j].fg_set || r->runs[j].bg_set || r->runs[j].reverse)
            any = 1;
        check (any, "reverse row is not plain default (captured somehow)");
      }
    else
      check (0, "reverse row found");
    r = find_row_text (snap, rows, "DIM");
    if (r != NULL)
      {
        int any = 0;
        gsize j;
        for (j = 0; j < r->n_runs; j++)
          if (r->runs[j].fg_set || r->runs[j].bg_set || r->runs[j].dim)
            any = 1;
        if (any)
          printf ("PASS: dim row captured somehow\n");
        else
          note ("dim row is plain default in this VTE output (dim not captured; known open item)");
      }
    r = find_row_text (snap, rows, "LINK");
    check (r != NULL, "hyperlink text LINK present");
    if (r != NULL)
      {
        sgr = terminal_share_colour_row_to_sgr (r, 40);
        check (sgr != NULL && strstr (sgr, "<a") == NULL
               && strstr (sgr, "LINK") != NULL,
               "hyperlink tag stripped, text kept in SGR output");
        g_free (sgr);
      }
    r = find_row_text (snap, rows, "1234567890");
    check (r != NULL, "full-width digit row found");
    if (r != NULL)
      {
        glong cells = 0;
        const gchar *p = r->text;
        while (*p)
          {
            cells += g_unichar_iswide (g_utf8_get_char (p)) ? 2 : 1;
            p = g_utf8_next_char (p);
          }
        check (cells == 40, "full-width digit row is 40 cells");
        check (r->n_runs >= 1 && r->runs[r->n_runs - 1].end_col >= 40
               , "full-width row runs reach column 40");
      }
    r = find_row_text (snap, rows, "FULLRED");
    check (r != NULL, "full-width coloured row found");
    if (r != NULL)
      {
        /* FULLRED (7) + 33 digits = 40 cells, full width. */
        glong cells = 0;
        const gchar *p = r->text;
        while (*p)
          {
            cells += g_unichar_iswide (g_utf8_get_char (p)) ? 2 : 1;
            p = g_utf8_next_char (p);
          }
        printf ("FULLRED row cells=%ld text=[%s]\n", cells, r->text);
        check (cells == 40, "full-width coloured row is 40 cells");
        check (run_fg_dominant (r, 'r'), "full-width coloured row fg red-dominant");
      }
    /* SGR determinism + framing for every row. */
    for (i = 0; i < rows; i++)
      {
        gchar *a = terminal_share_colour_row_to_sgr (&snap[i], 40);
        gchar *b = terminal_share_colour_row_to_sgr (&snap[i], 40);
        int ok = a != NULL && b != NULL && strcmp (a, b) == 0
            && strncmp (a, "\e[0m", 4) == 0
            && strlen (a) >= 4 && strcmp (a + strlen (a) - 4, "\e[0m") == 0
            && strchr (a, '\t') == NULL && strchr (a, '\n') == NULL;
        if (!ok)
          printf ("FAIL: SGR framing/determinism row %ld sgr=[%s]\n", i, a ? a : "(null)");
        else if (i == 0)
          printf ("PASS: SGR framing/determinism (all rows checked)\n");
        if (!ok)
          failures++;
        g_free (a);
        g_free (b);
      }
  }
  terminal_share_colour_snapshot_free (snap, rows);
  snap = NULL;

  /* Scroll test: feed 5 more lines, visible rows should be the
   * newest, not the oldest, when first_visible is honoured. */
  {
    int i;
    for (i = 0; i < 5; i++)
      {
        char buf[32];
        snprintf (buf, sizeof (buf), "\r\nSCROLL%d", i);
        vte_terminal_feed (term, buf, -1);
      }
    pump ();
    adj = gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (term));
    first_visible = adj ? (glong) gtk_adjustment_get_value (adj) : 0;
    printf ("after scroll first_visible=%ld\n", first_visible);
    if (!terminal_share_colour_snapshot (term, first_visible, cols, rows, &snap))
      {
        check (0, "scroll snapshot returned TRUE");
      }
    else
      {
        const TerminalShareColourRow *r = find_row_text (snap, rows, "SCROLL4");
        check (r != NULL, "scrolled snapshot shows newest SCROLL4 (offset honoured)");
        r = find_row_text (snap, rows, "plain");
        /* "plain" as a whole first row should no longer be visible
         * if we scrolled past it; it may appear as a substring of
         * other rows (e.g. "RED plain" is gone too).  Check the
         * first visible row is not the original "plain" alone. */
        if (snap[0].text != NULL && strcmp (snap[0].text, "plain") == 0)
          check (0, "first visible row after scroll is not original plain");
        else
          printf ("PASS: first visible row after scroll is not original plain\n");
        terminal_share_colour_snapshot_free (snap, rows);
        snap = NULL;
      }
  }

  /* Alt screen: enter, feed coloured text, snapshot should show
   * it; exit, snapshot should show the main screen again. */
  {
    vte_terminal_feed (term, "\x1b[?1049h", -1);
    pump ();
    vte_terminal_feed (term, "\x1b[31mALTRED\x1b[0m", -1);
    pump ();
    adj = gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (term));
    first_visible = adj ? (glong) gtk_adjustment_get_value (adj) : 0;
    printf ("alt first_visible=%ld\n", first_visible);
    /* Diagnostic (test only): what does get_text_range + attributes
     * actually return for the alt screen on this VTE?  This is the
     * Jammy attributes-backend input, printed raw. */
    {
      GArray *da = g_array_new (FALSE, FALSE, sizeof (VteCharAttributes));
      gchar *dt = vte_terminal_get_text_range (term, 11, 0, 11, 40,
                                               NULL, NULL, da);
      printf ("--- ALT RANGE DIAG row 11 text=[%s] attrs_len=%u ---\n",
              dt ? dt : "(NULL)", (unsigned) da->len);
      {
        gsize dj;
        for (dj = 0; dj < da->len; dj++)
          {
            VteCharAttributes *a = &g_array_index (da, VteCharAttributes, dj);
            printf ("  attr row=%ld col=%ld fore=#%04X%04X%04X back=#%04X%04X%04X u=%d s=%d\n",
                    (long) a->row, (long) a->column,
                    a->fore.red, a->fore.green, a->fore.blue,
                    a->back.red, a->back.green, a->back.blue,
                    (int) a->underline, (int) a->strikethrough);
          }
      }
      g_free (dt);
      g_array_free (da, TRUE);
      /* Scan absolute rows 0..35 for ALTRED via get_text_range:
       * if the alt screen lives at some other absolute row on
       * this VTE, this finds the mapping; if nothing returns
       * ALTRED, the range API simply cannot see the alt screen. */
      {
        glong sr;
        for (sr = 0; sr < 36; sr++)
          {
            GArray *sa = g_array_new (FALSE, FALSE, sizeof (VteCharAttributes));
            gchar *st = vte_terminal_get_text_range (term, sr, 0, sr, 40,
                                                     NULL, NULL, sa);
            if (st != NULL && st[0] != '\0')
              printf ("  range row %ld text=[%s] attrs=%u\n", sr, st,
                      (unsigned) sa->len);
            g_free (st);
            g_array_free (sa, TRUE);
          }
      }
      fflush (stdout);
    }
    if (terminal_share_colour_snapshot (term, first_visible, cols, rows, &snap))
      {
        glong ai;
        for (ai = 0; ai < rows; ai++)
          {
            char alabel[32];
            snprintf (alabel, sizeof (alabel), "alt row %ld", ai);
            print_row (alabel, &snap[ai]);
          }
        const TerminalShareColourRow *r = find_row_text (snap, rows, "ALTRED");
        check (r != NULL, "alt-screen coloured row visible in snapshot");
        if (r != NULL)
          check (run_fg_dominant (r, 'r'), "alt-screen row fg red-dominant");
        terminal_share_colour_snapshot_free (snap, rows);
        snap = NULL;
      }
    else
      check (0, "alt-screen snapshot returned TRUE");
    vte_terminal_feed (term, "\x1b[?1049l", -1);
    pump ();
    adj = gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (term));
    first_visible = adj ? (glong) gtk_adjustment_get_value (adj) : 0;
    if (terminal_share_colour_snapshot (term, first_visible, cols, rows, &snap))
      {
        const TerminalShareColourRow *r = find_row_text (snap, rows, "SCROLL4");
        check (r != NULL, "main screen restored after alt-screen exit");
        terminal_share_colour_snapshot_free (snap, rows);
        snap = NULL;
      }
    else
      check (0, "post-alt snapshot returned TRUE");
  }

  /* Default-colour fill (no VTE needed): a run with only fg set
   * must gain the host bg, a fully-default run must gain both,
   * and an explicitly-set colour must never be overwritten.
   * This is what stops a remote grid showing the remote
   * terminal's own background for default/blank cells. */
  {
    TerminalShareColourRow row;
    TerminalShareColourRun runs[2];
    gchar *sgr;
    memset (&row, 0, sizeof (row));
    memset (runs, 0, sizeof (runs));
    row.text = "ab";
    row.runs = runs;
    row.n_runs = 2;
    runs[0].start_col = 0; runs[0].end_col = 1;
    runs[0].fg_set = TRUE; runs[0].fg_r = 10; runs[0].fg_g = 20; runs[0].fg_b = 30;
    runs[1].start_col = 1; runs[1].end_col = 2;
    terminal_share_colour_apply_defaults (&row, 1, 70, 80, 90, 40, 50, 60);
    check (runs[0].fg_set && runs[0].fg_r == 10 && runs[0].fg_g == 20
           && runs[0].fg_b == 30, "apply_defaults keeps explicit fg");
    check (runs[0].bg_set && runs[0].bg_r == 40 && runs[0].bg_g == 50
           && runs[0].bg_b == 60, "apply_defaults fills missing bg");
    check (runs[1].fg_set && runs[1].fg_r == 70 && runs[1].fg_g == 80
           && runs[1].fg_b == 90 && runs[1].bg_set && runs[1].bg_r == 40
           && runs[1].bg_g == 50 && runs[1].bg_b == 60,
           "apply_defaults fills fully-default run");
    sgr = terminal_share_colour_row_to_sgr (&row, 2);
    check (sgr != NULL && strstr (sgr, "38;2;10;20;30;48;2;40;50;60") != NULL
           && strstr (sgr, "38;2;70;80;90;48;2;40;50;60") != NULL,
           "apply_defaults SGR carries host fg+bg");
    g_free (sgr);
  }

  /* Row padding (remote BG did not cover the panel, 2026-12-21):
   * row_to_sgr pads to exactly cols cells with spaces carrying
   * the trailing run's background; a blank row is full-width
   * host-background spaces; wide chars count 2; overlong text
   * never exceeds cols. */
  {
    TerminalShareColourRow row;
    TerminalShareColourRun runs[1];
    gchar *sgr;
    gsize len;

    /* Short text, explicit bg run covering only the text: the
     * trailing run extends over the padding. */
    memset (&row, 0, sizeof (row));
    memset (runs, 0, sizeof (runs));
    row.text = "ab";
    row.runs = runs;
    row.n_runs = 1;
    runs[0].start_col = 0; runs[0].end_col = 2;
    runs[0].bg_set = TRUE; runs[0].bg_r = 40; runs[0].bg_g = 50; runs[0].bg_b = 60;
    sgr = terminal_share_colour_row_to_sgr (&row, 10);
    len = sgr ? strlen (sgr) : 0;
    check (sgr != NULL && sgr_cells (sgr) == 10,
           "padded row is exactly cols cells");
    check (sgr != NULL && strstr (sgr, "48;2;40;50;60") != NULL
           && len > 12 && strncmp (sgr + len - 12, "        \e[0m", 12) == 0,
           "trailing padding spaces carry trailing run bg");
    g_free (sgr);

    /* Blank row: default run filled by apply_defaults. */
    memset (&row, 0, sizeof (row));
    memset (runs, 0, sizeof (runs));
    row.text = "";
    row.runs = runs;
    row.n_runs = 1;
    runs[0].start_col = 0; runs[0].end_col = 10;
    terminal_share_colour_apply_defaults (&row, 1, 70, 80, 90, 44, 44, 44);
    sgr = terminal_share_colour_row_to_sgr (&row, 10);
    check (sgr != NULL && sgr_cells (sgr) == 10
           && strstr (sgr, "48;2;44;44;44") != NULL,
           "blank row is full-width host-bg spaces");
    g_free (sgr);

    /* Wide characters: 2 chars = 4 cells, padded to 10. */
    memset (&row, 0, sizeof (row));
    memset (runs, 0, sizeof (runs));
    row.text = "\xe4\xb8\xad\xe6\x96\x87"; /* two wide chars */
    row.runs = runs;
    row.n_runs = 1;
    runs[0].start_col = 0; runs[0].end_col = 4;
    runs[0].bg_set = TRUE; runs[0].bg_r = 1; runs[0].bg_g = 2; runs[0].bg_b = 3;
    sgr = terminal_share_colour_row_to_sgr (&row, 10);
    check (sgr != NULL && sgr_cells (sgr) == 10,
           "wide-char row padded by cells, not chars");
    g_free (sgr);

    /* Overlong text never exceeds cols. */
    memset (&row, 0, sizeof (row));
    row.text = "0123456789ABCDEFGHIJ";
    row.runs = runs;
    row.n_runs = 1;
    runs[0].start_col = 0; runs[0].end_col = 20;
    sgr = terminal_share_colour_row_to_sgr (&row, 10);
    check (sgr != NULL && sgr_cells (sgr) == 10,
           "overlong row truncated to cols cells");
    g_free (sgr);
  }

  /* Flood/wrap repro (host crash under `find` output, 2026-12-17):
   * a fresh terminal, a line longer than cols (soft-wrapped)
   * among normal lines, then thousands of plain long-path lines
   * building a large scrollback, then repeated snapshots timed.
   * Snapshot rows must correspond to VISUAL rows (each <= cols
   * cells, wrapped segments in order), and snapshot cost must
   * not grow with scrollback size. */
  {
    GtkWidget *win2 = gtk_window_new (GTK_WINDOW_TOPLEVEL);
    GtkWidget *tw2 = vte_terminal_new ();
    VteTerminal *t2 = VTE_TERMINAL (tw2);
    TerminalShareColourRow *snap2 = NULL;
    glong fv2;
    int i;

    vte_terminal_set_size (t2, 40, 12);
    vte_terminal_set_scrollback_lines (t2, 20000);
    gtk_container_add (GTK_CONTAINER (win2), tw2);
    gtk_widget_show_all (win2);
    pump ();

    /* (a) Wrapped line: BEFORE / 100-char red line / AFTER. */
    vte_terminal_feed (t2, "BEFORE\r\n", -1);
    vte_terminal_feed (t2, "\x1b[31m", -1);
    for (i = 0; i < 10; i++)
      vte_terminal_feed (t2, "WRAP012345", -1); /* 100 cells */
    vte_terminal_feed (t2, "\x1b[0m\r\nAFTER", -1);
    pump ();
    fv2 = term_first_visible (t2);
    printf ("wrap first_visible=%ld\n", fv2);
    if (terminal_share_colour_snapshot (t2, fv2, 40, 12, &snap2))
      {
        for (i = 0; i < 6; i++)
          {
            char label[32];
            snprintf (label, sizeof (label), "wrap row %d", i);
            print_row (label, &snap2[i]);
          }
        check (snap2[0].text != NULL
               && strncmp (snap2[0].text, "BEFORE", 6) == 0,
               "wrap: row 0 is BEFORE");
        check (row_cells (snap2[1].text) == 40
               && strncmp (snap2[1].text, "WRAP012345", 10) == 0,
               "wrap: row 1 is first 40-cell segment");
        check (row_cells (snap2[2].text) == 40
               && strncmp (snap2[2].text, "WRAP012345", 10) == 0,
               "wrap: row 2 is second 40-cell segment");
        check (row_cells (snap2[3].text) == 20
               && strncmp (snap2[3].text, "WRAP012345", 10) == 0,
               "wrap: row 3 is final 20-cell segment");
        check (snap2[4].text != NULL
               && strncmp (snap2[4].text, "AFTER", 5) == 0,
               "wrap: row 4 is AFTER (alignment kept)");
        check (run_fg_dominant (&snap2[1], 'r')
               && run_fg_dominant (&snap2[2], 'r')
               && run_fg_dominant (&snap2[3], 'r'),
               "wrap: all wrapped segments red-dominant");
        terminal_share_colour_snapshot_free (snap2, 12);
        snap2 = NULL;
      }
    else
      check (0, "wrap snapshot returned TRUE");

    /* Diagnostic: attrs length for a plain (default-colour) row.
     * If this is 0, any code treating empty attrs as "wrong row"
     * will rescan on every plain row. */
    {
      GArray *da = g_array_new (FALSE, FALSE, sizeof (VteCharAttributes));
      gchar *dt = vte_terminal_get_text_range (t2, fv2, 0, fv2, 40,
                                               NULL, NULL, da);
      printf ("--- PLAIN RANGE DIAG row %ld text=[%s] attrs_len=%u ---\n",
              fv2, dt ? dt : "(NULL)", (unsigned) da->len);
      fflush (stdout);
      g_free (dt);
      g_array_free (da, TRUE);
    }

    /* (b) Flood: 3000 plain long paths (90 cells each, wraps to
     * 3 visual rows), building ~9000 rows of scrollback. */
    for (i = 0; i < 3000; i++)
      {
        char buf[128];
        snprintf (buf, sizeof (buf),
                  "\r\n/home/user/projects/find%04d/deep/nested/directory/"
                  "path/component/file-name-%04d.txt", i, i);
        vte_terminal_feed (t2, buf, -1);
        if (i % 500 == 499)
          {
            pump ();
            printf ("flood fed %d\n", i + 1);
            fflush (stdout);
          }
      }
    pump ();
    fv2 = term_first_visible (t2);
    printf ("flood first_visible=%ld\n", fv2);
    fflush (stdout);
    /* Direct-API diagnostics: if the flood snapshot still crashes,
     * these markers say whether a raw VTE call is the crasher. */
    {
      gchar *pt = vte_terminal_get_text_include_trailing_spaces (
          t2, NULL, NULL, NULL);
      printf ("flood diag: plain text len=%zu\n", pt ? strlen (pt) : 0);
      fflush (stdout);
      g_free (pt);
    }
    {
      typedef char *(*FmtFn) (VteTerminal *, int);
      typedef char *(*RangeFmtFn) (VteTerminal *, int, glong, glong,
                                   glong, glong, gsize *);
      FmtFn fmt = (FmtFn) dlsym (RTLD_DEFAULT,
                                 "vte_terminal_get_text_format");
      RangeFmtFn rfmt = (RangeFmtFn) dlsym (
          RTLD_DEFAULT, "vte_terminal_get_text_range_format");
      if (fmt != NULL)
        {
          char *raw = fmt (t2, 2);
          printf ("flood diag: full HTML len=%zu\n",
                  raw ? strlen (raw) : 0);
          fflush (stdout);
          g_free (raw);
        }
      if (rfmt != NULL)
        {
          char *raw = rfmt (t2, 2, fv2, 0, fv2, 40, NULL);
          printf ("flood diag: range HTML row %ld len=%zu\n", fv2,
                  raw ? strlen (raw) : 0);
          fflush (stdout);
          g_free (raw);
        }
    }
    {
      GArray *da = g_array_new (FALSE, FALSE, sizeof (VteCharAttributes));
      gchar *dt = vte_terminal_get_text_range (t2, fv2, 0, fv2, 40,
                                               NULL, NULL, da);
      printf ("flood diag: range text row %ld=[%s] attrs_len=%u\n",
              fv2, dt ? dt : "(NULL)", (unsigned) da->len);
      fflush (stdout);
      g_free (dt);
      g_array_free (da, TRUE);
    }
    {
      gint64 start = g_get_monotonic_time ();
      int s;
      for (s = 0; s < 5; s++)
        {
          printf ("flood snapshot %d start\n", s);
          fflush (stdout);
          if (!terminal_share_colour_snapshot (t2, fv2, 40, 12, &snap2))
            {
              check (0, "flood snapshot returned TRUE");
              break;
            }
          if (s == 0)
            {
              for (i = 0; i < 12; i++)
                {
                  char label[32];
                  snprintf (label, sizeof (label), "flood row %d", i);
                  print_row (label, &snap2[i]);
                }
              check (find_row_text (snap2, 12, "find2999") != NULL,
                     "flood: newest line visible in snapshot");
              for (i = 0; i < 12; i++)
                if (row_cells (snap2[i].text) > 40)
                  break;
              check (i == 12, "flood: every snapshot row <= 40 cells");
            }
          terminal_share_colour_snapshot_free (snap2, 12);
          snap2 = NULL;
        }
      {
        gint64 elapsed_ms = (g_get_monotonic_time () - start) / 1000;
        printf ("flood: 5 snapshots took %ld ms (first_visible=%ld)\n",
                (long) elapsed_ms, fv2);
        check (elapsed_ms < 2000,
               "flood: 5 snapshots < 2000 ms (cost independent of scrollback)");
      }
    }
    gtk_widget_destroy (win2);
    pump ();
  }

  /* Realistic content (colour-missing regression, 2026-12-17:
   * flood fix landed, host background correct on remote but all
   * foreground colour gone on 22.04, while ASCII CI content
   * passed).  Prompt segments, ls-style tab columns, CJK wide
   * chars, box-drawing, combining marks, coloured trailing
   * spaces, and a wrapped line full of combining marks.
   * Snapshot must retain non-default foreground colours. */
  {
    GtkWidget *win3 = gtk_window_new (GTK_WINDOW_TOPLEVEL);
    GtkWidget *tw3 = vte_terminal_new ();
    VteTerminal *t3 = VTE_TERMINAL (tw3);
    TerminalShareColourRow *snap3 = NULL;
    const TerminalShareColourRow *r;
    glong fv3;
    int i;

    vte_terminal_set_size (t3, 40, 12);
    vte_terminal_set_scrollback_lines (t3, 1000);
    gtk_container_add (GTK_CONTAINER (win3), tw3);
    gtk_widget_show_all (win3);
    pump ();

    vte_terminal_feed (t3, "\x1b[1;32muser@host\x1b[0m:"
                           "\x1b[1;34m~/proj\x1b[0m$ ls --color\r\n", -1);
    vte_terminal_feed (t3, "\x1b[34mdir\x1b[0m\t\x1b[32mrun.sh\x1b[0m\t"
                           "\x1b[31mfile.zip\x1b[0m\t\x1b[36mlink\x1b[0m\r\n",
                       -1);
    /* CJK: zhong wen x3, yellow */
    vte_terminal_feed (t3, "\x1b[33m"
                           "\xe4\xb8\xad\xe6\x96\x87"
                           "\xe4\xb8\xad\xe6\x96\x87"
                           "\xe4\xb8\xad\xe6\x96\x87"
                           "\x1b[0m tail\r\n", -1);
    /* Box drawing U+2500, cyan */
    vte_terminal_feed (t3, "\x1b[36m"
                           "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                           " box "
                           "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                           "\x1b[0m\r\n", -1);
    /* Combining acute U+0301 on e, magenta */
    vte_terminal_feed (t3, "\x1b[35me\xcc\x81" "clair\x1b[0m plain\r\n", -1);
    vte_terminal_feed (t3, "\x1b[41mBGRED   \x1b[0m end\r\n", -1);
    vte_terminal_feed (t3, "\t\x1b[32mTABBED\x1b[0m\r\n", -1);
    /* Wrapped: 30 combining sequences (30 cells) + 20 W = 50
     * cells on a 40-col grid, red; AFTER2 must align below. */
    vte_terminal_feed (t3, "\x1b[31m", -1);
    for (i = 0; i < 30; i++)
      vte_terminal_feed (t3, "e\xcc\x81", -1);
    vte_terminal_feed (t3, "WWWWWWWWWWWWWWWWWWWW", -1);
    vte_terminal_feed (t3, "\x1b[0m\r\nAFTER2", -1);
    pump ();
    fv3 = term_first_visible (t3);
    printf ("realistic first_visible=%ld\n", fv3);
    if (terminal_share_colour_snapshot (t3, fv3, 40, 12, &snap3))
      {
        for (i = 0; i < 12; i++)
          {
            char label[32];
            snprintf (label, sizeof (label), "real row %d", i);
            print_row (label, &snap3[i]);
          }
        r = find_row_text (snap3, 12, "user@host");
        check (r != NULL && run_fg_dominant (r, 'g'),
               "real: prompt user@host green fg kept");
        r = find_row_text (snap3, 12, "run.sh");
        check (r != NULL && run_fg_dominant (r, 'g'),
               "real: ls tab-column run.sh green fg kept");
        r = find_row_text (snap3, 12, "file.zip");
        check (r != NULL && run_fg_dominant (r, 'r'),
               "real: ls tab-column file.zip red fg kept");
        r = find_row_text (snap3, 12, "\xe4\xb8\xad\xe6\x96\x87");
        check (r != NULL && run_fg_mix (r, 'r', 'g'),
               "real: CJK row yellow fg kept");
        r = find_row_text (snap3, 12, "box");
        check (r != NULL && run_fg_mix (r, 'g', 'b'),
               "real: box-drawing row cyan fg kept");
        r = find_row_text (snap3, 12, "clair");
        check (r != NULL && run_fg_mix (r, 'r', 'b'),
               "real: combining-mark row magenta fg kept");
        r = find_row_text (snap3, 12, "BGRED");
        check (r != NULL && run_has_bg_dominant (r, 'r'),
               "real: coloured trailing spaces bg kept");
        r = find_row_text (snap3, 12, "TABBED");
        check (r != NULL && run_fg_dominant (r, 'g'),
               "real: leading-tab row green fg kept");
        r = find_row_text (snap3, 12, "AFTER2");
        check (r != NULL && strncmp (r->text, "AFTER2", 6) == 0,
               "real: AFTER2 aligned after wrapped combining line");
        check (snap3[7].text != NULL
               && run_fg_dominant (&snap3[7], 'r'),
               "real: wrapped combining segment red fg kept");
        terminal_share_colour_snapshot_free (snap3, 12);
        snap3 = NULL;
      }
    else
      check (0, "realistic snapshot returned TRUE");
    gtk_widget_destroy (win3);
    pump ();
  }

  /* Cursor alignment (2026-12-22: remote cursor one line below
   * the prompt, generally).  Replicate the server conversion in
   * terminal_screen_get_share_snapshot_coloured(): abs_row from
   * vte_terminal_get_cursor_position(), first_visible =
   * (glong) adjustment value clamped to <= abs_row, cursor_row =
   * CLAMP(abs_row - first_visible, 0, rows-1); snapshot text via
   * terminal_share_colour_snapshot().  Assert the snapshot row at
   * cursor_row is the prompt line.  Print adjustment geometry,
   * abs_row and rows around the cursor as evidence either way. */
  {
    GtkWidget *win4 = gtk_window_new (GTK_WINDOW_TOPLEVEL);
    GtkWidget *tw4 = vte_terminal_new ();
    VteTerminal *t4 = VTE_TERMINAL (tw4);
    int i;

    vte_terminal_set_size (t4, 40, 12);
    vte_terminal_set_scrollback_lines (t4, 1000);
    gtk_container_add (GTK_CONTAINER (win4), tw4);
    gtk_widget_show_all (win4);
    pump ();

#define CURSOR_CASE(label, needle, hard)                              \
    do {                                                              \
      GtkAdjustment *a4 = gtk_scrollable_get_vadjustment (            \
          GTK_SCROLLABLE (t4));                                       \
      glong col4 = -1, abs4 = -1, fv4, crow4;                         \
      TerminalShareColourRow *snap4 = NULL;                           \
      pump ();                                                        \
      vte_terminal_get_cursor_position (t4, &col4, &abs4);            \
      fv4 = a4 ? (glong) gtk_adjustment_get_value (a4) : 0;           \
      if (fv4 < 0) fv4 = 0;                                           \
      if (fv4 > abs4) fv4 = abs4;                                     \
      crow4 = abs4 - fv4;                                             \
      if (crow4 < 0) crow4 = 0;                                       \
      if (crow4 > 11) crow4 = 11;                                     \
      printf ("cursor-case %s: adj value=%.3f lower=%.3f "             \
              "upper=%.3f page=%.3f abs_row=%ld col=%ld "             \
              "first_visible=%ld cursor_row=%ld\n",                   \
              label,                                                  \
              a4 ? gtk_adjustment_get_value (a4) : -1.0,              \
              a4 ? gtk_adjustment_get_lower (a4) : -1.0,              \
              a4 ? gtk_adjustment_get_upper (a4) : -1.0,              \
              a4 ? gtk_adjustment_get_page_size (a4) : -1.0,          \
              abs4, col4, fv4, crow4);                                \
      if (terminal_share_colour_snapshot (t4, fv4, 40, 12, &snap4))   \
        {                                                             \
          glong r4;                                                   \
          for (r4 = 0; r4 < 12; r4++)                                 \
            printf ("  snap[%ld]=[%s]%s\n", r4,                       \
                    snap4[r4].text ? snap4[r4].text : "(null)",       \
                    r4 == crow4 ? "  <-- cursor_row" : "");           \
          if (hard)                                                   \
            check (snap4[crow4].text != NULL                          \
                   && strstr (snap4[crow4].text, needle) != NULL,     \
                   "cursor: snap[cursor_row] is prompt (" label ")"); \
          else if (!(snap4[crow4].text != NULL                        \
                     && strstr (snap4[crow4].text, needle) != NULL))  \
            note ("cursor: snap[cursor_row] not prompt (" label ")"); \
          terminal_share_colour_snapshot_free (snap4, 12);            \
        }                                                             \
      else if (hard)                                                  \
        check (0, "cursor snapshot TRUE (" label ")");                \
      fflush (stdout);                                                \
    } while (0)

    /* A: no scrollback, prompt on row 2. */
    vte_terminal_feed (t4, "line1\r\nline2\r\nPROMPT$ ", -1);
    CURSOR_CASE ("no-scrollback", "PROMPT$", 1);

    /* B: scrollback, prompt at bottom. */
    for (i = 0; i < 30; i++)
      {
        char buf[32];
        snprintf (buf, sizeof (buf), "HIST%02d\r\n", i);
        vte_terminal_feed (t4, buf, -1);
      }
    vte_terminal_feed (t4, "PROMPT2$ ", -1);
    CURSOR_CASE ("scrollback-bottom", "PROMPT2$", 1);

    /* C: host scrolled up 5 rows (prompt below visible view). */
    {
      GtkAdjustment *a4 = gtk_scrollable_get_vadjustment (
          GTK_SCROLLABLE (t4));
      if (a4 != NULL)
        gtk_adjustment_set_value (a4,
                                  gtk_adjustment_get_value (a4) - 5);
    }
    CURSOR_CASE ("scrolled-up", "PROMPT2$", 0);
    {
      GtkAdjustment *a4 = gtk_scrollable_get_vadjustment (
          GTK_SCROLLABLE (t4));
      if (a4 != NULL)
        gtk_adjustment_set_value (a4, gtk_adjustment_get_upper (a4));
    }
    pump ();

    /* D: alt screen with scrollback behind it. */
    vte_terminal_feed (t4, "\x1b[?1049h", -1);
    vte_terminal_feed (t4, "alt1\r\nalt2\r\nALTPROMPT$ ", -1);
    CURSOR_CASE ("alt-screen", "ALTPROMPT$", 1);
    vte_terminal_feed (t4, "\x1b[?1049l", -1);
    CURSOR_CASE ("alt-exit", "PROMPT2$", 0);

    /* E: wrapped prompt (50 cells on 40-col grid), cursor on the
     * second visual row of the prompt. */
    vte_terminal_feed (t4, "\r\n", -1);
    for (i = 0; i < 42; i++)
      vte_terminal_feed (t4, "W", -1);
    vte_terminal_feed (t4, "TAIL$ ", -1);
    CURSOR_CASE ("wrapped-prompt", "TAIL$", 1);

    gtk_widget_destroy (win4);
    pump ();
#undef CURSOR_CASE
  }

  /* Flood-then-colour (2026-12-22: after `find` flood with client
   * attached, colour missing afterwards on 22.04).  Small
   * scrollback so the ring FILLS and wraps during the flood --
   * the earlier flood case used scrollback 20000 and never
   * filled it.  Snapshots during the flood like the server's
   * 20 ms coalesced snapshots, then coloured prompt + ls at the
   * bottom; colour must survive. */
  {
    GtkWidget *win5 = gtk_window_new (GTK_WINDOW_TOPLEVEL);
    GtkWidget *tw5 = vte_terminal_new ();
    VteTerminal *t5 = VTE_TERMINAL (tw5);
    TerminalShareColourRow *snap5 = NULL;
    const TerminalShareColourRow *r;
    GtkAdjustment *a5;
    glong fv5, col5 = -1, abs5 = -1;
    int i;

    vte_terminal_set_size (t5, 40, 12);
    vte_terminal_set_scrollback_lines (t5, 1000);
    gtk_container_add (GTK_CONTAINER (win5), tw5);
    gtk_widget_show_all (win5);
    pump ();

    vte_terminal_feed (t5, "\x1b[1;32muser@host\x1b[0m$ find .\r\n", -1);
    for (i = 0; i < 3000; i++)
      {
        char buf[128];
        snprintf (buf, sizeof (buf),
                  "/home/user/projects/find%04d/deep/nested/directory/"
                  "path/component/file-name-%04d.txt\r\n", i, i);
        vte_terminal_feed (t5, buf, -1);
        if (i % 250 == 249)
          {
            /* Server-like snapshot mid-flood. */
            pump ();
            fv5 = term_first_visible (t5);
            if (terminal_share_colour_snapshot (t5, fv5, 40, 12, &snap5))
              {
                terminal_share_colour_snapshot_free (snap5, 12);
                snap5 = NULL;
              }
          }
      }
    vte_terminal_feed (t5, "\x1b[1;32muser@host\x1b[0m:"
                           "\x1b[1;34m~/proj\x1b[0m$ ls --color\r\n", -1);
    vte_terminal_feed (t5, "\x1b[34mdir\x1b[0m\t\x1b[32mrun.sh\x1b[0m\t"
                           "\x1b[31mfile.zip\x1b[0m\r\n", -1);
    vte_terminal_feed (t5, "\x1b[1;32muser@host\x1b[0m$ ", -1);
    pump ();

    a5 = gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (t5));
    vte_terminal_get_cursor_position (t5, &col5, &abs5);
    fv5 = term_first_visible (t5);
    printf ("flood-colour: adj value=%.3f lower=%.3f upper=%.3f "
            "page=%.3f abs_row=%ld col=%ld first_visible=%ld\n",
            a5 ? gtk_adjustment_get_value (a5) : -1.0,
            a5 ? gtk_adjustment_get_lower (a5) : -1.0,
            a5 ? gtk_adjustment_get_upper (a5) : -1.0,
            a5 ? gtk_adjustment_get_page_size (a5) : -1.0,
            abs5, col5, fv5);
    fflush (stdout);
    if (terminal_share_colour_snapshot (t5, fv5, 40, 12, &snap5))
      {
        glong prompt_i = -1;
        for (i = 0; i < 12; i++)
          {
            char label[32];
            snprintf (label, sizeof (label), "flood-colour row %d", i);
            print_row (label, &snap5[i]);
            if (snap5[i].text != NULL
                && strstr (snap5[i].text, "ls --color") != NULL)
              prompt_i = i;
          }
        /* Diagnostic: which absolute base actually holds the
         * prompt row?  Probe get_text_range at first_visible+i
         * and around abs_row. */
        if (prompt_i >= 0)
          {
            glong cand;
            for (cand = fv5 - 2; cand <= fv5 + 2; cand++)
              {
                gchar *dt = vte_terminal_get_text_range (
                    t5, cand + prompt_i, 0, cand + prompt_i, 40,
                    NULL, NULL, NULL);
                printf ("flood-colour diag base=%ld row text=[%s]\n",
                        cand, dt ? dt : "(NULL)");
                g_free (dt);
              }
            for (cand = abs5 - 13; cand <= abs5; cand++)
              {
                gchar *dt = vte_terminal_get_text_range (
                    t5, cand, 0, cand, 40, NULL, NULL, NULL);
                if (dt != NULL && strstr (dt, "ls --color") != NULL)
                  printf ("flood-colour diag prompt at abs row %ld "
                          "(base %ld)\n", cand, cand - prompt_i);
                g_free (dt);
              }
            fflush (stdout);
          }
        r = find_row_text (snap5, 12, "ls --color");
        check (r != NULL && run_fg_dominant (r, 'g'),
               "flood-colour: prompt green fg kept after flood");
        r = find_row_text (snap5, 12, "run.sh");
        check (r != NULL && run_fg_dominant (r, 'g'),
               "flood-colour: ls run.sh green fg kept after flood");
        r = find_row_text (snap5, 12, "file.zip");
        check (r != NULL && run_fg_dominant (r, 'r'),
               "flood-colour: ls file.zip red fg kept after flood");
        terminal_share_colour_snapshot_free (snap5, 12);
        snap5 = NULL;
      }
    else
      check (0, "flood-colour snapshot returned TRUE");
    gtk_widget_destroy (win5);
    pump ();
  }

  /* Cursor below prompt (2026-12-22 screenshot: prompt at grid
   * row ~13, cursor ~8 rows below it, blank rows between, after
   * bg-fill+autowrap install with host restart).  Cases A-E above
   * proved adjustment == first visible row for steady state.
   * Suspects now: attach-time resize (host grid shrinks to remote
   * size via vte_terminal_set_size), resize back, large
   * scrollback, scrolled-up view with new output.  Print geometry,
   * prompt index in snapshot, raw (unclamped) and clamped
   * cursor_row for each.  Hard-check prompt index == cursor_row
   * only where the prompt is in the snapshot; where it is not,
   * print NOTE with the shape (that shape itself is evidence). */
  {
    GtkWidget *win5 = gtk_window_new (GTK_WINDOW_TOPLEVEL);
    GtkWidget *tw5 = vte_terminal_new ();
    VteTerminal *t5 = VTE_TERMINAL (tw5);
    int i;

    vte_terminal_set_size (t5, 80, 24);
    vte_terminal_set_scrollback_lines (t5, 10000);
    gtk_container_add (GTK_CONTAINER (win5), tw5);
    gtk_widget_show_all (win5);
    pump ();
    /* expected cursor row override for cases where the needle
     * line is not the cursor line; -2 = use prompt_idx */
    glong cursor2_expected = -2;

#define CURSOR_CASE2(label, needle)                                   \
    do {                                                              \
      GtkAdjustment *a5 = gtk_scrollable_get_vadjustment (            \
          GTK_SCROLLABLE (t5));                                       \
      glong col5 = -1, abs5 = -1, fv5, raw5, crow5, pidx5 = -1;       \
      glong cols5 = vte_terminal_get_column_count (t5);               \
      glong rows5 = vte_terminal_get_row_count (t5);                  \
      TerminalShareColourRow *snap5 = NULL;                           \
      pump ();                                                        \
      cols5 = vte_terminal_get_column_count (t5);                     \
      rows5 = vte_terminal_get_row_count (t5);                        \
      vte_terminal_get_cursor_position (t5, &col5, &abs5);            \
      fv5 = a5 ? (glong) gtk_adjustment_get_value (a5) : 0;           \
      if (fv5 < 0) fv5 = 0;                                           \
      if (fv5 > abs5) fv5 = abs5;                                     \
      raw5 = abs5 - fv5;                                              \
      crow5 = terminal_share_cursor_visible_row (                     \
          t5, cols5, rows5,                                           \
          raw5 < 0 ? 0 : raw5 > rows5 - 1 ? rows5 - 1 : raw5);        \
      if (terminal_share_colour_snapshot (t5, fv5, cols5, rows5,      \
                                          &snap5))                    \
        {                                                             \
          glong r5;                                                   \
          for (r5 = 0; r5 < rows5; r5++)                              \
            if (snap5[r5].text != NULL                                \
                && strstr (snap5[r5].text, needle) != NULL)           \
              pidx5 = r5;                                             \
          printf ("cursor2-case %s: grid=%ldx%ld adj value=%.3f "     \
                  "upper=%.3f page=%.3f abs_row=%ld col=%ld "         \
                  "first_visible=%ld raw_row=%ld cursor_row=%ld "     \
                  "prompt_idx=%ld\n",                                 \
                  label, cols5, rows5,                                \
                  a5 ? gtk_adjustment_get_value (a5) : -1.0,          \
                  a5 ? gtk_adjustment_get_upper (a5) : -1.0,          \
                  a5 ? gtk_adjustment_get_page_size (a5) : -1.0,      \
                  abs5, col5, fv5, raw5, crow5, pidx5);                \
          for (r5 = 0; r5 < rows5; r5++)                              \
            printf ("  snap2[%ld]=[%.60s]%s%s\n", r5,                 \
                    snap5[r5].text ? snap5[r5].text : "(null)",       \
                    r5 == crow5 ? "  <-- cursor_row" : "",            \
                    r5 == pidx5 ? "  <-- prompt" : "");               \
          if (cursor2_expected != -2)                                 \
            check (crow5 == cursor2_expected,                         \
                   "cursor2: cursor_row == expected (" label ")");    \
          else if (pidx5 >= 0)                                        \
            check (pidx5 == crow5,                                    \
                   "cursor2: prompt_idx == cursor_row (" label ")");  \
          else                                                        \
            note ("cursor2: prompt not in snapshot (" label ")");     \
          cursor2_expected = -2;                                      \
          terminal_share_colour_snapshot_free (snap5, rows5);         \
        }                                                             \
      else                                                            \
        check (0, "cursor2 snapshot TRUE (" label ")");               \
      fflush (stdout);                                                \
    } while (0)

    /* F: scrollback + prompt at bottom of 80x24, then shrink rows
     * to 12 as attach to a shorter remote does. */
    for (i = 0; i < 100; i++)
      {
        char buf[32];
        snprintf (buf, sizeof (buf), "HIST%03d\r\n", i);
        vte_terminal_feed (t5, buf, -1);
      }
    vte_terminal_feed (t5, "PROMPTF$ ", -1);
    CURSOR_CASE2 ("pre-shrink-rows", "PROMPTF$");
    vte_terminal_set_size (t5, 80, 12);
    pump ();
    CURSOR_CASE2 ("shrink-rows-24-to-12", "PROMPTF$");

    /* G: grow rows back to 24 (remote taller / detach restore). */
    vte_terminal_set_size (t5, 80, 24);
    pump ();
    CURSOR_CASE2 ("grow-rows-12-to-24", "PROMPTF$");

    /* H: long wrapped history, shrink cols 80 -> 40 (narrower
     * remote), then grow back. */
    vte_terminal_feed (t5, "\r\n", -1);
    for (i = 0; i < 40; i++)
      {
        char buf[96];
        snprintf (buf, sizeof (buf),
                  "LONG%02d-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                  "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n", i);
        vte_terminal_feed (t5, buf, -1);
      }
    vte_terminal_feed (t5, "PROMPTH$ ", -1);
    CURSOR_CASE2 ("pre-shrink-cols", "PROMPTH$");
    vte_terminal_set_size (t5, 40, 24);
    pump ();
    CURSOR_CASE2 ("shrink-cols-80-to-40", "PROMPTH$");
    vte_terminal_set_size (t5, 80, 24);
    pump ();
    CURSOR_CASE2 ("grow-cols-40-to-80", "PROMPTH$");

    /* I: scrolled up 8, then new output arrives while scrolled. */
    {
      GtkAdjustment *a5 = gtk_scrollable_get_vadjustment (
          GTK_SCROLLABLE (t5));
      if (a5 != NULL)
        gtk_adjustment_set_value (a5,
                                  gtk_adjustment_get_value (a5) - 8);
    }
    pump ();
    cursor2_expected = 24;
    CURSOR_CASE2 ("scrolled-up-8", "PROMPTH$");
    vte_terminal_feed (t5, "\r\nNEWOUT1\r\nNEWOUT2\r\nPROMPTI$ ", -1);
    cursor2_expected = 24;
    CURSOR_CASE2 ("scrolled-up-8-new-output", "PROMPTI$");
    {
      GtkAdjustment *a5 = gtk_scrollable_get_vadjustment (
          GTK_SCROLLABLE (t5));
      if (a5 != NULL)
        gtk_adjustment_set_value (a5, gtk_adjustment_get_upper (a5));
    }
    pump ();
    CURSOR_CASE2 ("back-to-bottom", "PROMPTI$");

    /* J: large scrollback, 10000 lines. */
    for (i = 0; i < 10000; i++)
      {
        char buf[32];
        snprintf (buf, sizeof (buf), "BIG%05d\r\n", i);
        vte_terminal_feed (t5, buf, -1);
      }
    vte_terminal_feed (t5, "PROMPTJ$ ", -1);
    CURSOR_CASE2 ("large-scrollback", "PROMPTJ$");
    vte_terminal_set_size (t5, 80, 12);
    pump ();
    CURSOR_CASE2 ("large-scrollback-shrink-rows", "PROMPTJ$");
    vte_terminal_set_size (t5, 40, 12);
    pump ();
    CURSOR_CASE2 ("large-scrollback-shrink-cols", "PROMPTJ$");

    /* K: scrollback cap trimming desync (2026-12-22 evidence:
     * large-scrollback abs_row=10184, upper=10000, raw_row=208,
     * clamp to bottom row coincidentally correct; a set_size call
     * renumbered abs_row to 9999).  Cursor above bottom and
     * alt-screen input row are where clamp lands wrong. */
    vte_terminal_set_size (t5, 80, 24);
    pump ();
    CURSOR_CASE2 ("full-scrollback-bottom", "PROMPTJ$");
    vte_terminal_feed (t5, "\x1b[8A", -1); /* cursor 8 above bottom */
    cursor2_expected = 15;
    CURSOR_CASE2 ("full-scrollback-cursor-up-8", "PROMPTJ$");
    vte_terminal_feed (t5, "\x1b[8B", -1);
    vte_terminal_set_size (t5, 80, 24); /* same size: realign? */
    pump ();
    CURSOR_CASE2 ("full-scrollback-set-size-same", "PROMPTJ$");
    for (i = 0; i < 100; i++)
      {
        char buf[32];
        snprintf (buf, sizeof (buf), "MORE%03d\r\n", i);
        vte_terminal_feed (t5, buf, -1);
      }
    vte_terminal_feed (t5, "PROMPTK$ ", -1);
    CURSOR_CASE2 ("full-scrollback-more-output", "PROMPTK$");

    /* L: alt screen over full scrollback, cursor on input row
     * rows-2 (Claude console shape: input second from bottom,
     * status row below). */
    vte_terminal_feed (t5, "\x1b[?1049h", -1);
    vte_terminal_feed (t5, "\x1b[23;1H> INPUT", -1);
    vte_terminal_feed (t5, "\x1b[24;1HSTATUS", -1);
    vte_terminal_feed (t5, "\x1b[23;3H", -1);
    CURSOR_CASE2 ("alt-full-scrollback-input-row", "INPUT");
    vte_terminal_set_size (t5, 80, 24);
    pump ();
    CURSOR_CASE2 ("alt-set-size-same", "INPUT");
    vte_terminal_feed (t5, "\x1b[?1049l", -1);
    CURSOR_CASE2 ("alt-exit-full-scrollback", "PROMPTK$");

    /* M: actual allocation resize (window resize, as host window
     * resize on attach/zoom does), shrink rows 24 -> 12. */
    {
      glong cw = vte_terminal_get_char_width (t5);
      glong ch = vte_terminal_get_char_height (t5);
      printf ("cursor2-case char-size: %ldx%ld\n", cw, ch);
      if (cw > 0 && ch > 0)
        gtk_window_resize (GTK_WINDOW (win5), 80 * cw, 12 * ch);
    }
    pump ();
    CURSOR_CASE2 ("window-resize-rows-12", "PROMPTK$");

    /* N: alt abs_row formula probes + set_size realign after
     * desync + a11y caret + property list.  Print-only evidence. */
    {
      GObjectClass *klass = G_OBJECT_GET_CLASS (t5);
      guint nprops = 0, pi;
      GParamSpec **props = g_object_class_list_properties (klass,
                                                           &nprops);
      printf ("cursor2-probe properties:");
      for (pi = 0; pi < nprops; pi++)
        printf (" %s", g_param_spec_get_name (props[pi]));
      printf ("\n");
      g_free (props);
    }
    /* desync again, then set_size same size */
    for (i = 0; i < 50; i++)
      {
        char buf[32];
        snprintf (buf, sizeof (buf), "DESYNC%02d\r\n", i);
        vte_terminal_feed (t5, buf, -1);
      }
    vte_terminal_feed (t5, "PROMPTN$ ", -1);
    CURSOR_CASE2 ("desync-again", "PROMPTN$");
    vte_terminal_set_size (t5, 79, 11);
    pump ();
    CURSOR_CASE2 ("desync-set-size-same-grid", "PROMPTN$");
    /* a11y caret */
    {
      AtkObject *acc = gtk_widget_get_accessible (tw5);
      printf ("cursor2-probe accessible=%p is_text=%d\n",
              (void *) acc,
              acc != NULL && ATK_IS_TEXT (acc) ? 1 : 0);
      if (acc != NULL && ATK_IS_TEXT (acc))
        {
          gchar *txt = atk_text_get_text (ATK_TEXT (acc), 0, -1);
          printf ("cursor2-probe caret=%d text_len=%lu\n",
                  atk_text_get_caret_offset (ATK_TEXT (acc)),
                  txt ? (unsigned long) strlen (txt) : 0UL);
          g_free (txt);
        }
    }
    /* alt cursor at several rows over full scrollback */
    {
      glong cw = vte_terminal_get_char_width (t5);
      glong ch = vte_terminal_get_char_height (t5);
      if (cw > 0 && ch > 0)
        gtk_window_resize (GTK_WINDOW (win5), 80 * cw, 24 * ch);
    }
    pump ();
    vte_terminal_feed (t5, "\x1b[?1049h", -1);
    vte_terminal_feed (t5, "\x1b[6;1HROW5INPUT", -1);
    vte_terminal_feed (t5, "\x1b[6;3H", -1);
    CURSOR_CASE2 ("alt-full-row5", "ROW5INPUT");
    vte_terminal_feed (t5, "\x1b[1;1HROW0INPUT", -1);
    vte_terminal_feed (t5, "\x1b[1;3H", -1);
    CURSOR_CASE2 ("alt-full-row0", "ROW0INPUT");
    vte_terminal_feed (t5, "\x1b[?1049l", -1);
    pump ();
    /* alt over small (not full) scrollback, and over none */
    vte_terminal_reset (t5, TRUE, TRUE);
    pump ();
    for (i = 0; i < 50; i++)
      {
        char buf[32];
        snprintf (buf, sizeof (buf), "SMALL%02d\r\n", i);
        vte_terminal_feed (t5, buf, -1);
      }
    vte_terminal_feed (t5, "PROMPTS$ ", -1);
    CURSOR_CASE2 ("small-scrollback-bottom", "PROMPTS$");
    vte_terminal_feed (t5, "\x1b[?1049h\x1b[23;1H> INPUTS"
                           "\x1b[24;1HSTATUS\x1b[23;3H", -1);
    cursor2_expected = 22;
    CURSOR_CASE2 ("alt-small-scrollback-input-row", "INPUTS");
    vte_terminal_feed (t5, "\x1b[?1049l", -1);
    vte_terminal_reset (t5, TRUE, TRUE);
    pump ();
    vte_terminal_feed (t5, "PROMPT0$ ", -1);
    vte_terminal_feed (t5, "\x1b[?1049h\x1b[23;1H> INPUT0"
                           "\x1b[24;1HSTATUS\x1b[23;3H", -1);
    cursor2_expected = 22;
    CURSOR_CASE2 ("alt-no-scrollback-input-row", "INPUT0");
    vte_terminal_feed (t5, "\x1b[?1049l", -1);
    pump ();

    /* O: a11y caret as cursor-row source.  Print caret offset,
     * text, and derived row (newlines before caret) in alt input
     * row, normal bottom, cursor-up, scrolled-up states. */
#define A11Y_PROBE(label)                                             \
    do {                                                              \
      AtkObject *acc = gtk_widget_get_accessible (tw5);               \
      pump ();                                                        \
      if (acc != NULL && ATK_IS_TEXT (acc))                           \
        {                                                             \
          gchar *txt = atk_text_get_text (ATK_TEXT (acc), 0, -1);     \
          gint caret = atk_text_get_caret_offset (ATK_TEXT (acc));    \
          gint r = 0, k;                                              \
          if (txt != NULL)                                            \
            for (k = 0; k < caret && txt[k] != '\0'; k++)             \
              if (txt[k] == '\n') r++;                                \
          printf ("a11y-probe %s: caret=%d derived_row=%d "           \
                  "text=[%.200s]\n", label, caret, r,                 \
                  txt ? txt : "(null)");                              \
          g_free (txt);                                               \
        }                                                             \
      else                                                            \
        printf ("a11y-probe %s: no atk text\n", label);               \
      fflush (stdout);                                                \
    } while (0)
    vte_terminal_reset (t5, TRUE, TRUE);
    pump ();
    for (i = 0; i < 50; i++)
      {
        char buf[32];
        snprintf (buf, sizeof (buf), "A11Y%02d\r\n", i);
        vte_terminal_feed (t5, buf, -1);
      }
    vte_terminal_feed (t5, "PROMPTA$ ", -1);
    A11Y_PROBE ("normal-bottom");
    vte_terminal_feed (t5, "\x1b[8A", -1);
    A11Y_PROBE ("normal-cursor-up-8");
    vte_terminal_feed (t5, "\x1b[8B", -1);
    {
      GtkAdjustment *a5 = gtk_scrollable_get_vadjustment (
          GTK_SCROLLABLE (t5));
      if (a5 != NULL)
        gtk_adjustment_set_value (a5,
                                  gtk_adjustment_get_value (a5) - 5);
    }
    A11Y_PROBE ("normal-scrolled-up-5");
    {
      GtkAdjustment *a5 = gtk_scrollable_get_vadjustment (
          GTK_SCROLLABLE (t5));
      if (a5 != NULL)
        gtk_adjustment_set_value (a5, gtk_adjustment_get_upper (a5));
    }
    pump ();
    vte_terminal_feed (t5, "\x1b[?1049h\x1b[22;1H> INPUTA"
                           "\x1b[23;1HSTATUS\x1b[22;3H", -1);
    A11Y_PROBE ("alt-input-row");
    CURSOR_CASE2 ("alt-a11y-input-row", "INPUTA");
    vte_terminal_feed (t5, "\x1b[?1049l", -1);
    pump ();
    /* wrapped lines: visual rows vs a11y text lines */
    vte_terminal_reset (t5, TRUE, TRUE);
    pump ();
    for (i = 0; i < 10; i++)
      vte_terminal_feed (t5, "WRAP-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                             "\r\n", -1);
    vte_terminal_feed (t5, "PROMPTW$ ", -1);
    A11Y_PROBE ("wrapped-lines");
    CURSOR_CASE2 ("wrapped-lines", "PROMPTW$");
    /* unicode before cursor: caret offset units */
    vte_terminal_feed (t5, "\r\n\xe4\xb8\xad\xe6\x96\x87\xe4\xb8\xad"
                           "\xe6\x96\x87 PROMPTU$ ", -1);
    A11Y_PROBE ("unicode-prompt");
    CURSOR_CASE2 ("unicode-prompt", "PROMPTU$");
    /* hidden cursor */
    vte_terminal_feed (t5, "\x1b[?25l", -1);
    A11Y_PROBE ("hidden-cursor");
    vte_terminal_feed (t5, "\x1b[?25h", -1);
#undef A11Y_PROBE

    gtk_widget_destroy (win5);
    pump ();
#undef CURSOR_CASE2
  }

  /* Resize classification (2026-12-22 live: maximized host,
   * smaller remote, host ended much smaller than remote and was
   * not restored on detach).  Simulate the server state machine:
   * pending stays TRUE through intermediate geometry steps until
   * the target is reached or the deadline passes. */
  {
    const gint64 t0 = 1000000;
    const gint64 deadline =
        t0 + TERMINAL_SHARE_REMOTE_RESIZE_SETTLE_US;
    /* target 120x35, maximized grid was 200x50 */
    check (terminal_share_classify_size_change (
               TRUE, 120, 35, TRUE, t0, deadline, 80, 24)
               == TERMINAL_SHARE_SIZE_REMOTE_INTERMEDIATE,
           "resize: unmaximize intermediate 80x24 not local");
    check (terminal_share_classify_size_change (
               TRUE, 120, 35, TRUE, t0 + 100000, deadline, 90, 30)
               == TERMINAL_SHARE_SIZE_REMOTE_INTERMEDIATE,
           "resize: second intermediate step not local");
    check (terminal_share_classify_size_change (
               TRUE, 120, 35, TRUE, t0 + 200000, deadline, 120, 35)
               == TERMINAL_SHARE_SIZE_REMOTE_SETTLED,
           "resize: reaching target settles");
    check (terminal_share_classify_size_change (
               TRUE, 120, 35, FALSE, t0 + 300000, deadline, 130, 35)
               == TERMINAL_SHARE_SIZE_LOCAL,
           "resize: local drag after settle is local");
    check (terminal_share_classify_size_change (
               TRUE, 120, 35, TRUE, deadline + 1, deadline, 80, 24)
               == TERMINAL_SHARE_SIZE_LOCAL,
           "resize: change after settle deadline is local");
    check (terminal_share_classify_size_change (
               FALSE, 0, 0, FALSE, t0, deadline, 100, 40)
               == TERMINAL_SHARE_SIZE_LOCAL,
           "resize: no remote target is local");
    check (terminal_share_classify_size_change (
               TRUE, 120, 35, FALSE, t0, deadline, 120, 35)
               == TERMINAL_SHARE_SIZE_REMOTE_SETTLED,
           "resize: at target without pending is settled");
    /* Deadline extension while actively retrying (2026-12-22
     * live: RESIZE 209x45, target 190x42, host landed at the
     * default 80x23 geometry).  Each retry pushes the settle
     * deadline out, hard-capped, so intermediate geometry is
     * never classified local mid-sequence. */
    {
      const gint64 hard = t0 + TERMINAL_SHARE_REMOTE_RESIZE_HARD_US;
      gint64 extended = terminal_share_extend_settle_deadline (
          deadline - 100000, deadline, hard);
      check (extended == deadline - 100000
                             + TERMINAL_SHARE_REMOTE_RESIZE_SETTLE_US,
             "resize: retry extends settle deadline");
      check (terminal_share_classify_size_change (
                 TRUE, 190, 42, TRUE, deadline + 1000000, extended,
                 80, 23)
                 == TERMINAL_SHARE_SIZE_REMOTE_INTERMEDIATE,
             "resize: default 80x23 intermediate, not local, "
             "while retrying");
      check (terminal_share_extend_settle_deadline (
                 hard - 100000, extended, hard) == hard,
             "resize: extension hard-capped");
      check (terminal_share_extend_settle_deadline (
                 t0, deadline, hard) == deadline,
             "resize: extension never shrinks deadline");
    }
    /* Fullscreen attach (live 2026-12-22): host fullscreen
     * 190x53, target 190x42, landings 190x43 and 190x49,
     * detach ended maximized 190x49 not fullscreen. */
    check (terminal_share_should_record_restore_state (FALSE),
           "resize: restore state recorded first unmaximize");
    check (!terminal_share_should_record_restore_state (TRUE),
           "resize: restore state never re-recorded");
    check (terminal_share_should_defend_remote_target (
               FALSE, TRUE, TRUE, 190, 53, 190, 42),
           "resize: menu fullscreen while attached defended");
    check (terminal_share_should_defend_remote_target (
               FALSE, TRUE, TRUE, 190, 49, 190, 42),
           "resize: maximize while attached defended");
    check (!terminal_share_should_defend_remote_target (
               FALSE, TRUE, TRUE, 190, 42, 190, 42),
           "resize: maximized at target left alone");
    check (!terminal_share_should_defend_remote_target (
               FALSE, TRUE, FALSE, 190, 49, 190, 42),
           "resize: plain local drag not defended");
    check (!terminal_share_should_defend_remote_target (
               TRUE, TRUE, TRUE, 190, 53, 190, 42),
           "resize: after local resize, no defend");
    /* Incremental pixel size: 43-row landing, char height 20,
     * window 1000px -> exactly one row less for 42. */
    check (terminal_share_target_pixel_size (1000, 20, 43, 42)
               == 980,
           "resize: incremental px corrects 43 -> 42 rows");
    check (terminal_share_target_pixel_size (1000, 20, 49, 42)
               == 860,
           "resize: incremental px 49 -> 42 rows");
    check (terminal_share_target_pixel_size (1000, 9, 80, 190)
               == 1990,
           "resize: incremental px 80 -> 190 cols");
    /* Host capacity ceiling (live 2026-12-22: side-menu host
     * 80x23 stuck at 80x23 for a 209x45 remote; maximized
     * 190x49 host fine).  Work area 1920x1040, char 10x20,
     * chrome 20x60: capacity 190x49 from a small window. */
    check (terminal_share_capacity_cells (1920, 20, 10, 80) == 190,
           "resize: capacity cols from small window");
    check (terminal_share_capacity_cells (1040, 60, 20, 23) == 49,
           "resize: capacity rows from small window");
    check (terminal_share_capacity_cells (1920, 20, 10, 190) == 190,
           "resize: capacity maximized unchanged");
    check (terminal_share_capacity_cells (1040, 60, 20, 53) == 53,
           "resize: fullscreen grid past work area kept");
    check (terminal_share_capacity_cells (1920, 20, 0, 80) == 80,
           "resize: capacity invalid char falls back");
    check (terminal_share_capacity_cells (100, 200, 10, 80) == 80,
           "resize: capacity chrome past work falls back");
  }

  printf ("COLOUR IMPL TEST RESULT: %s (%d failures, %d notes)\n",
          failures == 0 ? "PASS" : "FAIL", failures, notes);
  return failures == 0 ? 0 : 1;
}
