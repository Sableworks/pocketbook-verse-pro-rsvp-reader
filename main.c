#include "inkview.h"
#include "sable_mark.h"
#include "game_logo.h"

/* Starsze inkview.h nie definiują KEY_HOME — na nowszych firmware to 0x1a */
#ifndef KEY_HOME
#define KEY_HOME 0x1a
#endif

#include <zip.h>

#include <libxml/HTMLparser.h>
#include <libxml/HTMLtree.h>
#include <libxml/parser.h>
#include <libxml/tree.h>

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

// RSVP
#define RSVP_TIMER_NAME "rsvp_tick"

/* User-visible app name (binary stays rsvp.app) */
#define APP_DISPLAY_NAME "RSVP Reader"
#define SPLASH_TIMER_NAME "rsvp_splash"
#define SPLASH_BRAND_MS 800
#define SPLASH_GAME_MS 900

// UI / rendering
#define WORD_FONT_SIZE 48
#define UI_FONT_SIZE 22
#define BROWSE_FONT_SIZE 32
#define BROWSE_TITLE_SIZE 28
#define BROWSE_ROW_H 72
#define BROWSE_HEADER_H 88
#define BROWSE_FOOTER_H 48
#define ORP_RATIO_NUM 35  // 0.35
#define ORP_RATIO_DEN 100
#define WORD_PAD_PX 10
#define TOP_BAR_H 64
#define CTRL_BAR_H 160
#define FOOTER_WORDS 5
#define FOOTER_H_PX CTRL_BAR_H
#define MENU_W_PX 300
#define MENU_H_PX 220

/* Pause screen (full layout). Word band keeps the same RSVP font/focal as play. */
#define PAUSE_CTRL_H 108
#define PAUSE_PROG_H 92
#define PAUSE_MARGIN 16
#define PAUSE_PLAY_SIZE 76
/* Library/title bar matches WPM/Chapter control box height (ctrl pad 16 each side). */
#define PAUSE_TOP_H (PAUSE_CTRL_H - 2 * PAUSE_MARGIN)

/* One active PocketBook .dic at a time (SDK holds the index; we cache one result). */
#define DICT_NAME_MAX 128
#define DICT_HEAD_MAX 256
#define DICT_TRANS_MAX 1800
#define DICT_QUERY_MAX 192
#define DICT_BAR_H 168 /* legacy full-dict panel chrome */
#define DICT_PICK_MIN_W 120
#define DICT_PICK_MAX_W 180

// WPM (słowa/min) — prosty timer jak v1.0 (bez grupowania / twardego flooru e-ink)
#define WPM_DEFAULT 150
#define WPM_STEP 10
#define WPM_SWIPE_STEP 10
#define WPM_MIN 30
#define WPM_MAX 200 /* Kaleido 3: above ~200 WPM the panel cannot keep up */
#define CHAPTER_MAX 256

/* Wyłączone: okresowy Full/SoftUpdate w play powodował „ścinki”. */
#define WPM_BADGE_MS 2500
#define WPM_BADGE_TIMER "wpm_badge"
#define INI_KEY_WPM "wpm"
#define INI_KEY_DICT "dictionary"
#define SAVE_LINE_MAX 2048

// File dialog defaults
#define EPUB_EXT ".epub"
#define FILE_DIALOG_TITLE APP_DISPLAY_NAME ": choose EPUB"

// Save file
#define SAVE_FILE_NAME ".rsvp_saves.ini"

/* Kody błędów parse_epub_to_words (0 = OK, <0 = błąd) */
enum {
  PARSE_OK = 0,
  PARSE_ERR_OPEN = -1,
  PARSE_ERR_EMPTY = -2,
  PARSE_ERR_OOM = -3,
  PARSE_ERR_TRUNC = -4
};

typedef struct {
  const char *word; // wskaźnik do podłańcucha w g_text_buf (tokenizacja w miejscu)
  int width_px;
} WordEntry;

typedef struct {
  char *title;
  int word_idx; /* pierwsze słowo rozdziału */
} ChapterEntry;

enum {
  READER_MENU_NONE = 0,
  READER_MENU_WPM = 2,
  READER_MENU_CHAPTERS = 3,
  READER_MENU_DICT = 4,
  READER_MENU_DICT_PICK = 5
};

static struct {
  // Screen
  int sw;
  int sh;

  ifont *font_word;
  ifont *font_ui;
  ifont *font_browse;
  ifont *font_browse_title;
  ifont *font_credit;
  int word_text_h;
  int ui_text_h;
  int browse_text_h;

  // Data
  char *epub_path;
  char *text_buf; // surowy tekst (tokenizowany in-place)
  WordEntry *words;
  int word_count;

  ChapterEntry *chapters;
  int chapter_count;

  int next_word_idx;    // indeks "następnego słowa do odczytania" (może być == word_count przy EOF)
  int display_word_idx; // indeks słowa narysowanego na ekranie (preview/odczyt)
  int rect_valid;
  int last_rect_x, last_rect_y, last_rect_w, last_rect_h;

  // Playback
  int playing;
  int reader_menu; /* READER_MENU_* */
  int chrome_visible; /* jak w PB: paski góra/dół po tapnięciu */
  int wpm;

  int pointer_down_y;
  int pointer_down_valid;

  // File dialog / mini-eksplorator (własny UI pod dotyk)
  int file_dialog_opened;
  int file_selected;
  char selected_epub_path[1024];
  int browse_active;
  int browse_scroll;
  int browse_sel; /* podświetlony wiersz (przyciski ◄►) */
  int browse_row_h;
  int browse_header_h;

  /* Lista rozdziałów */
  int chapter_scroll;
  int chapter_sel;

  int words_since_full;
  int wpm_badge_on;
  int last_parse_err;

  /* Splash: Sableworks, then the program logo. Tap or a key skips ahead. */
  int splash_active;
  int splash_phase;

  /* Dictionary: one OpenDictionary session; LookupWord result copied locally */
  char dict_name[DICT_NAME_MAX];
  int dict_open;
  char dict_query[DICT_QUERY_MAX];
  char dict_head[DICT_HEAD_MAX];
  char dict_trans[DICT_TRANS_MAX];
  int dict_found;
  int dict_scroll;
  int dict_sel;
  char **dict_list; /* EnumDictionaries(); system-owned, do not free */
  int dict_count;
  int dict_pick_from_panel; /* 1 = return to full dict view after picker */

  /* Pause-screen hit targets (filled by render_pause_screen) */
  int pause_lib_x1;
  int pause_word_y0, pause_word_y1; /* tap-to-play band (above dict card) */
  int pause_dict_x0, pause_dict_y0, pause_dict_x1, pause_dict_y1;
  int pause_wpm_x0, pause_wpm_y0, pause_wpm_x1, pause_wpm_y1;
  int pause_play_x0, pause_play_y0, pause_play_x1, pause_play_y1;
  int pause_chap_x0, pause_chap_y0, pause_chap_x1, pause_chap_y1;
} g;

static void free_book_data(void);
static void render_word_at_preview(void);
static void render_footer(void);
static void restart_timer(void);
static void set_playing(int enable, int from_menu);
static void advance_and_render_one_word(void);
static void open_menu(void);
static void close_menu(void);
static void menu_redraw(void);
static void stop_playback_timer(void);
static void leave_book_to_browser(void);
static void open_chapter_picker(void);
static void draw_chapter_picker(void);
static void jump_to_chapter(int chap_idx);
static void jump_relative_chapter(int delta);
static void jump_to_book_start(void);
static void show_browser_list(void);
static void save_progress(void);
static void save_wpm(void);
static void save_dictionary_pref(void);
static void load_wpm(void);
static void load_dictionary_pref(void);
static void load_progress_and_set_next_index(void);
static void dict_close(void);
static void dict_refresh_list(void);
static int dict_ensure_open(void);
static int dict_set_active(const char *name);
static void dict_lookup_current(void);
static void open_dictionary_panel(void);
static void draw_dictionary_panel(void);
static void close_dictionary_panel(void);
static void open_dict_picker(int from_panel);
static void draw_dict_picker(void);
static void dict_step_word(int delta);
static void pause_step_word(int delta);
static void render_dict_pause_bar(void);
static void dict_refresh_for_preview(void);
static int dict_picker_width(void);
static void render_pause_screen(void);
static int pause_hit(int x, int y, int x0, int y0, int x1, int y1);
static int parse_epub_to_words(const char *path);
static int current_chapter_index(void);
static int pause_options_on(void);
static int pause_panel_h(void);
static void OpenFileDialog(void);
static void draw_splash(void);
static void splash_finish(void);
static void splash_advance(void);
static void splash_timer(void);
static void init_splash_logos(void);
static void render_pause_options(void);
static void show_wpm_badge(void);
static void clear_wpm_badge(void);
static void clamp_wpm(void);
static void wpm_badge_timer(void);

// Helpers
static int is_word_char(unsigned char c) {
  /* ASCII litery/cyfry + apostrof; bajty UTF-8 (>=0x80) też w słowie (PL: ąęć itd.) */
  if (isalnum(c) || c == '\'' || c == '-' ) return 1;
  if (c >= 0x80) return 1;
  return 0;
}

static const char *path_basename(const char *p) {
  const char *slash = strrchr(p, '/');
  return slash ? (slash + 1) : p;
}

static int ends_with_caseinsensitive(const char *s, const char *suffix) {
  size_t ls = strlen(s);
  size_t lfx = strlen(suffix);
  if (ls < lfx) return 0;
  s += (ls - lfx);
  for (size_t i = 0; i < lfx; i++) {
    if (tolower((unsigned char)s[i]) != tolower((unsigned char)suffix[i])) return 0;
  }
  return 1;
}

static void safe_strncpy(char *dst, size_t dstsz, const char *src) {
  if (!dst || dstsz == 0) return;
  strncpy(dst, src, dstsz - 1);
  dst[dstsz - 1] = '\0';
}

// HTML -> text (libxml2)
static void html_collect_text_recursive(xmlNode *node, int skip_head, int skip_style, xmlBuffer *out) {
  for (; node; node = node->next) {
    if (node->type == XML_ELEMENT_NODE) {
      const char *name = (const char *)node->name;

      // Całkowicie ignoruj <head> i <style>
      if (name && strcmp(name, "head") == 0) {
        html_collect_text_recursive(node->children, 1, skip_style, out);
        continue;
      }
      if (name && strcmp(name, "style") == 0) {
        html_collect_text_recursive(node->children, skip_head, 1, out);
        continue;
      }

      // Dodatkowo: skrypt/noscript traktujemy jako "niewidoczne"
      if (!skip_head && !skip_style && name && (strcmp(name, "script") == 0 || strcmp(name, "noscript") == 0)) {
        html_collect_text_recursive(node->children, 1, skip_style, out);
        continue;
      }
      html_collect_text_recursive(node->children,
                                  skip_head,
                                  skip_style,
                                  out);
      continue;
    }

    if (node->type == XML_TEXT_NODE) {
      if (skip_head || skip_style) continue;
      xmlChar *content = xmlNodeGetContent(node);
      if (!content) continue;
      // Wyczyść whitespace na brzegach; zachowaj pojedynczą spację jako separator.
      const char *c = (const char *)content;
      int has_non_ws = 0;
      for (; *c; c++) {
        if (!isspace((unsigned char)*c)) {
          has_non_ws = 1;
          break;
        }
      }
      if (has_non_ws) {
        if (xmlBufferLength(out) > 0) xmlBufferAdd(out, (const xmlChar *)" ", 1);
        xmlBufferCat(out, content);
      }
      xmlFree(content);
    }
  }
}

static char *html_extract_visible_text(const char *html_bytes, size_t html_size) {
  if (!html_bytes || html_size == 0) return NULL;

  xmlDoc *doc = htmlReadMemory(html_bytes, (int)html_size, NULL, NULL,
                                HTML_PARSE_NOERROR |
                                    HTML_PARSE_RECOVER |
                                    HTML_PARSE_NOWARNING);
  if (!doc) return NULL;

  xmlBuffer *out = xmlBufferCreate();
  if (!out) {
    xmlFreeDoc(doc);
    return NULL;
  }

  xmlNode *root = xmlDocGetRootElement(doc);
  html_collect_text_recursive(root, 0, 0, out);

  // Skopiuj do malloc (łatwiejsze zarządzanie pamięcią w aplikacji)
  char *result = (char *)malloc(xmlBufferLength(out) + 1);
  if (result) {
    memcpy(result, xmlBufferContent(out), xmlBufferLength(out));
    result[xmlBufferLength(out)] = '\0';
  }

  xmlBufferFree(out);
  xmlFreeDoc(doc);
  return result;
}

static int str_append(char **buf, size_t *cap, size_t *len, const char *s) {
  if (!s) return 1;
  size_t sl = strlen(s);
  if (*len + sl + 1 > *cap) {
    size_t new_cap = (*cap == 0) ? (sl + 1024) : (*cap * 2);
    while (new_cap < *len + sl + 1) new_cap *= 2;
    char *nb = (char *)realloc(*buf, new_cap);
    if (!nb) return 0;
    *buf = nb;
    *cap = new_cap;
  }
  memcpy(*buf + *len, s, sl);
  *len += sl;
  (*buf)[*len] = '\0';
  return 1;
}

static char *html_strip_tags_fallback(const char *html, size_t n) {
  if (!html || n == 0) return NULL;
  char *out = (char *)malloc(n + 1);
  if (!out) return NULL;
  size_t o = 0;
  int in_tag = 0;
  for (size_t i = 0; i < n; i++) {
    char c = html[i];
    if (c == '<') {
      in_tag = 1;
      continue;
    }
    if (c == '>') {
      in_tag = 0;
      if (o > 0 && out[o - 1] != ' ') out[o++] = ' ';
      continue;
    }
    if (in_tag) continue;
    if (c == '&') {
      /* proste entity */
      if (i + 5 <= n && strncmp(html + i, "&amp;", 5) == 0) {
        out[o++] = '&';
        i += 4;
        continue;
      }
      if (i + 4 <= n && strncmp(html + i, "&lt;", 4) == 0) {
        out[o++] = '<';
        i += 3;
        continue;
      }
      if (i + 4 <= n && strncmp(html + i, "&gt;", 4) == 0) {
        out[o++] = '>';
        i += 3;
        continue;
      }
      if (i + 6 <= n && strncmp(html + i, "&nbsp;", 6) == 0) {
        out[o++] = ' ';
        i += 5;
        continue;
      }
      continue;
    }
    out[o++] = c;
  }
  out[o] = '\0';
  return out;
}

static char *read_file_via_iv(const char *path, size_t *out_size) {
  if (out_size) *out_size = 0;
  if (!path) return NULL;

  FILE *f = iv_fopen(path, "rb");
  int used_iv = 1;
  if (!f) {
    f = fopen(path, "rb");
    used_iv = 0;
  }
  if (!f) return NULL;

  /* Rozmiar */
  size_t sz = 0;
  struct stat st;
  memset(&st, 0, sizeof(st));
  if (iv_stat(path, &st) == 0 && st.st_size > 0) {
    sz = (size_t)st.st_size;
  } else if (stat(path, &st) == 0 && st.st_size > 0) {
    sz = (size_t)st.st_size;
  } else {
    /* Seek — iv_fseek / fseek */
    if (used_iv) {
      if (iv_fseek(f, 0, SEEK_END) == 0) {
        long pos = iv_ftell(f);
        if (pos > 0) sz = (size_t)pos;
        iv_fseek(f, 0, SEEK_SET);
      }
    } else {
      if (fseek(f, 0, SEEK_END) == 0) {
        long pos = ftell(f);
        if (pos > 0) sz = (size_t)pos;
        fseek(f, 0, SEEK_SET);
      }
    }
  }

  if (sz == 0 || sz > 80 * 1024 * 1024) {
    if (used_iv) iv_fclose(f);
    else fclose(f);
    return NULL;
  }

  char *buf = (char *)malloc(sz + 1);
  if (!buf) {
    if (used_iv) iv_fclose(f);
    else fclose(f);
    return NULL;
  }

  size_t got = 0;
  while (got < sz) {
    size_t chunk = sz - got;
    if (chunk > 8192) chunk = 8192;
    int n;
    if (used_iv) n = iv_fread(buf + got, 1, (int)chunk, f);
    else n = (int)fread(buf + got, 1, chunk, f);
    if (n <= 0) break;
    got += (size_t)n;
  }

  if (used_iv) iv_fclose(f);
  else fclose(f);

  if (got == 0) {
    free(buf);
    return NULL;
  }
  buf[got] = '\0';
  if (out_size) *out_size = got;
  return buf;
}

static zip_t *epub_zip_open(const char *path, char **owned_buf) {
  *owned_buf = NULL;

  /* 1) Na PocketBooku standardowy open() bywa ślepy — czytamy przez iv_fopen. */
  size_t sz = 0;
  char *buf = read_file_via_iv(path, &sz);
  if (buf && sz > 0) {
    zip_error_t zerr;
    zip_error_init(&zerr);
    zip_source_t *src = zip_source_buffer_create(buf, (zip_uint64_t)sz, 1, &zerr);
    if (!src) {
      free(buf);
      zip_error_fini(&zerr);
    } else {
      /* freep=1: libzip zwolni buf przy zip_close */
      zip_t *za = zip_open_from_source(src, ZIP_RDONLY, &zerr);
      if (!za) {
        zip_source_free(src);
        /* buf już przejęty przez source? przy nieudanym open_from_source
           źródło trzeba zwolnić; freep mógł zwolnić buf — nie free ponownie */
        zip_error_fini(&zerr);
        buf = NULL;
      } else {
        *owned_buf = NULL; /* własność w zip */
        zip_error_fini(&zerr);
        return za;
      }
    }
  }

  /* 2) Fallback: zwykły zip_open (emulator / gdy iv nie zadziała) */
  int err = 0;
  zip_t *za = zip_open(path, ZIP_RDONLY, &err);
  return za;
}

static int entry_is_html(const char *name) {
  return ends_with_caseinsensitive(name, ".html") ||
         ends_with_caseinsensitive(name, ".xhtml") ||
         ends_with_caseinsensitive(name, ".htm");
}

static int media_type_is_html(const char *mt) {
  if (!mt || !mt[0]) return 0;
  if (strstr(mt, "html") != NULL) return 1;
  if (strcmp(mt, "application/xhtml+xml") == 0) return 1;
  return 0;
}

static void path_dirname_copy(const char *path, char *out, size_t outsz) {
  safe_strncpy(out, outsz, path ? path : "");
  char *slash = strrchr(out, '/');
  if (slash) *slash = '\0';
  else out[0] = '\0';
}

/* Połącz katalog bazowy z href (usuń ./ i uprość ../); wynik bez fragmentu # */
static void epub_resolve_href(const char *base_dir, const char *href, char *out, size_t outsz) {
  char tmp[1024];
  const char *h = href ? href : "";
  const char *hash = strchr(h, '#');
  size_t hlen = hash ? (size_t)(hash - h) : strlen(h);
  if (hlen >= sizeof(tmp)) hlen = sizeof(tmp) - 1;
  memcpy(tmp, h, hlen);
  tmp[hlen] = '\0';

  if (tmp[0] == '/') {
    safe_strncpy(out, outsz, tmp + 1);
    return;
  }

  char joined[1280];
  if (base_dir && base_dir[0]) {
    snprintf(joined, sizeof(joined), "%s/%s", base_dir, tmp);
  } else {
    safe_strncpy(joined, sizeof(joined), tmp);
  }

  char parts[32][96];
  int nparts = 0;
  const char *p = joined;
  while (*p && nparts < 32) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *start = p;
    while (*p && *p != '/') p++;
    size_t len = (size_t)(p - start);
    if (len == 1 && start[0] == '.') continue;
    if (len == 2 && start[0] == '.' && start[1] == '.') {
      if (nparts > 0) nparts--;
      continue;
    }
    if (len >= sizeof(parts[0])) len = sizeof(parts[0]) - 1;
    memcpy(parts[nparts], start, len);
    parts[nparts][len] = '\0';
    nparts++;
  }
  out[0] = '\0';
  for (int i = 0; i < nparts; i++) {
    if (i > 0) {
      size_t L = strlen(out);
      if (L + 1 < outsz) {
        out[L] = '/';
        out[L + 1] = '\0';
      }
    }
    size_t L = strlen(out);
    if (outsz > L) safe_strncpy(out + L, outsz - L, parts[i]);
  }
}

static char *zip_read_named(zip_t *za, const char *name, size_t *out_size) {
  if (out_size) *out_size = 0;
  if (!za || !name || !name[0]) return NULL;

  struct zip_stat st;
  if (zip_stat(za, name, 0, &st) != 0) {
    /* Spróbuj bez wiodącego ./ */
    if (name[0] == '.' && name[1] == '/') {
      if (zip_stat(za, name + 2, 0, &st) != 0) return NULL;
      name = name + 2;
    } else {
      return NULL;
    }
  }
  if (st.size <= 0 || st.size > 20 * 1024 * 1024) return NULL;

  zip_file_t *zf = zip_fopen(za, name, 0);
  if (!zf && name[0] == '.' && name[1] == '/') zf = zip_fopen(za, name + 2, 0);
  if (!zf) return NULL;

  char *bytes = (char *)malloc((size_t)st.size + 1);
  if (!bytes) {
    zip_fclose(zf);
    return NULL;
  }

  zip_int64_t total_read = 0;
  while (total_read < (zip_int64_t)st.size) {
    zip_int64_t to_read = (zip_int64_t)st.size - total_read;
    if (to_read > 4096) to_read = 4096;
    zip_int64_t r = zip_fread(zf, bytes + total_read, (size_t)to_read);
    if (r <= 0) break;
    total_read += r;
  }
  bytes[total_read] = '\0';
  zip_fclose(zf);
  if (total_read <= 0) {
    free(bytes);
    return NULL;
  }
  if (out_size) *out_size = (size_t)total_read;
  return bytes;
}

static xmlNode *xml_find_child_ci(xmlNode *parent, const char *local) {
  for (xmlNode *n = parent ? parent->children : NULL; n; n = n->next) {
    if (n->type != XML_ELEMENT_NODE) continue;
    if (n->name && strcasecmp((const char *)n->name, local) == 0) return n;
  }
  return NULL;
}

static xmlNode *xml_find_desc_ci(xmlNode *root, const char *local) {
  if (!root) return NULL;
  if (root->type == XML_ELEMENT_NODE && root->name &&
      strcasecmp((const char *)root->name, local) == 0) {
    return root;
  }
  for (xmlNode *n = root->children; n; n = n->next) {
    xmlNode *f = xml_find_desc_ci(n, local);
    if (f) return f;
  }
  return NULL;
}

typedef struct {
  char id[128];
  char href[512];
  char media[128];
  int is_nav;
} OpfItem;

typedef struct {
  char href[512];
  char title[96];
} TocEntry;

static void toc_set_title(TocEntry *toc, int *toc_n, int toc_cap,
                          const char *href, const char *title) {
  if (!href || !href[0] || !title || !title[0]) return;
  char key[512];
  safe_strncpy(key, sizeof(key), href);
  char *hash = strchr(key, '#');
  if (hash) *hash = '\0';
  if (!key[0]) return;

  for (int i = 0; i < *toc_n; i++) {
    if (strcmp(toc[i].href, key) == 0) {
      if (toc[i].title[0] == '\0')
        safe_strncpy(toc[i].title, sizeof(toc[i].title), title);
      return;
    }
  }
  if (*toc_n >= toc_cap) return;
  safe_strncpy(toc[*toc_n].href, sizeof(toc[*toc_n].href), key);
  safe_strncpy(toc[*toc_n].title, sizeof(toc[*toc_n].title), title);
  (*toc_n)++;
}

static void toc_lookup(const TocEntry *toc, int toc_n, const char *href,
                       char *out, size_t outsz) {
  out[0] = '\0';
  if (!href) return;
  char key[512];
  safe_strncpy(key, sizeof(key), href);
  char *hash = strchr(key, '#');
  if (hash) *hash = '\0';
  for (int i = 0; i < toc_n; i++) {
    if (strcmp(toc[i].href, key) == 0) {
      safe_strncpy(out, outsz, toc[i].title);
      return;
    }
  }
  /* Match po basename */
  const char *base = path_basename(key);
  for (int i = 0; i < toc_n; i++) {
    if (strcmp(path_basename(toc[i].href), base) == 0) {
      safe_strncpy(out, outsz, toc[i].title);
      return;
    }
  }
}

static void parse_nav_xhtml_titles(const char *bytes, size_t sz,
                                   const char *opf_dir, TocEntry *toc,
                                   int *toc_n, int toc_cap) {
  if (!bytes || sz == 0) return;
  xmlDoc *doc = xmlReadMemory(bytes, (int)sz, NULL, NULL,
                              XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_RECOVER);
  if (!doc) {
    doc = htmlReadMemory(bytes, (int)sz, NULL, NULL,
                         HTML_PARSE_NOERROR | HTML_PARSE_RECOVER | HTML_PARSE_NOWARNING);
  }
  if (!doc) return;

  xmlNode *root = xmlDocGetRootElement(doc);
  /* Zbierz wszystkie <a href> w dokumencie nawigacji */
  for (xmlNode *n = root; n;) {
    if (n->type == XML_ELEMENT_NODE && n->name &&
        strcasecmp((const char *)n->name, "a") == 0) {
      xmlChar *href = xmlGetProp(n, (const xmlChar *)"href");
      if (href) {
        xmlChar *txt = xmlNodeGetContent(n);
        if (txt) {
          /* Przytnij whitespace */
          char title[96];
          const char *p = (const char *)txt;
          while (*p && isspace((unsigned char)*p)) p++;
          safe_strncpy(title, sizeof(title), p);
          size_t L = strlen(title);
          while (L > 0 && isspace((unsigned char)title[L - 1])) {
            title[--L] = '\0';
          }
          if (title[0]) {
            char resolved[512];
            epub_resolve_href(opf_dir, (const char *)href, resolved, sizeof(resolved));
            toc_set_title(toc, toc_n, toc_cap, resolved, title);
          }
          xmlFree(txt);
        }
        xmlFree(href);
      }
    }
    /* DFS iteracyjny */
    if (n->children) {
      n = n->children;
    } else {
      while (n && !n->next) n = n->parent;
      if (n) n = n->next;
    }
  }
  xmlFreeDoc(doc);
}

static void parse_ncx_titles(const char *bytes, size_t sz, const char *opf_dir,
                             TocEntry *toc, int *toc_n, int toc_cap) {
  if (!bytes || sz == 0) return;
  xmlDoc *doc = xmlReadMemory(bytes, (int)sz, NULL, NULL,
                              XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_RECOVER);
  if (!doc) return;
  xmlNode *root = xmlDocGetRootElement(doc);

  for (xmlNode *n = root; n;) {
    if (n->type == XML_ELEMENT_NODE && n->name &&
        strcasecmp((const char *)n->name, "navPoint") == 0) {
      char title_buf[96];
      title_buf[0] = '\0';
      char src_buf[512];
      src_buf[0] = '\0';

      for (xmlNode *c = n->children; c; c = c->next) {
        if (c->type != XML_ELEMENT_NODE || !c->name) continue;
        if (strcasecmp((const char *)c->name, "navLabel") == 0) {
          xmlNode *t = xml_find_child_ci(c, "text");
          if (t) {
            xmlChar *tx = xmlNodeGetContent(t);
            if (tx) {
              safe_strncpy(title_buf, sizeof(title_buf), (const char *)tx);
              xmlFree(tx);
            }
          }
        } else if (strcasecmp((const char *)c->name, "content") == 0) {
          xmlChar *s = xmlGetProp(c, (const xmlChar *)"src");
          if (s) {
            safe_strncpy(src_buf, sizeof(src_buf), (const char *)s);
            xmlFree(s);
          }
        }
      }
      if (title_buf[0] && src_buf[0]) {
        char resolved[512];
        epub_resolve_href(opf_dir, src_buf, resolved, sizeof(resolved));
        toc_set_title(toc, toc_n, toc_cap, resolved, title_buf);
      }
    }
    if (n->children) {
      n = n->children;
    } else {
      while (n && !n->next) n = n->parent;
      if (n) n = n->next;
    }
  }
  xmlFreeDoc(doc);
}

static int parse_container_rootfile(zip_t *za, char *opf_path, size_t opf_sz) {
  size_t sz = 0;
  char *bytes = zip_read_named(za, "META-INF/container.xml", &sz);
  if (!bytes) bytes = zip_read_named(za, "meta-inf/container.xml", &sz);
  if (!bytes) return 0;

  xmlDoc *doc = xmlReadMemory(bytes, (int)sz, NULL, NULL,
                              XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_RECOVER);
  free(bytes);
  if (!doc) return 0;

  xmlNode *root = xmlDocGetRootElement(doc);
  xmlNode *rf = xml_find_desc_ci(root, "rootfile");
  int ok = 0;
  if (rf) {
    xmlChar *fp = xmlGetProp(rf, (const xmlChar *)"full-path");
    if (fp && fp[0]) {
      safe_strncpy(opf_path, opf_sz, (const char *)fp);
      ok = 1;
    }
    if (fp) xmlFree(fp);
  }
  xmlFreeDoc(doc);
  return ok;
}

static int opf_collect(zip_t *za, const char *opf_path,
                       OpfItem *items, int *item_n, int item_cap,
                       char spine_ids[][128], int *spine_n, int spine_cap,
                       char *opf_dir, size_t opf_dir_sz,
                       char *ncx_href, size_t ncx_sz,
                       char *nav_href, size_t nav_sz) {
  *item_n = 0;
  *spine_n = 0;
  opf_dir[0] = '\0';
  ncx_href[0] = '\0';
  nav_href[0] = '\0';

  size_t sz = 0;
  char *bytes = zip_read_named(za, opf_path, &sz);
  if (!bytes) return 0;

  path_dirname_copy(opf_path, opf_dir, opf_dir_sz);

  xmlDoc *doc = xmlReadMemory(bytes, (int)sz, NULL, NULL,
                              XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_RECOVER);
  free(bytes);
  if (!doc) return 0;

  xmlNode *root = xmlDocGetRootElement(doc);
  xmlNode *manifest = xml_find_desc_ci(root, "manifest");
  xmlNode *spine = xml_find_desc_ci(root, "spine");

  if (manifest) {
    for (xmlNode *n = manifest->children; n; n = n->next) {
      if (n->type != XML_ELEMENT_NODE || !n->name) continue;
      if (strcasecmp((const char *)n->name, "item") != 0) continue;
      if (*item_n >= item_cap) break;

      xmlChar *id = xmlGetProp(n, (const xmlChar *)"id");
      xmlChar *href = xmlGetProp(n, (const xmlChar *)"href");
      xmlChar *mt = xmlGetProp(n, (const xmlChar *)"media-type");
      xmlChar *props = xmlGetProp(n, (const xmlChar *)"properties");

      OpfItem *it = &items[*item_n];
      memset(it, 0, sizeof(*it));
      if (id) safe_strncpy(it->id, sizeof(it->id), (const char *)id);
      if (href) {
        epub_resolve_href(opf_dir, (const char *)href, it->href, sizeof(it->href));
      }
      if (mt) safe_strncpy(it->media, sizeof(it->media), (const char *)mt);

      int is_nav = 0;
      if (props && strstr((const char *)props, "nav") != NULL) is_nav = 1;
      if (mt && strstr((const char *)mt, "ncx") != NULL) {
        if (it->href[0] && !ncx_href[0])
          safe_strncpy(ncx_href, ncx_sz, it->href);
      }
      if (is_nav && it->href[0] && !nav_href[0])
        safe_strncpy(nav_href, nav_sz, it->href);
      it->is_nav = is_nav;

      if (it->id[0] && it->href[0]) (*item_n)++;

      if (id) xmlFree(id);
      if (href) xmlFree(href);
      if (mt) xmlFree(mt);
      if (props) xmlFree(props);
    }
  }

  if (spine) {
    xmlChar *toc_id = xmlGetProp(spine, (const xmlChar *)"toc");
    if (toc_id && !ncx_href[0]) {
      for (int i = 0; i < *item_n; i++) {
        if (strcmp(items[i].id, (const char *)toc_id) == 0) {
          safe_strncpy(ncx_href, ncx_sz, items[i].href);
          break;
        }
      }
    }
    if (toc_id) xmlFree(toc_id);

    for (xmlNode *n = spine->children; n; n = n->next) {
      if (n->type != XML_ELEMENT_NODE || !n->name) continue;
      if (strcasecmp((const char *)n->name, "itemref") != 0) continue;
      if (*spine_n >= spine_cap) break;
      xmlChar *idref = xmlGetProp(n, (const xmlChar *)"idref");
      if (idref) {
        safe_strncpy(spine_ids[*spine_n], sizeof(spine_ids[0]), (const char *)idref);
        (*spine_n)++;
        xmlFree(idref);
      }
    }
  }

  xmlFreeDoc(doc);
  return (*item_n > 0 && *spine_n > 0);
}

static int href_is_non_content(const char *href, const char *media) {
  if (media) {
    if (strstr(media, "css") || strstr(media, "font") ||
        strstr(media, "image") || strstr(media, "audio") ||
        strstr(media, "video") || strstr(media, "javascript") ||
        strstr(media, "ncx")) {
      return 1;
    }
  }
  if (!href) return 1;
  if (ends_with_caseinsensitive(href, ".css") ||
      ends_with_caseinsensitive(href, ".js") ||
      ends_with_caseinsensitive(href, ".png") ||
      ends_with_caseinsensitive(href, ".jpg") ||
      ends_with_caseinsensitive(href, ".jpeg") ||
      ends_with_caseinsensitive(href, ".gif") ||
      ends_with_caseinsensitive(href, ".svg") ||
      ends_with_caseinsensitive(href, ".ttf") ||
      ends_with_caseinsensitive(href, ".otf") ||
      ends_with_caseinsensitive(href, ".woff") ||
      ends_with_caseinsensitive(href, ".woff2") ||
      ends_with_caseinsensitive(href, ".ncx")) {
    return 1;
  }
  return 0;
}

static int append_chapter_html(zip_t *za, const char *entry_name, const char *title_hint,
                               char **agg, size_t *agg_cap, size_t *agg_len,
                               size_t *chap_offs, char chap_titles[][96], int *chap_n,
                               int *oom) {
  size_t sz = 0;
  char *bytes = zip_read_named(za, entry_name, &sz);
  if (!bytes) return 0;

  char *visible_text = html_extract_visible_text(bytes, sz);
  if (!visible_text || !visible_text[0]) {
    if (visible_text) free(visible_text);
    visible_text = html_strip_tags_fallback(bytes, sz);
  }
  free(bytes);

  if (!visible_text || !visible_text[0]) {
    if (visible_text) free(visible_text);
    return 0;
  }

  /* Pomiń prawie puste „rozdziały” (np. tylko NBSP) */
  int meaningful = 0;
  for (const char *p = visible_text; *p; p++) {
    if (!isspace((unsigned char)*p)) {
      meaningful = 1;
      break;
    }
  }
  if (!meaningful) {
    free(visible_text);
    return 0;
  }

  if (*chap_n < CHAPTER_MAX) {
    chap_offs[*chap_n] = *agg_len;
    if (title_hint && title_hint[0]) {
      safe_strncpy(chap_titles[*chap_n], sizeof(chap_titles[0]), title_hint);
    } else {
      const char *base = path_basename(entry_name);
      safe_strncpy(chap_titles[*chap_n], sizeof(chap_titles[0]), base);
      char *dot = strrchr(chap_titles[*chap_n], '.');
      if (dot) *dot = '\0';
      if (chap_titles[*chap_n][0] == '\0') {
        snprintf(chap_titles[*chap_n], sizeof(chap_titles[0]), "Chapter %d", *chap_n + 1);
      }
    }
    (*chap_n)++;
  }
  /* Powyżej CHAPTER_MAX: doklejamy tekst bez nowych wpisów TOC */

  if (!str_append(agg, agg_cap, agg_len, visible_text) ||
      !str_append(agg, agg_cap, agg_len, " ")) {
    free(visible_text);
    *oom = 1;
    return 0;
  }
  free(visible_text);
  return 1;
}

static int parse_epub_to_words(const char *path) {
  free_book_data();
  g.last_parse_err = PARSE_OK;
  if (!path || !path[0]) {
    g.last_parse_err = PARSE_ERR_OPEN;
    return 0;
  }

  ShowHourglass();

  char *owned = NULL;
  zip_t *za = epub_zip_open(path, &owned);
  if (!za) {
    HideHourglass();
    g.last_parse_err = PARSE_ERR_OPEN;
    return 0;
  }

  size_t agg_cap = 0;
  size_t agg_len = 0;
  char *agg = NULL;
  int oom = 0;

  size_t chap_offs[CHAPTER_MAX];
  char chap_titles[CHAPTER_MAX][96];
  int chap_n = 0;

  xmlInitParser();

  OpfItem *items = (OpfItem *)calloc(512, sizeof(OpfItem));
  char (*spine_ids)[128] = calloc(512, 128);
  TocEntry *toc = (TocEntry *)calloc(512, sizeof(TocEntry));
  int item_n = 0, spine_n = 0, toc_n = 0;
  char opf_path[512];
  char opf_dir[512];
  char ncx_href[512];
  char nav_href[512];
  opf_path[0] = opf_dir[0] = ncx_href[0] = nav_href[0] = '\0';

  int used_spine = 0;
  if (items && spine_ids && toc &&
      parse_container_rootfile(za, opf_path, sizeof(opf_path)) &&
      opf_collect(za, opf_path, items, &item_n, 512, spine_ids, &spine_n, 512,
                  opf_dir, sizeof(opf_dir), ncx_href, sizeof(ncx_href),
                  nav_href, sizeof(nav_href))) {
    used_spine = 1;

    /* Tytuły z nav / ncx (tylko metadane, nie treść) */
    if (nav_href[0]) {
      size_t nsz = 0;
      char *nb = zip_read_named(za, nav_href, &nsz);
      if (nb) {
        parse_nav_xhtml_titles(nb, nsz, opf_dir, toc, &toc_n, 512);
        free(nb);
      }
    }
    if (ncx_href[0]) {
      size_t nsz = 0;
      char *nb = zip_read_named(za, ncx_href, &nsz);
      if (nb) {
        parse_ncx_titles(nb, nsz, opf_dir, toc, &toc_n, 512);
        free(nb);
      }
    }

    for (int s = 0; s < spine_n && !oom; s++) {
      OpfItem *it = NULL;
      for (int i = 0; i < item_n; i++) {
        if (strcmp(items[i].id, spine_ids[s]) == 0) {
          it = &items[i];
          break;
        }
      }
      if (!it) continue;
      if (it->is_nav) continue; /* nav — tylko tytuły */
      if (href_is_non_content(it->href, it->media)) continue;
      if (!entry_is_html(it->href) && !media_type_is_html(it->media)) continue;
      /* Porównaj z nav/ncx ścieżką — nie wczytuj ponownie jako treść */
      if (nav_href[0] && strcmp(it->href, nav_href) == 0) continue;
      if (ncx_href[0] && strcmp(it->href, ncx_href) == 0) continue;

      char title[96];
      toc_lookup(toc, toc_n, it->href, title, sizeof(title));
      append_chapter_html(za, it->href, title[0] ? title : NULL,
                          &agg, &agg_cap, &agg_len, chap_offs, chap_titles, &chap_n,
                          &oom);
    }

    /* Spine OK, ale zero tekstu — spróbuj kolejności ZIP */
    if (!oom && (!agg || !agg[0])) {
      used_spine = 0;
      chap_n = 0;
      agg_len = 0;
      if (agg) agg[0] = '\0';
    }
  }

  /* Fallback: kolejność ZIP (stare EPUB-y / brak OPF / pusty spine) */
  if (!used_spine && !oom) {
    zip_int64_t n = zip_get_num_entries(za, 0);
    for (zip_int64_t i = 0; i < n && !oom; i++) {
      const char *entry_name = zip_get_name(za, i, ZIP_FL_ENC_GUESS);
      if (!entry_name) continue;
      size_t elen = strlen(entry_name);
      if (elen == 0 || entry_name[elen - 1] == '/') continue;
      if (!entry_is_html(entry_name)) continue;
      if (ends_with_caseinsensitive(entry_name, "container.xml")) continue;
      if (ends_with_caseinsensitive(entry_name, "encryption.xml")) continue;
      if (ends_with_caseinsensitive(entry_name, ".opf")) continue;
      if (ends_with_caseinsensitive(entry_name, ".ncx")) continue;
      if (strstr(entry_name, "META-INF/") || strstr(entry_name, "meta-inf/")) continue;
      if (ends_with_caseinsensitive(entry_name, "nav.xhtml") ||
          ends_with_caseinsensitive(entry_name, "nav.html") ||
          ends_with_caseinsensitive(entry_name, "toc.xhtml")) {
        continue;
      }

      append_chapter_html(za, entry_name, NULL, &agg, &agg_cap, &agg_len,
                          chap_offs, chap_titles, &chap_n, &oom);
    }
  }

  free(items);
  free(spine_ids);
  free(toc);
  zip_close(za);
  if (owned) free(owned);

  HideHourglass();

  if (oom) {
    if (agg) free(agg);
    g.last_parse_err = PARSE_ERR_OOM;
    return 0;
  }

  if (!agg || agg[0] == '\0') {
    if (agg) free(agg);
    g.last_parse_err = PARSE_ERR_EMPTY;
    return 0;
  }

  int cap_words = 4096;
  int count = 0;
  WordEntry *we = (WordEntry *)calloc((size_t)cap_words, sizeof(WordEntry));
  if (!we) {
    free(agg);
    g.last_parse_err = PARSE_ERR_OOM;
    return 0;
  }

  if (g.font_word) SetFont(g.font_word, BLACK);

  char *p = agg;
  char *wstart = NULL;
  int trunc = 0;
  while (*p) {
    unsigned char c = (unsigned char)*p;
    if (is_word_char(c)) {
      if (!wstart) wstart = p;
    } else {
      if (wstart) {
        *p = '\0';
        if (count >= cap_words) {
          cap_words *= 2;
          WordEntry *nwe = (WordEntry *)realloc(we, (size_t)cap_words * sizeof(WordEntry));
          if (!nwe) {
            trunc = 1;
            break;
          }
          we = nwe;
        }
        we[count].word = wstart;
        we[count].width_px = g.font_word ? StringWidth(wstart) : 0;
        count++;
        wstart = NULL;
      }
    }
    p++;
  }
  if (!trunc && wstart) {
    if (count >= cap_words) {
      WordEntry *nwe = (WordEntry *)realloc(we, (size_t)(cap_words + 1) * sizeof(WordEntry));
      if (nwe) {
        we = nwe;
        cap_words++;
      } else {
        trunc = 1;
      }
    }
    if (!trunc && count < cap_words) {
      we[count].word = wstart;
      we[count].width_px = g.font_word ? StringWidth(wstart) : 0;
      count++;
    }
  }

  if (trunc && count <= 0) {
    free(we);
    free(agg);
    g.last_parse_err = PARSE_ERR_OOM;
    return 0;
  }
  if (trunc) {
    /* Krytyczne — nie kontynuuj z uciętym tekstem bez sygnału */
    free(we);
    free(agg);
    g.last_parse_err = PARSE_ERR_TRUNC;
    return 0;
  }

  g.text_buf = agg;
  g.words = we;
  g.word_count = count;
  g.next_word_idx = 0;
  g.display_word_idx = 0;
  g.rect_valid = 0;
  g.words_since_full = 0;

  if (chap_n > 0 && count > 0) {
    g.chapters = (ChapterEntry *)calloc((size_t)chap_n, sizeof(ChapterEntry));
    if (g.chapters) {
      g.chapter_count = chap_n;
      for (int c = 0; c < chap_n; c++) {
        g.chapters[c].title = (char *)malloc(strlen(chap_titles[c]) + 1);
        if (g.chapters[c].title) strcpy(g.chapters[c].title, chap_titles[c]);
        int widx = 0;
        for (int wi = 0; wi < count; wi++) {
          if ((size_t)(g.words[wi].word - g.text_buf) >= chap_offs[c]) {
            widx = wi;
            break;
          }
          widx = wi;
        }
        g.chapters[c].word_idx = widx;
      }
    }
  }

  g.last_parse_err = PARSE_OK;
  return (count > 0);
}

static void free_book_data(void) {
  if (g.words) {
    free(g.words);
    g.words = NULL;
  }
  if (g.text_buf) {
    free(g.text_buf);
    g.text_buf = NULL;
  }
  if (g.chapters) {
    for (int i = 0; i < g.chapter_count; i++) {
      free(g.chapters[i].title);
    }
    free(g.chapters);
    g.chapters = NULL;
  }
  g.chapter_count = 0;
  g.word_count = 0;
  g.next_word_idx = 0;
  g.display_word_idx = 0;
  g.rect_valid = 0;
}

// Rendering — play = immersja (tylko słowo); pauza = panel opcji
static int reader_chrome_on(void) {
  if (g.reader_menu == READER_MENU_CHAPTERS) return 0;
  if (g.reader_menu == READER_MENU_DICT) return 0;
  if (g.reader_menu == READER_MENU_DICT_PICK) return 0;
  if (g.reader_menu == READER_MENU_WPM) return 1;
  if (!g.playing) return 1;
  return g.chrome_visible;
}

/* Podczas pauzy: pełny ekran (Library / słowo / karta dict / kontrolki / postęp).
 * Panel WPM zostawia cienki top bar (wstecz / spis / tytuł). */
static int pause_options_on(void) {
  return reader_chrome_on() && g.reader_menu == READER_MENU_NONE && !g.playing;
}

static int pause_panel_h(void) {
  if (g.reader_menu == READER_MENU_WPM) return CTRL_BAR_H;
  /* New pause UI draws the whole screen itself — no bottom options strip. */
  if (pause_options_on()) return 0;
  return reader_chrome_on() ? CTRL_BAR_H : 0;
}

static int reader_has_top_bar(void) {
  return g.reader_menu == READER_MENU_WPM;
}

static int reader_has_dict_bar(void) {
  return 0; /* dictionary lives in the pause card now */
}

static int reader_content_top(void) {
  if (reader_has_top_bar()) return TOP_BAR_H;
  return 0;
}

static int reader_content_bottom(void) {
  if (!reader_chrome_on()) return g.sh;
  return g.sh - pause_panel_h();
}

static int pause_hit(int x, int y, int x0, int y0, int x1, int y1) {
  return x >= x0 && x < x1 && y >= y0 && y < y1;
}

static int get_preview_idx(void) {
  if (g.word_count <= 0) return 0;
  if (g.next_word_idx >= g.word_count) return g.word_count - 1;
  return g.next_word_idx;
}

static int progress_word_num(void) {
  int idx = get_preview_idx() + 1;
  if (g.word_count <= 0) return 0;
  if (idx > g.word_count) idx = g.word_count;
  return idx;
}

static int progress_percent(void) {
  if (g.word_count <= 0) return 0;
  return (int)(((long)progress_word_num() * 100) / g.word_count);
}

/* Indeks bieżącego rozdziału wg pozycji słowa; -1 jeśli brak TOC */
static int current_chapter_index(void) {
  if (g.chapter_count <= 0) return -1;
  int cur = -1;
  int pos = g.next_word_idx;
  if (pos > 0) pos--; /* ostatnio pokazane / w trakcie */
  for (int i = 0; i < g.chapter_count; i++) {
    if (g.chapters[i].word_idx <= pos) cur = i;
    else break;
  }
  return cur;
}

/* Chapter word range [start, end); end = next chapter start or word_count */
static void chapter_word_range(int chap_idx, int *start_out, int *end_out) {
  int start = 0;
  int end = g.word_count;
  if (chap_idx < 0 || chap_idx >= g.chapter_count || g.word_count <= 0) {
    if (start_out) *start_out = 0;
    if (end_out) *end_out = 0;
    return;
  }
  start = g.chapters[chap_idx].word_idx;
  if (start < 0) start = 0;
  if (start > g.word_count) start = g.word_count;
  if (chap_idx + 1 < g.chapter_count) {
    end = g.chapters[chap_idx + 1].word_idx;
    if (end < start) end = start;
    if (end > g.word_count) end = g.word_count;
  }
  if (start_out) *start_out = start;
  if (end_out) *end_out = end;
}

/* Chapter progress: done / total words in this chapter (same 1-based pos as book %) */
static void chapter_progress(int chap_idx, int *done_out, int *total_out, int *pct_out) {
  int start = 0, end = 0;
  int pos;
  int done = 0, total = 0, pct = 0;

  chapter_word_range(chap_idx, &start, &end);
  total = end - start;
  if (total < 0) total = 0;

  pos = progress_word_num(); /* 1-based preview; 0 if no words */
  if (total > 0 && pos > 0) {
    done = pos - start;
    if (done < 0) done = 0;
    if (done > total) done = total;
    pct = (int)(((long)done * 100) / total);
    if (pct > 100) pct = 100;
  }

  if (done_out) *done_out = done;
  if (total_out) *total_out = total;
  if (pct_out) *pct_out = pct;
}

static void book_title_short(char *out, size_t outsz) {
  const char *base = g.epub_path ? path_basename(g.epub_path) : APP_DISPLAY_NAME;
  safe_strncpy(out, outsz, base);
  char *dot = strrchr(out, '.');
  if (dot) *dot = '\0';
  if (out[0] == '\0') safe_strncpy(out, outsz, APP_DISPLAY_NAME);
}

static void draw_orp_guides(int cx, int word_y, int word_h) {
  int top = word_y - 28;
  int bot = word_y + word_h + 16;
  int ctop = reader_content_top() + 8;
  int cbot = reader_content_bottom() - 8;
  if (top < ctop) top = ctop;
  if (bot > cbot) bot = cbot;
  DrawLine(cx, top, cx, word_y - 6, DGRAY);
  DrawLine(cx, word_y + word_h + 4, cx, bot, DGRAY);
}

static void render_top_bar(void) {
  FillArea(0, 0, g.sw, TOP_BAR_H, WHITE);
  DrawLine(0, TOP_BAR_H - 1, g.sw, TOP_BAR_H - 1, BLACK);

  if (g.font_browse) SetFont(g.font_browse, BLACK);
  /* Strefy jak w PB: wstecz | spis | tytuł */
  DrawTextRect(0, 0, 72, TOP_BAR_H, "‹", ALIGN_CENTER | VALIGN_MIDDLE);
  DrawLine(72, 10, 72, TOP_BAR_H - 10, LGRAY);
  DrawTextRect(72, 0, 72, TOP_BAR_H, "≡", ALIGN_CENTER | VALIGN_MIDDLE);
  DrawLine(144, 10, 144, TOP_BAR_H - 10, LGRAY);

  char title[96];
  book_title_short(title, sizeof(title));
  if (g.font_ui) SetFont(g.font_ui, BLACK);
  DrawTextRect(152, 0, g.sw - 160, TOP_BAR_H, title, ALIGN_LEFT | VALIGN_MIDDLE);
}

static void pause_draw_progress_bar(int x, int y, int w, int h, int pct) {
  DrawRect(x, y, w, h, BLACK);
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  if (pct > 0 && w > 2) {
    int fill = (int)(((long)pct * (w - 2)) / 100);
    if (fill < 1) fill = 1;
    if (fill > w - 2) fill = w - 2;
    FillArea(x + 1, y + 1, fill, h - 2, BLACK);
  }
}

/* Geometric play triangle — PocketBook fonts often lack ▶ */
static void pause_draw_play_icon(int bx, int by, int bw, int bh) {
  int h = (bh * 46) / 100;
  int w = (bw * 40) / 100;
  int x0, y0, half, row;
  if (h < 18) h = 18;
  if (w < 14) w = 14;
  x0 = bx + (bw - w) / 2 + 2;
  y0 = by + (bh - h) / 2;
  half = h / 2;
  if (half < 1) half = 1;
  for (row = 0; row < h; row++) {
    int dist = (row <= half) ? row : (h - 1 - row);
    int rw = 2 + (dist * (w - 2)) / half;
    if (rw < 2) rw = 2;
    if (rw > w) rw = w;
    FillArea(x0, y0 + row, rw, 1, BLACK);
  }
}

/* Full pause UI matching the mockup; RSVP word Y matches play mode. */
static void render_pause_screen(void) {
  int top_h = PAUSE_TOP_H;
  int ctrl_h = PAUSE_CTRL_H;
  int prog_h = PAUSE_PROG_H;
  int margin = PAUSE_MARGIN;
  int card_y, card_h, ctrl_y, prog_y;
  int play_s = PAUSE_PLAY_SIZE;
  int play_x, play_y;
  int idx = get_preview_idx();
  int book_pct = progress_percent();
  int chap = current_chapter_index();
  int ch_pct = 0;
  int word_y, word_bottom;
  char title[96];
  char chap_label[96];
  const char *word;

  ctrl_y = g.sh - prog_h - ctrl_h;
  prog_y = g.sh - prog_h;

  /* Same vertical position as immersive play (full-screen center). */
  word_y = (g.sh / 2) - (g.word_text_h / 2);
  if (word_y < top_h + 8) word_y = top_h + 8;
  /* Extra gap so the card clears the lower focal guide */
  word_bottom = word_y + g.word_text_h + 36;

  /* Dict card under the word — grow downward, but never into WPM/Play/Chapter. */
  card_y = word_bottom + 10;
  card_h = ctrl_y - card_y - 12;
  if (card_h > 280) card_h = 280; /* long entries still clip inside the card */
  if (card_h < 100) card_h = 100;
  if (card_y + card_h > ctrl_y - 10) {
    card_h = ctrl_y - 10 - card_y;
    if (card_h < 80) card_h = 80;
  }
  g.pause_word_y0 = top_h;
  g.pause_word_y1 = card_y;

  book_title_short(title, sizeof(title));
  if (chap >= 0) {
    chapter_progress(chap, NULL, NULL, &ch_pct);
    if (g.chapters[chap].title && g.chapters[chap].title[0]) {
      safe_strncpy(chap_label, sizeof(chap_label), g.chapters[chap].title);
    } else {
      snprintf(chap_label, sizeof(chap_label), "Chapter %d", chap + 1);
    }
  } else {
    safe_strncpy(chap_label, sizeof(chap_label), "Chapters");
  }

  /* Clear main area white */
  FillArea(0, top_h, g.sw, ctrl_y - top_h, WHITE);

  /* --- Word at play-mode height --- */
  if (g.word_count > 0 && idx >= 0 && idx < g.word_count) {
    word = g.words[idx].word;
    if (word) {
      int w = g.words[idx].width_px;
      int orp_off, cx, x;
      if (g.font_word) SetFont(g.font_word, BLACK);
      if (w <= 0 && g.font_word) w = StringWidth((char *)word);
      orp_off = (w * ORP_RATIO_NUM) / ORP_RATIO_DEN;
      cx = g.sw / 2;
      x = cx - orp_off;
      {
        int gtop = top_h + 4;
        int gbot = card_y - 4;
        int line_top = word_y - 28;
        int line_bot = word_y + g.word_text_h + 16;
        if (line_top < gtop) line_top = gtop;
        if (line_bot > gbot) line_bot = gbot;
        DrawLine(cx, line_top, cx, word_y - 6, DGRAY);
        DrawLine(cx, word_y + g.word_text_h + 4, cx, line_bot, DGRAY);
      }
      DrawString(x, word_y, word);
      g.display_word_idx = idx;
    }
  }

  /* --- Top: Library | title (drawn after word so bar stays crisp) --- */
  FillArea(0, 0, g.sw, top_h, WHITE);
  DrawLine(0, top_h - 1, g.sw, top_h - 1, BLACK);
  if (g.font_browse) SetFont(g.font_browse, BLACK);
  else if (g.font_ui) SetFont(g.font_ui, BLACK);
  DrawTextRect(margin, 0, 150, top_h, "‹ Library", ALIGN_LEFT | VALIGN_MIDDLE);
  g.pause_lib_x1 = margin + 150;
  if (g.font_ui) SetFont(g.font_ui, BLACK);
  DrawTextRect(g.pause_lib_x1 + 8, 0, g.sw - g.pause_lib_x1 - margin,
               top_h, title, ALIGN_LEFT | VALIGN_MIDDLE);

  /* --- Dictionary card (shorter) --- */
  FillArea(margin, card_y, g.sw - 2 * margin, card_h, WHITE);
  DrawRect(margin, card_y, g.sw - 2 * margin, card_h, BLACK);

  g.pause_dict_x0 = margin + 8;
  g.pause_dict_y0 = card_y + 8;
  g.pause_dict_x1 = g.pause_dict_x0 + 56;
  g.pause_dict_y1 = g.pause_dict_y0 + 40;
  DrawRect(g.pause_dict_x0, g.pause_dict_y0,
           g.pause_dict_x1 - g.pause_dict_x0,
           g.pause_dict_y1 - g.pause_dict_y0, BLACK);
  FillArea(g.pause_dict_x0 + 10, g.pause_dict_y0 + 8, 8, 20, BLACK);
  DrawRect(g.pause_dict_x0 + 22, g.pause_dict_y0 + 6, 10, 24, BLACK);
  DrawRect(g.pause_dict_x0 + 36, g.pause_dict_y0 + 10, 8, 20, BLACK);
  if (g.font_ui) SetFont(g.font_ui, BLACK);
  DrawTextRect(g.pause_dict_x0, g.pause_dict_y1 - 14,
               g.pause_dict_x1 - g.pause_dict_x0, 12, "v",
               ALIGN_CENTER | VALIGN_MIDDLE);

  {
    int text_x = g.pause_dict_x1 + 10;
    int text_w = g.sw - margin - 10 - text_x;
    int ty = card_y + 8;
    const char *head = g.dict_query[0] ? g.dict_query :
                       (g.word_count > 0 && idx >= 0 && idx < g.word_count &&
                        g.words[idx].word ? g.words[idx].word : "-");

    if (g.font_browse) SetFont(g.font_browse, BLACK);
    else if (g.font_browse_title) SetFont(g.font_browse_title, BLACK);
    DrawTextRect(text_x, ty, text_w, 32, head, ALIGN_LEFT | VALIGN_MIDDLE);
    ty += 34;

    if (g.font_ui) SetFont(g.font_ui, BLACK);
    if (g.dict_name[0]) {
      DrawTextRect(text_x, ty, text_w, 24, g.dict_name, ALIGN_LEFT | VALIGN_MIDDLE);
      ty += 26;
    }

    {
      int def_h = card_y + card_h - 8 - ty;
      const char *def = g.dict_trans[0] ? g.dict_trans :
                        (g.dict_open ? "Not found in this dictionary."
                                     : "Tap the books icon to choose a dictionary.");
      if (def_h < 36) def_h = 36;
      DrawTextRect(margin + 12, ty, g.sw - 2 * margin - 24, def_h, def,
                   ALIGN_LEFT | VALIGN_TOP);
    }
  }

  /* --- Controls: WPM | Play | Chapter --- */
  FillArea(0, ctrl_y, g.sw, ctrl_h, WHITE);
  DrawLine(0, ctrl_y, g.sw, ctrl_y, LGRAY);

  play_x = (g.sw - play_s) / 2;
  play_y = ctrl_y + (ctrl_h - play_s) / 2;
  g.pause_play_x0 = play_x;
  g.pause_play_y0 = play_y;
  g.pause_play_x1 = play_x + play_s;
  g.pause_play_y1 = play_y + play_s;
  DrawRect(play_x, play_y, play_s, play_s, BLACK);
  pause_draw_play_icon(play_x, play_y, play_s, play_s);

  g.pause_wpm_x0 = margin;
  g.pause_wpm_y0 = ctrl_y + margin;
  g.pause_wpm_x1 = play_x - 12;
  g.pause_wpm_y1 = ctrl_y + ctrl_h - margin;
  if (g.pause_wpm_x1 < g.pause_wpm_x0 + 80) g.pause_wpm_x1 = g.pause_wpm_x0 + 80;
  DrawRect(g.pause_wpm_x0, g.pause_wpm_y0,
           g.pause_wpm_x1 - g.pause_wpm_x0,
           g.pause_wpm_y1 - g.pause_wpm_y0, BLACK);
  {
    int ww = g.pause_wpm_x1 - g.pause_wpm_x0;
    int wh = g.pause_wpm_y1 - g.pause_wpm_y0;
    char wpm_l[32];
    snprintf(wpm_l, sizeof(wpm_l), "%d WPM", g.wpm);
    if (g.font_ui) SetFont(g.font_ui, BLACK);
    DrawTextRect(g.pause_wpm_x0, g.pause_wpm_y0, ww / 4, wh, "-",
                 ALIGN_CENTER | VALIGN_MIDDLE);
    if (g.font_browse) SetFont(g.font_browse, BLACK);
    DrawTextRect(g.pause_wpm_x0 + ww / 4, g.pause_wpm_y0, ww / 2, wh, wpm_l,
                 ALIGN_CENTER | VALIGN_MIDDLE);
    if (g.font_ui) SetFont(g.font_ui, BLACK);
    DrawTextRect(g.pause_wpm_x0 + (3 * ww) / 4, g.pause_wpm_y0, ww / 4, wh, "+",
                 ALIGN_CENTER | VALIGN_MIDDLE);
  }

  g.pause_chap_x0 = play_x + play_s + 12;
  g.pause_chap_y0 = g.pause_wpm_y0;
  g.pause_chap_x1 = g.sw - margin;
  g.pause_chap_y1 = g.pause_wpm_y1;
  DrawRect(g.pause_chap_x0, g.pause_chap_y0,
           g.pause_chap_x1 - g.pause_chap_x0,
           g.pause_chap_y1 - g.pause_chap_y0, BLACK);
  if (g.font_ui) SetFont(g.font_ui, BLACK);
  DrawTextRect(g.pause_chap_x0 + 8, g.pause_chap_y0,
               g.pause_chap_x1 - g.pause_chap_x0 - 16,
               g.pause_chap_y1 - g.pause_chap_y0, chap_label,
               ALIGN_CENTER | VALIGN_MIDDLE);

  /* --- Dual progress --- */
  FillArea(0, prog_y, g.sw, prog_h, WHITE);
  DrawLine(0, prog_y, g.sw, prog_y, LGRAY);
  {
    int half = (g.sw - 3 * margin) / 2;
    int bx = margin;
    int cx = margin * 2 + half;
    char bl[48], cl[48];
    snprintf(bl, sizeof(bl), "Book: %d%%", book_pct);
    snprintf(cl, sizeof(cl), "Chapter: %d%%", ch_pct);
    if (g.font_ui) SetFont(g.font_ui, BLACK);
    DrawTextRect(bx, prog_y + 10, half, 28, bl, ALIGN_LEFT | VALIGN_MIDDLE);
    DrawTextRect(cx, prog_y + 10, half, 28, cl, ALIGN_LEFT | VALIGN_MIDDLE);
    pause_draw_progress_bar(bx, prog_y + 46, half, 18, book_pct);
    pause_draw_progress_bar(cx, prog_y + 46, half, 18, ch_pct);
  }
}

static void render_pause_options(void) {
  /* Back-compat name — pause is now a full-screen composition. */
  render_pause_screen();
}

static void render_control_bar(void) {
  if (!reader_chrome_on()) return;

  if (pause_options_on()) {
    /* Drawn by render_pause_screen via render_reader_full */
    return;
  }

  if (reader_has_top_bar()) render_top_bar();

  int y0 = g.sh - CTRL_BAR_H;
  FillArea(0, y0, g.sw, CTRL_BAR_H, WHITE);
  DrawLine(0, y0, g.sw, y0, BLACK);

  if (g.reader_menu == READER_MENU_WPM) {
    if (g.font_browse_title) SetFont(g.font_browse_title, BLACK);
    char title[64];
    snprintf(title, sizeof(title), "%d", g.wpm);
    DrawTextRect(0, y0 + 8, g.sw, 40, title, ALIGN_CENTER | VALIGN_MIDDLE);
    if (g.font_ui) SetFont(g.font_ui, BLACK);
    DrawTextRect(0, y0 + 50, g.sw, 24, "words per minute · swipe ±10",
                 ALIGN_CENTER | VALIGN_MIDDLE);
    DrawTextRect(0, y0 + 90, g.sw, 28, "◄ −10      tap: done      +10 ►",
                 ALIGN_CENTER | VALIGN_MIDDLE);
    PartialUpdate(0, 0, g.sw, TOP_BAR_H);
    PartialUpdate(0, y0, g.sw, CTRL_BAR_H);
    return;
  }

  PartialUpdate(0, y0, g.sw, CTRL_BAR_H);
}

static void render_word_at_idx(int word_idx) {
  if (g.word_count <= 0) return;
  if (word_idx < 0) word_idx = 0;
  if (word_idx >= g.word_count) word_idx = g.word_count - 1;

  const char *word = g.words[word_idx].word;
  if (!word) return;

  int ctop = reader_content_top();
  int cbot = reader_content_bottom();
  int content_h = cbot - ctop;
  if (content_h < 40) content_h = 40;

  FillArea(0, ctop, g.sw, content_h, WHITE);

  if (g.font_word) SetFont(g.font_word, BLACK);
  int w = g.words[word_idx].width_px;
  if (w <= 0 && g.font_word) w = StringWidth((char *)word);

  int orp_off = (w * ORP_RATIO_NUM) / ORP_RATIO_DEN;
  int cx = g.sw / 2;
  int x = cx - orp_off;
  int y = ctop + (content_h / 2) - (g.word_text_h / 2);
  if (y < ctop + 8) y = ctop + 8;

  draw_orp_guides(cx, y, g.word_text_h);
  DrawString(x, y, word);

  g.display_word_idx = word_idx;
  g.last_rect_x = 0;
  g.last_rect_y = ctop;
  g.last_rect_w = g.sw;
  g.last_rect_h = content_h;
  g.rect_valid = 1;

  PartialUpdate(0, ctop, g.sw, content_h);
}

static void render_word_at_preview(void) {
  render_word_at_idx(get_preview_idx());
}

static void render_footer(void) {
  if (g.word_count <= 0) return;
  render_control_bar();
}

static void render_reader_full(void) {
  if (g.word_count <= 0) return;
  clear_wpm_badge();
  if (pause_options_on()) {
    g.display_word_idx = get_preview_idx();
    dict_refresh_for_preview();
    ClearScreen();
    render_pause_screen();
    FullUpdate();
    return;
  }
  ClearScreen();
  if (reader_has_top_bar()) {
    render_top_bar();
  }
  render_word_at_preview();
  render_control_bar();
  FullUpdate();
}

static void show_reader_chrome(void) {
  g.chrome_visible = 1;
  if (g.playing) {
    g.playing = 0;
    stop_playback_timer();
  }
  save_progress();
  render_reader_full();
}

static void leave_book_to_browser(void) {
  save_progress();
  save_wpm();
  save_dictionary_pref();
  dict_close();
  stop_playback_timer();
  clear_wpm_badge();
  g.playing = 0;
  g.reader_menu = READER_MENU_NONE;
  free_book_data();
  if (g.epub_path) {
    free(g.epub_path);
    g.epub_path = NULL;
  }
  g.file_selected = 0;
  show_browser_list();
}

static void jump_to_chapter(int chap_idx) {
  if (chap_idx < 0 || chap_idx >= g.chapter_count) return;
  if (g.playing) {
    g.playing = 0;
    stop_playback_timer();
  }
  g.next_word_idx = g.chapters[chap_idx].word_idx;
  if (g.next_word_idx < 0) g.next_word_idx = 0;
  if (g.next_word_idx > g.word_count) g.next_word_idx = g.word_count;
  g.reader_menu = READER_MENU_NONE;
  g.chrome_visible = 1;
  save_progress();
  render_reader_full();
}

static void jump_to_book_start(void) {
  if (g.playing) {
    g.playing = 0;
    stop_playback_timer();
  }
  g.next_word_idx = 0;
  g.reader_menu = READER_MENU_NONE;
  g.chrome_visible = 1;
  save_progress();
  render_reader_full();
}

static void jump_relative_chapter(int delta) {
  if (g.chapter_count <= 0) {
    Message(ICON_INFORMATION, APP_DISPLAY_NAME, "No chapter list in this book.", 3000);
    return;
  }
  int cur = current_chapter_index();
  if (cur < 0) cur = 0;
  int next = cur + delta;
  if (next < 0) next = 0;
  if (next >= g.chapter_count) next = g.chapter_count - 1;
  jump_to_chapter(next);
}

static int chapter_list_rows(void) {
  int body = g.sh - g.browse_header_h - CTRL_BAR_H;
  int row_h = g.browse_row_h > 0 ? g.browse_row_h : BROWSE_ROW_H;
  if (body < row_h) return 1;
  return body / row_h;
}

static void draw_chapter_picker(void) {
  ClearScreen();
  if (g.browse_row_h <= 0) g.browse_row_h = BROWSE_ROW_H;
  if (g.browse_header_h <= 0) g.browse_header_h = BROWSE_HEADER_H;

  if (g.font_browse_title) SetFont(g.font_browse_title, BLACK);
  FillArea(0, 0, g.sw, g.browse_header_h, WHITE);
  DrawTextRect(20, 0, g.sw - 40, g.browse_header_h, "Chapters",
               ALIGN_LEFT | VALIGN_MIDDLE);
  DrawLine(0, g.browse_header_h - 2, g.sw, g.browse_header_h - 2, BLACK);

  int rows = chapter_list_rows();
  if (g.chapter_sel < 0) g.chapter_sel = 0;
  if (g.chapter_count > 0 && g.chapter_sel >= g.chapter_count)
    g.chapter_sel = g.chapter_count - 1;
  if (g.chapter_sel < g.chapter_scroll) g.chapter_scroll = g.chapter_sel;
  if (g.chapter_sel >= g.chapter_scroll + rows)
    g.chapter_scroll = g.chapter_sel - rows + 1;
  if (g.chapter_scroll < 0) g.chapter_scroll = 0;

  if (g.font_browse) SetFont(g.font_browse, BLACK);
  for (int i = 0; i < rows; i++) {
    int idx = g.chapter_scroll + i;
    if (idx >= g.chapter_count) break;
    int y = g.browse_header_h + i * g.browse_row_h;
    int selected = (idx == g.chapter_sel);
    if (selected) {
      FillArea(0, y, g.sw, g.browse_row_h, BLACK);
      if (g.font_browse) SetFont(g.font_browse, WHITE);
    } else {
      FillArea(0, y, g.sw, g.browse_row_h, WHITE);
      if (g.font_browse) SetFont(g.font_browse, BLACK);
    }
    const char *t = g.chapters[idx].title ? g.chapters[idx].title : "?";
    char line[160];
    snprintf(line, sizeof(line), "%d.  %s", idx + 1, t);
    DrawTextRect(24, y, g.sw - 48, g.browse_row_h, line,
                 ALIGN_LEFT | VALIGN_MIDDLE);
    if (!selected)
      DrawLine(20, y + g.browse_row_h - 1, g.sw - 20, y + g.browse_row_h - 1, LGRAY);
  }

  int fy = g.sh - CTRL_BAR_H;
  FillArea(0, fy, g.sw, CTRL_BAR_H, WHITE);
  DrawLine(0, fy, g.sw, fy, BLACK);
  if (g.font_ui) SetFont(g.font_ui, BLACK);
  DrawTextRect(12, fy, g.sw - 24, CTRL_BAR_H,
               "tap: jump   ◄►: select   MENU: back",
               ALIGN_CENTER | VALIGN_MIDDLE);
  FullUpdate();
}

/* ---- Dictionary (one active .dic via InkView SDK) ---- */

static int dict_is_punct_byte(unsigned char c) {
  if (c >= 0x80) return 0;
  if (isalnum(c)) return 0;
  if (c == '\'' || c == '-' || c == '_') return 0;
  return 1;
}

/* Strip leading/trailing ASCII punctuation for LookupWord (keep UTF-8 letters). */
static void dict_make_query(char *out, size_t outsz, const char *word) {
  const unsigned char *s;
  const unsigned char *e;
  size_t n;

  out[0] = '\0';
  if (!word || !outsz) return;
  s = (const unsigned char *)word;
  while (*s && dict_is_punct_byte(*s)) s++;
  e = s + strlen((const char *)s);
  while (e > s && dict_is_punct_byte(e[-1])) e--;
  n = (size_t)(e - s);
  if (n >= outsz) n = outsz - 1;
  if (n > 0) memcpy(out, s, n);
  out[n] = '\0';
}

/* PocketBook .dic definitions often embed HTML — strip to plain text for e-ink UI.
 * Also drops $...$ tokens (PB phonetic glyph escapes like $⋅$ˈ$⋅$). */
static void dict_html_to_text(char *out, size_t outsz, const char *in) {
  size_t j = 0;
  int space = 0;
  int newline = 0;

  if (!outsz) return;
  out[0] = '\0';
  if (!in) return;

  while (*in && j + 1 < outsz) {
    unsigned char c = (unsigned char)*in;

    /* PB IPA / special glyphs encoded as $glyph$ — not useful as literal text */
    if (c == '$') {
      in++;
      while (*in && *in != '$') in++;
      if (*in == '$') in++;
      continue;
    }

    if (c == '<') {
      const char *tag = in + 1;
      int is_br = 0;
      int is_block = 0;
      if ((tag[0] == 'b' || tag[0] == 'B') && (tag[1] == 'r' || tag[1] == 'R'))
        is_br = 1;
      else if ((tag[0] == '/' && (tag[1] == 'p' || tag[1] == 'P' || tag[1] == 'd' ||
                                  tag[1] == 'D' || tag[1] == 'l' || tag[1] == 'L' ||
                                  tag[1] == 'o' || tag[1] == 'O')) ||
               tag[0] == 'p' || tag[0] == 'P' ||
               ((tag[0] == 'd' || tag[0] == 'D') && (tag[1] == 'i' || tag[1] == 'I')) ||
               ((tag[0] == 'l' || tag[0] == 'L') && (tag[1] == 'i' || tag[1] == 'I')) ||
               ((tag[0] == 'o' || tag[0] == 'O') && (tag[1] == 'l' || tag[1] == 'L')))
        is_block = 1;
      while (*in && *in != '>') in++;
      if (*in == '>') in++;
      if ((is_br || is_block) && j > 0 && !newline) {
        out[j++] = '\n';
        space = 1;
        newline = 1;
      }
      continue;
    }

    if (c == '&') {
      char decoded = 0;
      if (strncmp(in, "&amp;", 5) == 0) {
        decoded = '&';
        in += 5;
      } else if (strncmp(in, "&lt;", 4) == 0) {
        decoded = '<';
        in += 4;
      } else if (strncmp(in, "&gt;", 4) == 0) {
        decoded = '>';
        in += 4;
      } else if (strncmp(in, "&quot;", 6) == 0) {
        decoded = '"';
        in += 6;
      } else if (strncmp(in, "&apos;", 6) == 0) {
        decoded = '\'';
        in += 6;
      } else if (strncmp(in, "&nbsp;", 6) == 0) {
        decoded = ' ';
        in += 6;
      } else if (in[1] == '#') {
        in += 2;
        while (*in && *in != ';') in++;
        if (*in == ';') in++;
        decoded = ' ';
      } else {
        decoded = '&';
        in++;
      }
      if (decoded == ' ' || decoded == '\n') {
        if (!space && j > 0) {
          out[j++] = decoded == '\n' ? '\n' : ' ';
          space = 1;
          newline = (decoded == '\n');
        }
      } else {
        out[j++] = decoded;
        space = 0;
        newline = 0;
      }
      continue;
    }

    if (c == '\n' || c == '\r' || c == '\t') {
      if (!space && j > 0) {
        out[j++] = ' ';
        space = 1;
      }
      in++;
      continue;
    }

    /* Skip leftover '/' separators from PB markup like </font>/ */
    if (c == '/' && (space || newline || j == 0)) {
      in++;
      continue;
    }

    out[j++] = (char)c;
    space = (c == ' ');
    newline = 0;
    in++;
  }
  out[j] = '\0';

  while (j > 0 && (out[j - 1] == ' ' || out[j - 1] == '\n')) {
    out[--j] = '\0';
  }
}

/* UTF-8 bullet • (U+2022) */
static int dict_is_utf8_bullet(const char *s) {
  return (unsigned char)s[0] == 0xE2 && (unsigned char)s[1] == 0x80 &&
         (unsigned char)s[2] == 0xA2;
}

/* True if plain line is a Wiktionary "Usage:" note (secondary to translation). */
static int dict_line_is_usage(const char *s) {
  while (*s == ' ' || *s == '\t' || *s == '-' || *s == '*') s++;
  if (dict_is_utf8_bullet(s)) {
    s += 3;
    while (*s == ' ') s++;
  }
  return (strncasecmp(s, "Usage:", 6) == 0);
}

static int dict_line_is_pos_only(const char *s) {
  char buf[64];
  size_t n = 0;
  while (*s == ' ') s++;
  if (dict_is_utf8_bullet(s)) {
    s += 3;
    while (*s == ' ') s++;
  }
  while (*s && *s != '\n' && n + 1 < sizeof(buf)) {
    buf[n++] = (char)tolower((unsigned char)*s);
    s++;
  }
  buf[n] = '\0';
  while (n > 0 && buf[n - 1] == ' ') buf[--n] = '\0';
  return (strcmp(buf, "noun") == 0 || strcmp(buf, "verb") == 0 ||
          strcmp(buf, "adj") == 0 || strcmp(buf, "adv") == 0 ||
          strcmp(buf, "v phras") == 0 || strcmp(buf, "adjective") == 0 ||
          strcmp(buf, "adverb") == 0);
}

/* Append plain line to dst if non-empty / not redundant. */
static void dict_append_line(char *dst, size_t dstsz, const char *line) {
  size_t len, add;
  while (*line == ' ') line++;
  if (!line[0]) return;
  len = strlen(dst);
  add = strlen(line);
  if (len > 0) {
    if (len + 1 >= dstsz) return;
    dst[len++] = '\n';
    dst[len] = '\0';
  }
  if (len + add >= dstsz) add = dstsz - len - 1;
  if (add > 0) {
    memcpy(dst + len, line, add);
    dst[len + add] = '\0';
  }
}

/*
 * Sableworks Wiktionary+ entries are typically:
 *   [structured block: phonetics $..$, POS, Usage: ...]
 *   • <i>czas.</i> real translation…
 * Prefer the bilingual • <i>…</i> bullets; Usage is secondary.
 */
static void dict_format_definition(char *out, size_t outsz, const char *html) {
  char preferred[DICT_TRANS_MAX];
  char fallback[DICT_TRANS_MAX];
  const char *p;

  if (!outsz) return;
  out[0] = '\0';
  if (!html) return;

  preferred[0] = '\0';
  p = html;
  while (*p) {
    const char *bullet = NULL;
    const char *scan;
    const char *end;
    char seg[900];
    char plain[900];
    size_t seglen;
    const char *q;

    /* Find next UTF-8 bullet • */
    q = p;
    while (*q) {
      if (dict_is_utf8_bullet(q)) {
        bullet = q;
        break;
      }
      q++;
    }
    if (!bullet) break;

    scan = bullet + 3;
    while (*scan == ' ') scan++;

    /* Skip Wiktionary structure bullets that open <div>/<ol> */
    if (strncmp(scan, "<div", 4) == 0 || strncmp(scan, "<ol", 3) == 0 ||
        scan[0] == '/') {
      p = bullet + 3;
      continue;
    }

    /* Keep bilingual bullets: • <i>pos.</i> translation */
    if (strncmp(scan, "<i>", 3) != 0 && strncmp(scan, "<i ", 3) != 0) {
      p = bullet + 3;
      continue;
    }

    end = NULL;
    q = bullet + 3;
    while ((q = strstr(q, "<br>")) != NULL) {
      const char *r = q + 4;
      while (*r == ' ') r++;
      if (dict_is_utf8_bullet(r)) {
        end = q;
        break;
      }
      q = r;
    }
    if (!end) end = html + strlen(html);

    seglen = (size_t)(end - bullet);
    if (seglen >= sizeof(seg)) seglen = sizeof(seg) - 1;
    memcpy(seg, bullet, seglen);
    seg[seglen] = '\0';
    dict_html_to_text(plain, sizeof(plain), seg);
    if (plain[0] && !dict_line_is_usage(plain)) {
      dict_append_line(preferred, sizeof(preferred), plain);
    }
    p = end;
    if (strncmp(p, "<br>", 4) == 0) p += 4;
  }

  if (preferred[0]) {
    safe_strncpy(out, outsz, preferred);
    return;
  }

  /* Fallback: full strip, drop Usage / POS-only / empty lines */
  dict_html_to_text(fallback, sizeof(fallback), html);
  preferred[0] = '\0';
  p = fallback;
  while (*p) {
    char line[512];
    size_t n = 0;
    while (*p && *p != '\n' && n + 1 < sizeof(line)) {
      line[n++] = *p++;
    }
    line[n] = '\0';
    if (*p == '\n') p++;
    if (!line[0] || dict_line_is_usage(line) || dict_line_is_pos_only(line)) continue;
    dict_append_line(preferred, sizeof(preferred), line);
  }
  if (preferred[0])
    safe_strncpy(out, outsz, preferred);
  else
    safe_strncpy(out, outsz, fallback);
}

static void dict_clear_result(void) {
  g.dict_query[0] = '\0';
  g.dict_head[0] = '\0';
  g.dict_trans[0] = '\0';
  g.dict_found = 0;
}

static void dict_close(void) {
  if (g.dict_open) {
    CloseDictionary();
    g.dict_open = 0;
  }
  dict_clear_result();
}

static void dict_refresh_list(void) {
  g.dict_list = EnumDictionaries();
  g.dict_count = 0;
  if (!g.dict_list) return;
  while (g.dict_list[g.dict_count] && g.dict_list[g.dict_count][0]) {
    g.dict_count++;
    if (g.dict_count > 256) break;
  }
}

static int dict_name_in_list(const char *name) {
  if (!name || !name[0]) return 0;
  dict_refresh_list();
  for (int i = 0; i < g.dict_count; i++) {
    if (strcmp(g.dict_list[i], name) == 0) return 1;
  }
  return 0;
}

static int dict_set_active(const char *name) {
  if (!name || !name[0]) return 0;
  if (g.dict_open && strcmp(g.dict_name, name) == 0) return 1;

  dict_close();
  if (OpenDictionary(name) == 0) {
    g.dict_name[0] = '\0';
    return 0;
  }
  safe_strncpy(g.dict_name, sizeof(g.dict_name), name);
  g.dict_open = 1;
  save_dictionary_pref();
  return 1;
}

static int dict_ensure_open(void) {
  dict_refresh_list();
  if (g.dict_count <= 0) return 0;

  if (g.dict_open && g.dict_name[0] && dict_name_in_list(g.dict_name)) {
    return 1;
  }

  if (g.dict_name[0] && dict_name_in_list(g.dict_name)) {
    if (dict_set_active(g.dict_name)) return 1;
  }

  return dict_set_active(g.dict_list[0]);
}

static void dict_lookup_current(void) {
  char *head = NULL;
  char *trans = NULL;
  const char *src;
  int idx;
  int ok;

  dict_clear_result();
  if (!g.dict_open || g.word_count <= 0) return;

  idx = g.display_word_idx;
  if (idx < 0 || idx >= g.word_count) idx = get_preview_idx();
  if (idx < 0 || idx >= g.word_count) return;
  src = g.words[idx].word;
  if (!src) return;

  dict_make_query(g.dict_query, sizeof(g.dict_query), src);
  if (!g.dict_query[0]) return;

  ok = LookupWord(g.dict_query, &head, &trans);
  if (!ok || !head) {
    ok = LookupWordExact(g.dict_query, &head, &trans);
  }
  if (!ok || !head) {
    safe_strncpy(g.dict_head, sizeof(g.dict_head), g.dict_query);
    safe_strncpy(g.dict_trans, sizeof(g.dict_trans), "Not found in this dictionary.");
    g.dict_found = 0;
    return;
  }

  safe_strncpy(g.dict_head, sizeof(g.dict_head), head);
  if (trans && trans[0]) {
    dict_format_definition(g.dict_trans, sizeof(g.dict_trans), trans);
    if (!g.dict_trans[0])
      safe_strncpy(g.dict_trans, sizeof(g.dict_trans), "(no definition)");
  } else {
    safe_strncpy(g.dict_trans, sizeof(g.dict_trans), "(no definition)");
  }
  g.dict_found = 1;
}

static void dict_refresh_for_preview(void) {
  g.display_word_idx = get_preview_idx();
  if (dict_ensure_open()) {
    dict_lookup_current();
  } else {
    dict_clear_result();
  }
}

static int dict_picker_width(void) {
  int w = g.sw / 3;
  if (w < DICT_PICK_MIN_W) w = DICT_PICK_MIN_W;
  if (w > DICT_PICK_MAX_W) w = DICT_PICK_MAX_W;
  if (w > g.sw / 2) w = g.sw / 2;
  return w;
}

/* Plain definition for the pause top bar (already HTML-stripped). */
static void dict_trans_for_bar(char *out, size_t outsz) {
  if (!outsz) return;
  out[0] = '\0';
  if (!g.dict_trans[0]) {
    if (!g.dict_open) {
      safe_strncpy(out, outsz, "No dictionary — tap left to choose");
    } else if (g.dict_query[0]) {
      safe_strncpy(out, outsz, "Not found");
    }
    return;
  }
  safe_strncpy(out, outsz, g.dict_trans);
}

static void render_dict_pause_bar(void) {
  int pw = dict_picker_width();
  char left[96];
  char def[DICT_TRANS_MAX];

  FillArea(0, 0, g.sw, DICT_BAR_H, WHITE);
  DrawLine(0, DICT_BAR_H - 1, g.sw, DICT_BAR_H - 1, BLACK);

  if (g.dict_name[0]) {
    snprintf(left, sizeof(left), "▾ %s", g.dict_name);
  } else {
    safe_strncpy(left, sizeof(left), "▾ Dict");
  }

  /* Far left: dictionary picker (name can wrap a bit in the narrow column) */
  if (g.font_ui) SetFont(g.font_ui, BLACK);
  else if (g.font_browse) SetFont(g.font_browse, BLACK);
  DrawTextRect(8, 6, pw - 14, DICT_BAR_H - 12, left, ALIGN_LEFT | VALIGN_TOP);
  DrawLine(pw, 8, pw, DICT_BAR_H - 8, LGRAY);

  /* Right: multi-line plain definition */
  dict_trans_for_bar(def, sizeof(def));
  DrawTextRect(pw + 10, 6, g.sw - pw - 18, DICT_BAR_H - 12, def,
               ALIGN_LEFT | VALIGN_TOP);
}

static void pause_step_word(int delta) {
  int idx;
  if (g.word_count <= 0) return;
  idx = get_preview_idx() + delta;
  if (idx < 0) idx = 0;
  if (idx >= g.word_count) idx = g.word_count - 1;
  g.next_word_idx = idx;
  g.display_word_idx = idx;
  dict_refresh_for_preview();
  save_progress();
  render_reader_full();
}

static void dict_step_word(int delta) {
  int idx;
  if (g.word_count <= 0) return;
  idx = g.display_word_idx;
  if (idx < 0 || idx >= g.word_count) idx = get_preview_idx();
  idx += delta;
  if (idx < 0) idx = 0;
  if (idx >= g.word_count) idx = g.word_count - 1;
  g.display_word_idx = idx;
  g.next_word_idx = idx;
  dict_lookup_current();
  draw_dictionary_panel();
}

static void close_dictionary_panel(void) {
  g.reader_menu = READER_MENU_NONE;
  g.chrome_visible = 1;
  save_progress();
  render_reader_full();
}

static void draw_dictionary_panel(void) {
  int top_h = DICT_BAR_H;
  int bot_h = DICT_BAR_H + 8;
  int y;
  char left_label[160];

  ClearScreen();

  FillArea(0, 0, g.sw, top_h, WHITE);
  DrawLine(0, top_h - 1, g.sw, top_h - 1, BLACK);
  if (g.font_browse) SetFont(g.font_browse, BLACK);
  else if (g.font_ui) SetFont(g.font_ui, BLACK);

  if (g.dict_name[0]) {
    snprintf(left_label, sizeof(left_label), "▾ %s", g.dict_name);
  } else {
    safe_strncpy(left_label, sizeof(left_label), "▾ Choose dictionary");
  }
  DrawTextRect(12, 0, (g.sw * 2) / 3 - 16, top_h, left_label,
               ALIGN_LEFT | VALIGN_MIDDLE);
  DrawLine((g.sw * 2) / 3, 10, (g.sw * 2) / 3, top_h - 10, LGRAY);
  DrawTextRect((g.sw * 2) / 3, 0, g.sw / 3, top_h, "Close",
               ALIGN_CENTER | VALIGN_MIDDLE);

  y = top_h + 16;
  if (g.font_word) SetFont(g.font_word, BLACK);
  {
    const char *show = g.dict_query[0] ? g.dict_query : "—";
    DrawTextRect(20, y, g.sw - 40, g.word_text_h + 8, show,
                 ALIGN_CENTER | VALIGN_MIDDLE);
    y += g.word_text_h + 20;
  }

  if (g.font_browse) SetFont(g.font_browse, BLACK);
  if (g.dict_found && g.dict_head[0] &&
      strcmp(g.dict_head, g.dict_query) != 0) {
    char matched[DICT_HEAD_MAX + 16];
    snprintf(matched, sizeof(matched), "→ %s", g.dict_head);
    DrawTextRect(20, y, g.sw - 40, 36, matched, ALIGN_CENTER | VALIGN_MIDDLE);
    y += 40;
  }

  DrawLine(24, y, g.sw - 24, y, LGRAY);
  y += 12;

  if (g.font_ui) SetFont(g.font_ui, BLACK);
  else if (g.font_browse) SetFont(g.font_browse, BLACK);
  {
    int def_h = g.sh - bot_h - y - 8;
    if (def_h < 80) def_h = 80;
    DrawTextRect(20, y, g.sw - 40, def_h,
                 g.dict_trans[0] ? g.dict_trans : "",
                 ALIGN_LEFT | VALIGN_TOP);
  }

  FillArea(0, g.sh - bot_h, g.sw, bot_h, WHITE);
  DrawLine(0, g.sh - bot_h, g.sw, g.sh - bot_h, BLACK);
  if (g.font_browse) SetFont(g.font_browse, BLACK);
  {
    int third = g.sw / 3;
    int by = g.sh - bot_h;
    DrawTextRect(0, by, third, bot_h, "«", ALIGN_CENTER | VALIGN_MIDDLE);
    DrawTextRect(third, by, third, bot_h, "Back", ALIGN_CENTER | VALIGN_MIDDLE);
    DrawTextRect(2 * third, by, g.sw - 2 * third, bot_h, "»",
                 ALIGN_CENTER | VALIGN_MIDDLE);
    DrawLine(third, by + 12, third, g.sh - 12, LGRAY);
    DrawLine(2 * third, by + 12, 2 * third, g.sh - 12, LGRAY);
  }

  FullUpdate();
}

static void open_dictionary_panel(void) {
  if (g.playing) {
    g.playing = 0;
    stop_playback_timer();
  }
  save_progress();

  dict_refresh_list();
  if (g.dict_count <= 0) {
    Message(ICON_INFORMATION, APP_DISPLAY_NAME,
            "No dictionaries installed.\n"
            "Copy .dic files to the device dictionaries folder.",
            5000);
    return;
  }

  if (!dict_ensure_open()) {
    Message(ICON_ERROR, APP_DISPLAY_NAME,
            "Could not open the dictionary.", 4000);
    return;
  }

  g.display_word_idx = get_preview_idx();
  dict_lookup_current();
  g.reader_menu = READER_MENU_DICT;
  g.chrome_visible = 0;
  draw_dictionary_panel();
}

static int dict_list_rows(void) {
  int body = g.sh - g.browse_header_h - CTRL_BAR_H;
  int row_h = g.browse_row_h > 0 ? g.browse_row_h : BROWSE_ROW_H;
  if (body < row_h) return 1;
  return body / row_h;
}

static void draw_dict_picker(void) {
  ClearScreen();
  if (g.browse_row_h <= 0) g.browse_row_h = BROWSE_ROW_H;
  if (g.browse_header_h <= 0) g.browse_header_h = BROWSE_HEADER_H;

  if (g.font_browse_title) SetFont(g.font_browse_title, BLACK);
  FillArea(0, 0, g.sw, g.browse_header_h, WHITE);
  DrawTextRect(20, 0, g.sw - 40, g.browse_header_h, "Dictionaries",
               ALIGN_LEFT | VALIGN_MIDDLE);
  DrawLine(0, g.browse_header_h - 2, g.sw, g.browse_header_h - 2, BLACK);

  dict_refresh_list();
  {
    int rows = dict_list_rows();
    if (g.dict_sel < 0) g.dict_sel = 0;
    if (g.dict_count > 0 && g.dict_sel >= g.dict_count)
      g.dict_sel = g.dict_count - 1;
    if (g.dict_sel < g.dict_scroll) g.dict_scroll = g.dict_sel;
    if (g.dict_sel >= g.dict_scroll + rows)
      g.dict_scroll = g.dict_sel - rows + 1;
    if (g.dict_scroll < 0) g.dict_scroll = 0;

    if (g.font_browse) SetFont(g.font_browse, BLACK);
    for (int i = 0; i < rows; i++) {
      int idx = g.dict_scroll + i;
      int y;
      int selected;
      if (idx >= g.dict_count) break;
      y = g.browse_header_h + i * g.browse_row_h;
      selected = (idx == g.dict_sel);
      if (selected) {
        FillArea(0, y, g.sw, g.browse_row_h, BLACK);
        if (g.font_browse) SetFont(g.font_browse, WHITE);
      } else {
        FillArea(0, y, g.sw, g.browse_row_h, WHITE);
        if (g.font_browse) SetFont(g.font_browse, BLACK);
      }
      DrawTextRect(24, y, g.sw - 48, g.browse_row_h, g.dict_list[idx],
                   ALIGN_LEFT | VALIGN_MIDDLE);
      if (!selected)
        DrawLine(20, y + g.browse_row_h - 1, g.sw - 20, y + g.browse_row_h - 1,
                 LGRAY);
    }
  }

  {
    int fy = g.sh - CTRL_BAR_H;
    FillArea(0, fy, g.sw, CTRL_BAR_H, WHITE);
    DrawLine(0, fy, g.sw, fy, BLACK);
    if (g.font_ui) SetFont(g.font_ui, BLACK);
    DrawTextRect(12, fy, g.sw - 24, CTRL_BAR_H,
                 "tap: select   ◄►: move   MENU: back",
                 ALIGN_CENTER | VALIGN_MIDDLE);
  }
  FullUpdate();
}

static void open_dict_picker(int from_panel) {
  dict_refresh_list();
  if (g.dict_count <= 0) {
    Message(ICON_INFORMATION, APP_DISPLAY_NAME,
            "No dictionaries installed.", 4000);
    return;
  }
  g.dict_pick_from_panel = from_panel ? 1 : 0;
  g.reader_menu = READER_MENU_DICT_PICK;
  g.dict_scroll = 0;
  g.dict_sel = 0;
  for (int i = 0; i < g.dict_count; i++) {
    if (g.dict_name[0] && strcmp(g.dict_list[i], g.dict_name) == 0) {
      g.dict_sel = i;
      break;
    }
  }
  draw_dict_picker();
}

static void pick_dictionary_at(int idx) {
  if (idx < 0 || idx >= g.dict_count || !g.dict_list) return;
  if (!dict_set_active(g.dict_list[idx])) {
    Message(ICON_ERROR, APP_DISPLAY_NAME, "Could not open that dictionary.", 4000);
    return;
  }
  dict_lookup_current();
  if (g.dict_pick_from_panel) {
    g.reader_menu = READER_MENU_DICT;
    draw_dictionary_panel();
  } else {
    g.reader_menu = READER_MENU_NONE;
    g.chrome_visible = 1;
    render_reader_full();
  }
}

/* Dolny panel WPM (gdy READER_MENU_WPM) — top bar zostaje */
static void menu_redraw(void) {
  render_control_bar();
}

static void open_menu(void) {
  /* Jak tap u góry w PB — pokaż chrome */
  show_reader_chrome();
}

static void close_menu(void) {
  g.reader_menu = READER_MENU_NONE;
  g.chrome_visible = 1;
  g.playing = 0;
  render_reader_full();
}

static void open_chapter_picker(void) {
  if (g.chapter_count <= 0) {
    Message(ICON_INFORMATION, APP_DISPLAY_NAME, "No chapter list in this book.", 4000);
    g.reader_menu = READER_MENU_NONE;
    g.chrome_visible = 1;
    render_reader_full();
    return;
  }
  if (g.playing) {
    g.playing = 0;
    stop_playback_timer();
  }
  save_progress();
  g.reader_menu = READER_MENU_CHAPTERS;
  g.chrome_visible = 0;
  g.chapter_scroll = 0;
  g.chapter_sel = 0;
  for (int i = g.chapter_count - 1; i >= 0; i--) {
    if (g.chapters[i].word_idx <= g.next_word_idx) {
      g.chapter_sel = i;
      break;
    }
  }
  draw_chapter_picker();
}

static void clamp_wpm(void) {
  if (g.wpm < WPM_MIN) g.wpm = WPM_MIN;
  if (g.wpm > WPM_MAX) g.wpm = WPM_MAX;
}

static void wpm_badge_timer(void) {
  if (!g.wpm_badge_on) return;
  g.wpm_badge_on = 0;
  /* Odśwież obszar odznaki — podczas play tylko słowo */
  if (g.playing && g.word_count > 0) {
    int idx = g.display_word_idx;
    if (idx < 0) idx = 0;
    if (idx >= g.word_count) idx = g.word_count - 1;
    render_word_at_idx(idx);
  }
}

static void clear_wpm_badge(void) {
  if (g.wpm_badge_on) {
    g.wpm_badge_on = 0;
    ClearTimer(wpm_badge_timer);
  }
}

static void show_wpm_badge(void) {
  int bw = 180;
  int bh = 48;
  int bx = (g.sw - bw) / 2;
  int by = 16;
  if (by < 8) by = 8;

  FillArea(bx, by, bw, bh, WHITE);
  DrawRect(bx, by, bw, bh, BLACK);
  if (g.font_browse) SetFont(g.font_browse, BLACK);
  else if (g.font_ui) SetFont(g.font_ui, BLACK);
  char t[48];
  snprintf(t, sizeof(t), "%d wpm", g.wpm);
  DrawTextRect(bx, by, bw, bh, t, ALIGN_CENTER | VALIGN_MIDDLE);
  PartialUpdate(bx, by, bw, bh);

  g.wpm_badge_on = 1;
  ClearTimer(wpm_badge_timer);
  SetWeakTimer(WPM_BADGE_TIMER, wpm_badge_timer, WPM_BADGE_MS);
}

// Playback & timer
static void timer_proc(void);
static int g_play_ticks;

static int wpm_to_ms(void) {
  int wpm = g.wpm > 0 ? g.wpm : WPM_DEFAULT;
  int ms = 60000 / wpm;
  /* Jak v1.0 — bez twardego flooru e-ink (ten dawał „ścinki”). */
  if (ms < 50) ms = 50;
  return ms;
}

static void stop_playback_timer(void) {
  ClearTimer(timer_proc);
}

static void arm_playback_timer(void) {
  /* SetWeakTimer: jak w CoolReader — one-shot, przeładowywany w callbacku */
  SetWeakTimer(RSVP_TIMER_NAME, timer_proc, wpm_to_ms());
  SetAutoPowerOff(0); /* nie usypiaj podczas czytania */
}

static void restart_timer(void) {
  stop_playback_timer();
  if (g.playing && !g.reader_menu && !g.browse_active && g.word_count > 0) {
    arm_playback_timer();
  }
}

static void set_playing(int enable, int from_menu) {
  (void)from_menu;
  if (g.reader_menu == READER_MENU_WPM) {
    g.reader_menu = READER_MENU_NONE;
  }
  if (g.reader_menu == READER_MENU_CHAPTERS) return;
  if (g.reader_menu == READER_MENU_DICT) return;
  if (g.reader_menu == READER_MENU_DICT_PICK) return;

  if (enable) {
    if (g.next_word_idx >= g.word_count && g.word_count > 0) {
      g.next_word_idx = 0;
    }
    clear_wpm_badge();
    g.playing = 1;
    g.chrome_visible = 0;
    g_play_ticks = 0;
    g.words_since_full = 0;
    ClearScreen();
    FullUpdate();
    advance_and_render_one_word();
    if (g.playing) arm_playback_timer();
    return;
  }

  save_progress();
  save_wpm();
  g.playing = 0;
  g.chrome_visible = 1;
  stop_playback_timer();
  SetAutoPowerOff(1);
  render_reader_full();
}

static void advance_and_render_one_word(void) {
  if (g.word_count <= 0) return;
  if (g.next_word_idx >= g.word_count) {
    g.playing = 0;
    g.chrome_visible = 1;
    stop_playback_timer();
    save_progress();
    SetAutoPowerOff(1);
    render_reader_full();
    return;
  }

  int idx = g.next_word_idx;
  render_word_at_idx(idx);
  g.next_word_idx++;
  g_play_ticks++;
  g.words_since_full++;
  /* No periodic Full/SoftUpdate during play — that froze RSVP on B300. */

  if (g.next_word_idx >= g.word_count) {
    g.playing = 0;
    g.chrome_visible = 1;
    stop_playback_timer();
    save_progress();
    SetAutoPowerOff(1);
    render_reader_full();
  }
}

static void timer_proc(void) {
  if (!g.playing || g.reader_menu || g.browse_active || g.word_count <= 0) {
    return;
  }
  advance_and_render_one_word();
  if (g.playing) {
    SetWeakTimer(RSVP_TIMER_NAME, timer_proc, wpm_to_ms());
  }
}

// Progress persistence: ~/.rsvp_saves.ini (na PocketBooku w FLASHDIR)
static const char *save_file_path(void) {
  static char p[256];
  snprintf(p, sizeof(p), "%s/%s", FLASHDIR, SAVE_FILE_NAME);
  return p;
}

static void load_wpm(void) {
  FILE *f = iv_fopen(save_file_path(), "r");
  if (!f) return;

  char line[SAVE_LINE_MAX];
  while (iv_fgets(line, (int)sizeof(line), f)) {
    char *eq = strchr(line, '=');
    if (!eq) continue;
    *eq = '\0';
    char *key = line;
    char *val = eq + 1;
    char *e = val + strlen(val);
    while (e > val && (*(e - 1) == '\n' || *(e - 1) == '\r')) {
      *(e - 1) = '\0';
      e--;
    }
    if (strcmp(key, INI_KEY_WPM) == 0) {
      int w = atoi(val);
      if (w > 0) {
        g.wpm = w;
        clamp_wpm();
      }
    } else if (strcmp(key, INI_KEY_DICT) == 0) {
      if (val[0]) safe_strncpy(g.dict_name, sizeof(g.dict_name), val);
    }
  }
  iv_fclose(f);
}

static void load_dictionary_pref(void) {
  /* Pref is loaded with load_wpm(); keep alias for clarity at call sites */
  load_wpm();
}

static void load_progress_and_set_next_index(void) {
  g.next_word_idx = 0;
  if (!g.epub_path || g.word_count <= 0) return;

  FILE *f = iv_fopen(save_file_path(), "r");
  if (!f) return;

  char line[SAVE_LINE_MAX];
  while (iv_fgets(line, (int)sizeof(line), f)) {
    char *eq = strchr(line, '=');
    if (!eq) continue;
    *eq = '\0';
    char *key = line;
    char *val = eq + 1;

    char *e = val + strlen(val);
    while (e > val && (*(e - 1) == '\n' || *(e - 1) == '\r')) {
      *(e - 1) = '\0';
      e--;
    }

    if (strcmp(key, g.epub_path) == 0) {
      int idx = atoi(val);
      if (idx < 0) idx = 0;
      if (idx >= g.word_count) idx = g.word_count - 1;
      g.next_word_idx = idx;
      break;
    }
  }
  iv_fclose(f);
}

/* Zapis INI: zachowaj inne klucze, zaktualizuj path=idx oraz opcjonalnie wpm=/dictionary= */
static void save_ini_keys(const char *path_key, int word_idx, int also_wpm, int also_dict) {
  const char *path = save_file_path();
  char tmp_path[320];
  snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);

  FILE *in = iv_fopen(path, "r");
  FILE *out = iv_fopen(tmp_path, "w");
  if (!out) {
    if (in) iv_fclose(in);
    return;
  }

  int updated_path = (path_key == NULL);
  int updated_wpm = !also_wpm;
  int updated_dict = !also_dict;

  if (in) {
    char line[SAVE_LINE_MAX];
    while (iv_fgets(line, (int)sizeof(line), in)) {
      char *eq = strchr(line, '=');
      if (!eq) continue;
      *eq = '\0';
      char *key = line;
      char *rest = eq + 1;

      if (path_key && strcmp(key, path_key) == 0) {
        char buf[SAVE_LINE_MAX];
        int n = snprintf(buf, sizeof(buf), "%s=%d\n", path_key, word_idx);
        if (n > 0 && n < (int)sizeof(buf)) {
          iv_fwrite(buf, 1, (int)strlen(buf), out);
        }
        updated_path = 1;
      } else if (also_wpm && strcmp(key, INI_KEY_WPM) == 0) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s=%d\n", INI_KEY_WPM, g.wpm);
        iv_fwrite(buf, 1, (int)strlen(buf), out);
        updated_wpm = 1;
      } else if (also_dict && strcmp(key, INI_KEY_DICT) == 0) {
        if (g.dict_name[0]) {
          char buf[SAVE_LINE_MAX];
          int n = snprintf(buf, sizeof(buf), "%s=%s\n", INI_KEY_DICT, g.dict_name);
          if (n > 0 && n < (int)sizeof(buf)) {
            iv_fwrite(buf, 1, (int)strlen(buf), out);
          }
        }
        updated_dict = 1;
      } else {
        iv_fwrite(key, 1, (int)strlen(key), out);
        iv_fwrite("=", 1, 1, out);
        iv_fwrite(rest, 1, (int)strlen(rest), out);
      }
    }
    iv_fclose(in);
  }

  if (!updated_path && path_key) {
    char buf[SAVE_LINE_MAX];
    int n = snprintf(buf, sizeof(buf), "%s=%d\n", path_key, word_idx);
    if (n > 0 && n < (int)sizeof(buf)) {
      iv_fwrite(buf, 1, (int)strlen(buf), out);
    }
  }
  if (!updated_wpm && also_wpm) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%s=%d\n", INI_KEY_WPM, g.wpm);
    iv_fwrite(buf, 1, (int)strlen(buf), out);
  }
  if (!updated_dict && also_dict && g.dict_name[0]) {
    char buf[SAVE_LINE_MAX];
    int n = snprintf(buf, sizeof(buf), "%s=%s\n", INI_KEY_DICT, g.dict_name);
    if (n > 0 && n < (int)sizeof(buf)) {
      iv_fwrite(buf, 1, (int)strlen(buf), out);
    }
  }

  iv_fclose(out);
  iv_rename(tmp_path, path);
}

static void save_progress(void) {
  if (!g.epub_path || g.word_count <= 0) return;

  int idx_to_save = g.next_word_idx;
  if (idx_to_save < 0) idx_to_save = 0;
  if (idx_to_save >= g.word_count) idx_to_save = g.word_count - 1;

  save_ini_keys(g.epub_path, idx_to_save, 1, 1);
}

static void save_wpm(void) {
  clamp_wpm();
  save_ini_keys(NULL, 0, 1, 0);
}

static void save_dictionary_pref(void) {
  save_ini_keys(NULL, 0, 0, 1);
}

// Mini-eksplorator: katalogi + pliki .epub (własny UI pod dotyk)
#define BROWSE_MAX_ENTRIES 500
#define BROWSE_ROOT "/mnt/ext1"

enum {
  BROWSE_KIND_PARENT = 0,
  BROWSE_KIND_DIR = 1,
  BROWSE_KIND_EPUB = 2
};

typedef struct {
  int kind;
  char *label;
  char *fullpath;
} BrowseEntry;

static char g_browse_cwd[1024];
static BrowseEntry *g_browse_entries;
static int g_browse_count;
static int g_browse_cap;

static int path_is_skipped_dir(const char *name) {
  if (!name || name[0] == '\0') return 1;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return 1;
  if (name[0] == '.') return 1;
  if (strcasecmp(name, "system") == 0) return 1;
  if (strcmp(name, "Digital Editions") == 0) return 1;
  if (strcmp(name, "Adobe Digital Editions") == 0) return 1;
  if (strcasecmp(name, "applications") == 0) return 1;
  if (strcasecmp(name, "photo") == 0) return 1;
  if (strcasecmp(name, "music") == 0) return 1;
  if (strcasecmp(name, "playlists") == 0) return 1;
  if (strcasecmp(name, "current") == 0) return 1;
  return 0;
}

static void free_browse_entries(void) {
  if (g_browse_entries) {
    for (int i = 0; i < g_browse_count; i++) {
      free(g_browse_entries[i].label);
      free(g_browse_entries[i].fullpath);
    }
    free(g_browse_entries);
  }
  g_browse_entries = NULL;
  g_browse_count = 0;
  g_browse_cap = 0;
}

static int browse_ensure_cap(int need) {
  if (need <= g_browse_cap) return 1;
  int ncap = g_browse_cap ? g_browse_cap : 64;
  while (ncap < need) ncap *= 2;
  BrowseEntry *n = (BrowseEntry *)realloc(g_browse_entries, (size_t)ncap * sizeof(BrowseEntry));
  if (!n) return 0;
  g_browse_entries = n;
  g_browse_cap = ncap;
  return 1;
}

static void browse_add(int kind, const char *label, const char *fullpath) {
  if (g_browse_count >= BROWSE_MAX_ENTRIES) return;
  if (!browse_ensure_cap(g_browse_count + 1)) return;
  char *lb = (char *)malloc(strlen(label) + 1);
  if (!lb) return;
  strcpy(lb, label);
  char *fp = NULL;
  if (fullpath) {
    fp = (char *)malloc(strlen(fullpath) + 1);
    if (!fp) {
      free(lb);
      return;
    }
    strcpy(fp, fullpath);
  }
  g_browse_entries[g_browse_count].kind = kind;
  g_browse_entries[g_browse_count].label = lb;
  g_browse_entries[g_browse_count].fullpath = fp;
  g_browse_count++;
}

static int path_is_directory(const char *full, const char *name) {
  if (ends_with_caseinsensitive(name, EPUB_EXT) ||
      ends_with_caseinsensitive(name, ".fb2") ||
      ends_with_caseinsensitive(name, ".zip") ||
      ends_with_caseinsensitive(name, ".pdf") ||
      ends_with_caseinsensitive(name, ".djvu")) {
    return 0;
  }

  struct stat st;
  memset(&st, 0, sizeof(st));
  if (iv_stat(full, &st) == 0) return S_ISDIR(st.st_mode) ? 1 : 0;
  memset(&st, 0, sizeof(st));
  if (stat(full, &st) == 0) return S_ISDIR(st.st_mode) ? 1 : 0;

  DIR *d = opendir(full);
  if (d) {
    closedir(d);
    return 1;
  }
  d = iv_opendir(full);
  if (d) {
    iv_closedir(d);
    return 1;
  }
  return 0;
}

static int browse_cwd_is_root(void) {
  return strcmp(g_browse_cwd, BROWSE_ROOT) == 0 ||
         strcmp(g_browse_cwd, "/") == 0 ||
         strcmp(g_browse_cwd, FLASHDIR) == 0;
}

static const char *browse_title_path(void) {
  if (strncmp(g_browse_cwd, BROWSE_ROOT, strlen(BROWSE_ROOT)) == 0) {
    const char *rest = g_browse_cwd + strlen(BROWSE_ROOT);
    if (*rest == '\0' || strcmp(rest, "/") == 0) return "/";
    if (*rest == '/') return rest;
  }
  if (strncmp(g_browse_cwd, FLASHDIR, strlen(FLASHDIR)) == 0) {
    const char *rest = g_browse_cwd + strlen(FLASHDIR);
    if (*rest == '\0' || strcmp(rest, "/") == 0) return "/";
    if (*rest == '/') return rest;
  }
  return g_browse_cwd;
}

static void browse_parent_path(char *out, size_t outsz) {
  safe_strncpy(out, outsz, g_browse_cwd);
  char *slash = strrchr(out, '/');
  if (!slash) {
    safe_strncpy(out, outsz, BROWSE_ROOT);
    return;
  }
  if (slash == out) {
    out[1] = '\0';
    return;
  }
  *slash = '\0';
  if (out[0] == '\0') safe_strncpy(out, outsz, BROWSE_ROOT);
}

static void show_browser_list(void);
static void start_from_selected_file_if_ready(void);

static int browse_entry_cmp(const void *a, const void *b) {
  const BrowseEntry *ea = (const BrowseEntry *)a;
  const BrowseEntry *eb = (const BrowseEntry *)b;
  if (ea->kind != eb->kind) return ea->kind - eb->kind;
  const char *la = ea->label ? ea->label : "";
  const char *lb = eb->label ? eb->label : "";
  return strcasecmp(la, lb);
}

static int browse_footer_h(void) {
  int ph = PanelHeight();
  int need = BROWSE_FOOTER_H + ((ph > 0) ? ph : 0);
  return need;
}

static int browse_visible_rows(void) {
  int body = g.sh - g.browse_header_h - browse_footer_h();
  if (body < g.browse_row_h) return 1;
  return body / g.browse_row_h;
}

static void browse_clamp_sel(void) {
  if (g_browse_count <= 0) {
    g.browse_sel = 0;
    return;
  }
  if (g.browse_sel < 0) g.browse_sel = 0;
  if (g.browse_sel >= g_browse_count) g.browse_sel = g_browse_count - 1;
}

static void browse_clamp_scroll(void) {
  int rows = browse_visible_rows();
  int maxs = 0;
  if (g_browse_count > rows) maxs = g_browse_count - rows;
  if (g.browse_scroll < 0) g.browse_scroll = 0;
  if (g.browse_scroll > maxs) g.browse_scroll = maxs;
}

static void browse_scroll_by(int row_delta) {
  if (row_delta == 0) return;
  g.browse_scroll += row_delta;
  browse_clamp_scroll();
  /* Keep selection on-screen after a finger scroll. */
  {
    int rows = browse_visible_rows();
    if (g.browse_sel < g.browse_scroll) g.browse_sel = g.browse_scroll;
    if (g.browse_sel >= g.browse_scroll + rows)
      g.browse_sel = g.browse_scroll + rows - 1;
    browse_clamp_sel();
  }
}

static void browse_ensure_sel_visible(void) {
  int rows = browse_visible_rows();
  browse_clamp_sel();
  if (g.browse_sel < g.browse_scroll) g.browse_scroll = g.browse_sel;
  if (g.browse_sel >= g.browse_scroll + rows) {
    g.browse_scroll = g.browse_sel - rows + 1;
  }
  if (g.browse_scroll < 0) g.browse_scroll = 0;
}

static void draw_browser(void) {
  ClearScreen();

  if (g.browse_row_h <= 0) g.browse_row_h = BROWSE_ROW_H;
  if (g.browse_header_h <= 0) g.browse_header_h = BROWSE_HEADER_H;

  browse_clamp_sel();
  browse_ensure_sel_visible();

  int footer = browse_footer_h();
  int rows = browse_visible_rows();
  if (g_browse_count > rows) {
    int maxs = g_browse_count - rows;
    if (g.browse_scroll > maxs) g.browse_scroll = maxs;
  } else {
    g.browse_scroll = 0;
  }

  FillArea(0, 0, g.sw, g.browse_header_h, WHITE);
  if (g.font_browse_title) SetFont(g.font_browse_title, BLACK);
  else if (g.font_browse) SetFont(g.font_browse, BLACK);

  const char *path = browse_title_path();
  const char *folder_name = path;
  if (strcmp(path, "/") == 0) {
    folder_name = "Device storage";
  } else {
    const char *slash = strrchr(path, '/');
    if (slash && slash[1]) folder_name = slash + 1;
    else if (path[0] == '/' && path[1]) folder_name = path + 1;
  }

  DrawTextRect(20, 4, g.sw - 40, g.browse_header_h / 2 + 4,
               folder_name, ALIGN_LEFT | VALIGN_MIDDLE);
  if (g.font_ui) SetFont(g.font_ui, DGRAY);
  DrawTextRect(20, g.browse_header_h / 2 + 2, g.sw - 40, g.browse_header_h / 2 - 6,
               "Tap an item or use the buttons", ALIGN_LEFT | VALIGN_MIDDLE);
  DrawLine(0, g.browse_header_h - 2, g.sw, g.browse_header_h - 2, BLACK);

  for (int i = 0; i < rows; i++) {
    int idx = g.browse_scroll + i;
    if (idx >= g_browse_count) break;
    int y = g.browse_header_h + i * g.browse_row_h;
    BrowseEntry *e = &g_browse_entries[idx];
    const char *name = e->label ? e->label : "?";
    int selected = (idx == g.browse_sel);

    if (selected) {
      FillArea(0, y, g.sw, g.browse_row_h, BLACK);
      if (g.font_browse) SetFont(g.font_browse, WHITE);
      else if (g.font_ui) SetFont(g.font_ui, WHITE);
    } else {
      FillArea(0, y, g.sw, g.browse_row_h, WHITE);
      if (g.font_browse) SetFont(g.font_browse, BLACK);
      else if (g.font_ui) SetFont(g.font_ui, BLACK);
    }

    char left[320];
    if (e->kind == BROWSE_KIND_PARENT) {
      snprintf(left, sizeof(left), "‹  Back");
    } else {
      snprintf(left, sizeof(left), "%s", name);
    }

    DrawTextRect(24, y, g.sw - (e->kind == BROWSE_KIND_DIR ? 64 : 36),
                 g.browse_row_h, left, ALIGN_LEFT | VALIGN_MIDDLE);

    if (e->kind == BROWSE_KIND_DIR) {
      DrawTextRect(g.sw - 52, y, 40, g.browse_row_h, "›",
                   ALIGN_CENTER | VALIGN_MIDDLE);
    }

    if (!selected) {
      DrawLine(20, y + g.browse_row_h - 1, g.sw - 20, y + g.browse_row_h - 1, LGRAY);
    }
  }

  int fy = g.sh - footer;
  FillArea(0, fy, g.sw, footer, WHITE);
  DrawLine(0, fy, g.sw, fy, BLACK);
  if (g.font_ui) SetFont(g.font_ui, BLACK);

  char hint[128];
  if (g_browse_count <= 0) {
    snprintf(hint, sizeof(hint), "Empty folder · Home = exit");
  } else {
    snprintf(hint, sizeof(hint),
             "◄► select   MENU open   Home exit");
  }
  DrawTextRect(12, fy, g.sw - 24, BROWSE_FOOTER_H, hint,
               ALIGN_CENTER | VALIGN_MIDDLE);

  DrawPanel(NULL, "", APP_DISPLAY_NAME, -1);
  FullUpdate();
}

static void browse_activate_index(int idx) {
  if (idx < 0 || idx >= g_browse_count) return;
  BrowseEntry *e = &g_browse_entries[idx];

  if (e->kind == BROWSE_KIND_PARENT) {
    char parent[1024];
    browse_parent_path(parent, sizeof(parent));
    safe_strncpy(g_browse_cwd, sizeof(g_browse_cwd), parent);
    g.browse_scroll = 0;
    g.browse_sel = 0;
    show_browser_list();
    return;
  }
  if (e->kind == BROWSE_KIND_DIR && e->fullpath) {
    safe_strncpy(g_browse_cwd, sizeof(g_browse_cwd), e->fullpath);
    g.browse_scroll = 0;
    g.browse_sel = 0;
    show_browser_list();
    return;
  }
  if (e->kind == BROWSE_KIND_EPUB && e->fullpath) {
    safe_strncpy(g.selected_epub_path, sizeof(g.selected_epub_path), e->fullpath);
    g.file_selected = 1;
    g.browse_active = 0;
    start_from_selected_file_if_ready();
  }
}

static void show_browser_list(void) {
  free_browse_entries();

  g.browse_row_h = BROWSE_ROW_H;
  g.browse_header_h = BROWSE_HEADER_H;
  if (g.browse_text_h > 0 && g.browse_text_h + 28 > g.browse_row_h) {
    g.browse_row_h = g.browse_text_h + 28;
  }

  ShowHourglass();
  SetPanelType(1);

  if (!browse_cwd_is_root()) {
    browse_add(BROWSE_KIND_PARENT, "Back", NULL);
  }

  int used_iv = 0;
  DIR *d = opendir(g_browse_cwd);
  if (!d) {
    d = iv_opendir(g_browse_cwd);
    if (d) used_iv = 1;
  }

  if (!d) {
    HideHourglass();
    g.browse_active = 1;
    g.browse_row_h = BROWSE_ROW_H;
    g.browse_header_h = BROWSE_HEADER_H;
    ClearScreen();
    if (g.font_browse) SetFont(g.font_browse, BLACK);
    DrawTextRect(24, 80, g.sw - 48, 160,
                 "Cannot open folder.\n\n"
                 "Disconnect USB (PC Link)\nand press MENU.",
                 ALIGN_CENTER | VALIGN_TOP);
    DrawPanel(NULL, "", APP_DISPLAY_NAME, -1);
    FullUpdate();
    return;
  }

  struct dirent *ent;
  while ((ent = used_iv ? iv_readdir(d) : readdir(d)) != NULL) {
    if (ent->d_name[0] == '\0') continue;
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

    char full[1024];
    int n = snprintf(full, sizeof(full), "%s/%s", g_browse_cwd, ent->d_name);
    if (n <= 0 || n >= (int)sizeof(full)) continue;

    if (ends_with_caseinsensitive(ent->d_name, EPUB_EXT)) {
      browse_add(BROWSE_KIND_EPUB, ent->d_name, full);
      continue;
    }

    if (path_is_skipped_dir(ent->d_name)) continue;

#ifdef DT_DIR
    if (ent->d_type == DT_REG) continue;
    if (ent->d_type == DT_DIR) {
      browse_add(BROWSE_KIND_DIR, ent->d_name, full);
      continue;
    }
#endif

    if (path_is_directory(full, ent->d_name)) {
      browse_add(BROWSE_KIND_DIR, ent->d_name, full);
    }
  }

  if (used_iv) iv_closedir(d);
  else closedir(d);

  /* Sortuj: Wstecz, foldery A–Z, EPUB A–Z */
  if (g_browse_count > 1) {
    qsort(g_browse_entries, (size_t)g_browse_count, sizeof(BrowseEntry), browse_entry_cmp);
  }

  HideHourglass();
  g.browse_active = 1;
  g.file_dialog_opened = 1;
  if (g.browse_sel < 0 || g.browse_sel >= g_browse_count) g.browse_sel = 0;
  draw_browser();
}

/* Start eksploratora w /mnt/ext1 */
static void OpenFileDialog(void) {
  g.file_selected = 0;
  g.selected_epub_path[0] = '\0';
  free_browse_entries();
  g.browse_scroll = 0;
  g.browse_sel = 0;

  safe_strncpy(g_browse_cwd, sizeof(g_browse_cwd), BROWSE_ROOT);
  DIR *probe = opendir(BROWSE_ROOT);
  int probe_iv = 0;
  if (!probe) {
    probe = iv_opendir(BROWSE_ROOT);
    if (probe) probe_iv = 1;
  }
  if (probe) {
    if (probe_iv) iv_closedir(probe);
    else closedir(probe);
  } else {
    safe_strncpy(g_browse_cwd, sizeof(g_browse_cwd), FLASHDIR);
  }

  show_browser_list();
}

static struct {
  unsigned short width, height, depth, scanline;
  unsigned char data[SABLE_MARK_HEIGHT * SABLE_MARK_SCANLINE];
} sable_mark;

static struct {
  unsigned short width, height, depth, scanline;
  unsigned char data[GAME_LOGO_HEIGHT * GAME_LOGO_SCANLINE];
} game_logo;

static void init_splash_logos(void) {
  sable_mark.width = SABLE_MARK_W;
  sable_mark.height = SABLE_MARK_HEIGHT;
  sable_mark.depth = SABLE_MARK_DEPTH;
  sable_mark.scanline = SABLE_MARK_SCANLINE;
  memcpy(sable_mark.data, sable_mark_data, sizeof(sable_mark_data));
  game_logo.width = GAME_LOGO_W;
  game_logo.height = GAME_LOGO_HEIGHT;
  game_logo.depth = GAME_LOGO_DEPTH;
  game_logo.scanline = GAME_LOGO_SCANLINE;
  memcpy(game_logo.data, game_logo_data, sizeof(game_logo_data));
}

static void draw_centered_logo(const ibitmap *logo) {
  int x = (g.sw - logo->width) / 2;
  int y = (g.sh - logo->height) / 2;
  DrawBitmap(x, y, logo);
}

static void draw_splash(void) {
  ClearScreen();
  SetPanelType(0);
  FillArea(0, 0, g.sw, g.sh, WHITE);
  if (g.splash_phase == 0) {
    draw_centered_logo((const ibitmap *)&sable_mark);
    if (g.font_credit) {
      int credit_w;
      SetFont(g.font_credit, DGRAY);
      credit_w = StringWidth("made by Mateusz Blumensztajn");
      DrawString((g.sw - credit_w) / 2, g.sh - 56, "made by Mateusz Blumensztajn");
    }
  } else {
    draw_centered_logo((const ibitmap *)&game_logo);
  }
  FullUpdate();
}

static void splash_finish(void) {
  if (!g.splash_active) return;
  g.splash_active = 0;
  ClearTimer(splash_timer);
  SetPanelType(1);
  OpenFileDialog();
}

static void splash_advance(void) {
  if (!g.splash_active) return;
  if (g.splash_phase == 0) {
    g.splash_phase = 1;
    draw_splash();
    SetHardTimer(SPLASH_TIMER_NAME, splash_timer, SPLASH_GAME_MS);
    return;
  }
  splash_finish();
}

static void splash_timer(void) {
  splash_advance();
}

static void start_splash(void) {
  g.splash_active = 1;
  g.splash_phase = 0;
  draw_splash();
  SetHardTimer(SPLASH_TIMER_NAME, splash_timer, SPLASH_BRAND_MS);
}

static void start_from_selected_file_if_ready(void) {
  if (!g.file_selected) return;

  free_browse_entries();
  g.browse_active = 0;

  if (g.epub_path) {
    free(g.epub_path);
    g.epub_path = NULL;
  }
  g.epub_path = (char *)malloc(strlen(g.selected_epub_path) + 1);
  if (!g.epub_path) {
    Message(ICON_ERROR, APP_DISPLAY_NAME, "Out of memory — cannot open book.", 5000);
    g.file_selected = 0;
    show_browser_list();
    return;
  }
  strcpy(g.epub_path, g.selected_epub_path);

  ClearScreen();
  if (g.font_ui) SetFont(g.font_ui, BLACK);
  DrawTextRect(24, g.sh / 2 - 40, g.sw - 48, 80, "Loading EPUB…",
               ALIGN_CENTER | VALIGN_MIDDLE);
  FullUpdate();

  if (!parse_epub_to_words(g.epub_path)) {
    const char *msg = "Could not read this EPUB.\n"
                      "Try another book.\n"
                      "MENU returns to the list.";
    if (g.last_parse_err == PARSE_ERR_OOM) {
      msg = "Out of memory while loading.\n"
            "The book is too large or the device is low on RAM.";
    } else if (g.last_parse_err == PARSE_ERR_EMPTY) {
      msg = "No text in this EPUB\n"
            "(empty file or media-only).";
    } else if (g.last_parse_err == PARSE_ERR_TRUNC) {
      msg = "Could not load the whole book\n"
            "(out of memory — stopped to avoid truncated text).";
    } else if (g.last_parse_err == PARSE_ERR_OPEN) {
      msg = "Could not open the EPUB file.\n"
            "Check that USB is disconnected.";
    }
    Message(ICON_ERROR, APP_DISPLAY_NAME, msg, 6000);
    g.file_selected = 0;
    free(g.epub_path);
    g.epub_path = NULL;
    show_browser_list();
    return;
  }

  load_progress_and_set_next_index();
  load_wpm();
  g.playing = 0;
  g.reader_menu = READER_MENU_NONE;
  g.chrome_visible = 1;
  g.browse_active = 0;

  SetPanelType(0);

  stop_playback_timer();
  /* Soft start: panel pauzy z postępem / WPM — Start lub Wznów po tapnięciu */
  render_reader_full();

  g.file_selected = 0;
  g.file_dialog_opened = 0;
}

// Event handler
static int main_handler(int type, int par1, int par2) {
  if (type == EVT_INIT) {
    memset(&g, 0, sizeof(g));

    g.sw = ScreenWidth();
    g.sh = ScreenHeight();

    g.wpm = WPM_DEFAULT;
    load_wpm();
    g.font_word = OpenFont(DEFAULTFONT, WORD_FONT_SIZE, 1);
    g.font_ui = OpenFont(DEFAULTFONT, UI_FONT_SIZE, 1);
    g.font_credit = OpenFont(DEFAULTFONT, 18, 1);
    g.font_browse = OpenFont(DEFAULTFONT, BROWSE_FONT_SIZE, 1);
    g.font_browse_title = OpenFont(DEFAULTFONTB, BROWSE_TITLE_SIZE, 1);
    if (!g.font_browse_title) {
      g.font_browse_title = OpenFont(DEFAULTFONT, BROWSE_TITLE_SIZE, 1);
    }

    SetPanelType(1);
    init_splash_logos();

    if (!g.font_word || !g.font_ui) {
      Message(ICON_ERROR, APP_DISPLAY_NAME, "Could not open fonts", 5000);
      /* Bez fontów — od razu przeglądarka (bez splash) */
      g.splash_active = 0;
    } else {
      SetFont(g.font_word, BLACK);
      g.word_text_h = TextRectHeight(g.sw, "Hg", 0);
      if (g.word_text_h <= 0) g.word_text_h = WORD_FONT_SIZE + 4;

      SetFont(g.font_ui, BLACK);
      g.ui_text_h = TextRectHeight(g.sw, "Hg", 0);
      if (g.ui_text_h <= 0) g.ui_text_h = UI_FONT_SIZE + 2;

      if (g.font_browse) {
        SetFont(g.font_browse, BLACK);
        g.browse_text_h = TextRectHeight(g.sw, "Hg", 0);
        if (g.browse_text_h <= 0) g.browse_text_h = BROWSE_FONT_SIZE + 6;
      } else {
        g.font_browse = g.font_ui;
        g.browse_text_h = g.ui_text_h;
      }

      start_splash();
    }

    return 0;
  }

  if (type == EVT_SHOW) {
    if (g.splash_active) {
      draw_splash();
      return 0;
    }
    if (!g.file_dialog_opened && g.word_count <= 0) {
      g.file_dialog_opened = 1;
      OpenFileDialog();
    } else if (g.browse_active && g.word_count <= 0) {
      draw_browser();
    }

    start_from_selected_file_if_ready();
    return 0;
  }

  if (type == EVT_REPAINT) {
    if (g.splash_active) {
      draw_splash();
      return 0;
    }
    if (g.browse_active && g.word_count <= 0) {
      draw_browser();
      return 0;
    }
    if (g.word_count > 0 && !g.browse_active) {
      if (g.reader_menu == READER_MENU_CHAPTERS) {
        draw_chapter_picker();
        return 0;
      }
      if (g.reader_menu == READER_MENU_DICT) {
        draw_dictionary_panel();
        return 0;
      }
      if (g.reader_menu == READER_MENU_DICT_PICK) {
        draw_dict_picker();
        return 0;
      }
      render_reader_full();
      if (g.reader_menu == READER_MENU_WPM)
        menu_redraw();
      return 0;
    }
    start_from_selected_file_if_ready();
    return 0;
  }

  if (type == EVT_EXIT) {
    if (g.epub_path && g.word_count > 0) {
      save_progress();
      save_wpm();
      save_dictionary_pref();
    }
    clear_wpm_badge();
    ClearTimer(splash_timer);
    dict_close();
    free_book_data();
    if (g.epub_path) free(g.epub_path);
    free_browse_entries();
    if (g.font_word) CloseFont(g.font_word);
    if (g.font_ui) CloseFont(g.font_ui);
    if (g.font_credit) CloseFont(g.font_credit);
    if (g.font_browse && g.font_browse != g.font_ui) CloseFont(g.font_browse);
    if (g.font_browse_title && g.font_browse_title != g.font_browse &&
        g.font_browse_title != g.font_ui) {
      CloseFont(g.font_browse_title);
    }
    return 0;
  }

  /* Splash: tap or a key skips to the file list. Home still leaves the app. */
  if (g.splash_active) {
    if (type == EVT_KEYPRESS && par1 == KEY_HOME) {
      ClearTimer(splash_timer);
      g.splash_active = 0;
      CloseApp();
      return 0;
    }
    if (type == EVT_POINTERUP || type == EVT_KEYPRESS) {
      splash_finish();
      return 0;
    }
    if (type == EVT_POINTERDOWN || type == EVT_KEYRELEASE) {
      return 0;
    }
  }

  if (type == EVT_POINTERDOWN) {
    g.pointer_down_y = par2;
    g.pointer_down_valid = 1;
    return 0;
  }

  if (type == EVT_POINTERUP) {
    int up_x = par1;
    int up_y = par2;
    int down_y = g.pointer_down_valid ? g.pointer_down_y : up_y;
    int delta = down_y - up_y;
    g.pointer_down_valid = 0;

    /* Eksplorator */
    if (g.browse_active && g.word_count <= 0) {
      int rows = browse_visible_rows();
      /* Swipe up/down scrolls the list (natural: finger up → see items below). */
      if (abs(delta) >= 24) {
        int step = g.browse_row_h > 0 ? g.browse_row_h : BROWSE_ROW_H;
        int row_delta = delta / step;
        if (row_delta == 0) row_delta = (delta > 0) ? 1 : -1;
        browse_scroll_by(row_delta);
        draw_browser();
        return 0;
      }

      int list_bottom = g.sh - browse_footer_h();
      if (up_y >= g.browse_header_h && up_y < list_bottom) {
        int row = (up_y - g.browse_header_h) / g.browse_row_h;
        int idx = g.browse_scroll + row;
        if (row >= 0 && row < rows && idx >= 0 && idx < g_browse_count) {
          g.browse_sel = idx;
          int y = g.browse_header_h + row * g.browse_row_h;
          InvertAreaBW(0, y, g.sw, g.browse_row_h);
          PartialUpdate(0, y, g.sw, g.browse_row_h);
          browse_activate_index(idx);
        }
      }
      return 0;
    }

    /* Czytanie / pauza = panel opcji / rozdziały */
    if (g.word_count > 0 && !g.browse_active) {
      int bar_y = g.sh - pause_panel_h();

      if (g.reader_menu == READER_MENU_CHAPTERS) {
        int rows = chapter_list_rows();
        if (abs(delta) >= 24) {
          int step = g.browse_row_h > 0 ? g.browse_row_h : BROWSE_ROW_H;
          int row_delta = delta / step;
          if (row_delta == 0) row_delta = (delta > 0) ? 1 : -1;
          g.chapter_scroll += row_delta;
          if (g.chapter_scroll < 0) g.chapter_scroll = 0;
          {
            int maxs = 0;
            if (g.chapter_count > rows) maxs = g.chapter_count - rows;
            if (g.chapter_scroll > maxs) g.chapter_scroll = maxs;
          }
          if (g.chapter_sel < g.chapter_scroll) g.chapter_sel = g.chapter_scroll;
          if (g.chapter_sel >= g.chapter_scroll + rows)
            g.chapter_sel = g.chapter_scroll + rows - 1;
          draw_chapter_picker();
          return 0;
        }
        if (up_y >= g.browse_header_h && up_y < g.sh - CTRL_BAR_H) {
          int row = (up_y - g.browse_header_h) / g.browse_row_h;
          int idx = g.chapter_scroll + row;
          if (row >= 0 && row < rows && idx >= 0 && idx < g.chapter_count) {
            jump_to_chapter(idx);
          }
        }
        return 0;
      }

      if (g.reader_menu == READER_MENU_DICT_PICK) {
        int rows = dict_list_rows();
        if (abs(delta) >= 24) {
          int step = g.browse_row_h > 0 ? g.browse_row_h : BROWSE_ROW_H;
          int row_delta = delta / step;
          if (row_delta == 0) row_delta = (delta > 0) ? 1 : -1;
          g.dict_scroll += row_delta;
          if (g.dict_scroll < 0) g.dict_scroll = 0;
          {
            int maxs = 0;
            if (g.dict_count > rows) maxs = g.dict_count - rows;
            if (g.dict_scroll > maxs) g.dict_scroll = maxs;
          }
          if (g.dict_sel < g.dict_scroll) g.dict_sel = g.dict_scroll;
          if (g.dict_sel >= g.dict_scroll + rows)
            g.dict_sel = g.dict_scroll + rows - 1;
          draw_dict_picker();
          return 0;
        }
        if (up_y >= g.browse_header_h && up_y < g.sh - CTRL_BAR_H) {
          int row = (up_y - g.browse_header_h) / g.browse_row_h;
          int idx = g.dict_scroll + row;
          if (row >= 0 && row < rows && idx >= 0 && idx < g.dict_count) {
            g.dict_sel = idx;
            pick_dictionary_at(idx);
          }
        }
        return 0;
      }

      if (g.reader_menu == READER_MENU_DICT) {
        int bot_h = DICT_BAR_H + 8;
        int top_h = DICT_BAR_H;
        if (up_y < top_h) {
          if (up_x < (g.sw * 2) / 3) {
            open_dict_picker(1);
          } else {
            close_dictionary_panel();
          }
          return 0;
        }
        if (up_y >= g.sh - bot_h) {
          int third = g.sw / 3;
          if (up_x < third) {
            dict_step_word(-1);
          } else if (up_x >= 2 * third) {
            dict_step_word(+1);
          } else {
            close_dictionary_panel();
          }
          return 0;
        }
        return 0;
      }

      if (g.reader_menu == READER_MENU_WPM) {
        if (abs(delta) >= 40) {
          if (delta > 0) g.wpm += WPM_SWIPE_STEP;
          else g.wpm -= WPM_SWIPE_STEP;
          clamp_wpm();
          save_wpm();
          menu_redraw();
          return 0;
        }
        /* top: wstecz / spis */
        if (reader_has_top_bar() && up_y < TOP_BAR_H) {
          if (up_x < 72) {
            leave_book_to_browser();
          } else if (up_x < 144) {
            open_chapter_picker();
          } else {
            g.reader_menu = READER_MENU_NONE;
            render_reader_full();
          }
          return 0;
        }
        if (up_y >= bar_y) {
          if (up_x < g.sw / 3) {
            g.wpm -= WPM_STEP;
            clamp_wpm();
            save_wpm();
            menu_redraw();
          } else if (up_x > (2 * g.sw) / 3) {
            g.wpm += WPM_STEP;
            clamp_wpm();
            save_wpm();
            menu_redraw();
          } else {
            g.reader_menu = READER_MENU_NONE;
            render_reader_full();
          }
        }
        return 0;
      }

      /* Pause screen — mockup hit targets */
      if (pause_options_on()) {
        if (abs(delta) >= 40) {
          if (delta > 0) g.wpm += WPM_SWIPE_STEP;
          else g.wpm -= WPM_SWIPE_STEP;
          clamp_wpm();
          save_wpm();
          render_reader_full();
          return 0;
        }

        /* Whole Library/title chrome is a safe zone (taller = easier to hit). */
        if (up_y < PAUSE_TOP_H) {
          if (up_x < g.pause_lib_x1) leave_book_to_browser();
          return 0;
        }

        /* Tap empty word band (above dict card) = play; triangle stays too */
        if (up_y >= g.pause_word_y0 && up_y < g.pause_word_y1) {
          set_playing(1, 0);
          return 0;
        }

        if (pause_hit(up_x, up_y, g.pause_dict_x0, g.pause_dict_y0,
                      g.pause_dict_x1, g.pause_dict_y1)) {
          open_dict_picker(0);
          return 0;
        }

        if (pause_hit(up_x, up_y, g.pause_play_x0, g.pause_play_y0,
                      g.pause_play_x1, g.pause_play_y1)) {
          set_playing(1, 0);
          return 0;
        }

        if (pause_hit(up_x, up_y, g.pause_chap_x0, g.pause_chap_y0,
                      g.pause_chap_x1, g.pause_chap_y1)) {
          open_chapter_picker();
          return 0;
        }

        if (pause_hit(up_x, up_y, g.pause_wpm_x0, g.pause_wpm_y0,
                      g.pause_wpm_x1, g.pause_wpm_y1)) {
          int ww = g.pause_wpm_x1 - g.pause_wpm_x0;
          int rel = up_x - g.pause_wpm_x0;
          if (rel < ww / 3) {
            g.wpm -= WPM_STEP;
          } else if (rel > (2 * ww) / 3) {
            g.wpm += WPM_STEP;
          } else {
            /* center label — no-op (WPM shown inline) */
            return 0;
          }
          clamp_wpm();
          save_wpm();
          render_reader_full();
          return 0;
        }

        return 0;
      }

      /* Odtwarzanie immersyjne — swipe ±WPM, tap = pauza + panel opcji */
      if (abs(delta) >= 40) {
        if (delta > 0) g.wpm += WPM_SWIPE_STEP;
        else g.wpm -= WPM_SWIPE_STEP;
        clamp_wpm();
        save_wpm();
        if (g.playing) {
          restart_timer();
          show_wpm_badge();
        }
        return 0;
      }
      show_reader_chrome();
      return 0;
    }

    return 0;
  }

  if (type == EVT_KEYPRESS) {
    int key = par1;

    if (key == KEY_HOME) {
      if (g.epub_path && g.word_count > 0) {
        save_progress();
        save_wpm();
        save_dictionary_pref();
      }
      CloseApp();
      return 0;
    }

    if (g.browse_active && g.word_count <= 0) {
      if (key == KEY_BACK) {
        if (!browse_cwd_is_root()) {
          char parent[1024];
          browse_parent_path(parent, sizeof(parent));
          safe_strncpy(g_browse_cwd, sizeof(g_browse_cwd), parent);
          g.browse_scroll = 0;
          g.browse_sel = 0;
          show_browser_list();
        } else {
          CloseApp();
        }
        return 0;
      }
      if (key == KEY_MENU || key == KEY_OK) {
        browse_activate_index(g.browse_sel);
        return 0;
      }
      if (key == KEY_PREV || key == KEY_UP || key == KEY_PREV2) {
        g.browse_sel--;
        browse_clamp_sel();
        browse_ensure_sel_visible();
        draw_browser();
        return 0;
      }
      if (key == KEY_NEXT || key == KEY_DOWN || key == KEY_NEXT2) {
        g.browse_sel++;
        browse_clamp_sel();
        browse_ensure_sel_visible();
        draw_browser();
        return 0;
      }
      return 0;
    }

    /* Czytanie: Back = powrót do wyboru książki (nie wyjście z apki) */
    if (g.word_count > 0 && !g.browse_active) {
      if (key == KEY_BACK) {
        if (g.reader_menu == READER_MENU_DICT_PICK) {
          if (g.dict_pick_from_panel) {
            g.reader_menu = READER_MENU_DICT;
            draw_dictionary_panel();
          } else {
            g.reader_menu = READER_MENU_NONE;
            g.chrome_visible = 1;
            render_reader_full();
          }
          return 0;
        }
        if (g.reader_menu == READER_MENU_DICT ||
            g.reader_menu == READER_MENU_CHAPTERS ||
            g.reader_menu == READER_MENU_WPM) {
          g.reader_menu = READER_MENU_NONE;
          g.chrome_visible = 1;
          render_reader_full();
          return 0;
        }
        leave_book_to_browser();
        return 0;
      }

      if (key == KEY_MENU) {
        if (g.reader_menu == READER_MENU_DICT_PICK) {
          if (g.dict_pick_from_panel) {
            g.reader_menu = READER_MENU_DICT;
            draw_dictionary_panel();
          } else {
            g.reader_menu = READER_MENU_NONE;
            g.chrome_visible = 1;
            render_reader_full();
          }
          return 0;
        }
        if (g.reader_menu == READER_MENU_DICT ||
            g.reader_menu == READER_MENU_CHAPTERS ||
            g.reader_menu == READER_MENU_WPM) {
          g.reader_menu = READER_MENU_NONE;
          g.chrome_visible = 1;
          render_reader_full();
          return 0;
        }
        if (g.playing || !g.chrome_visible) show_reader_chrome();
        else set_playing(1, 0);
        return 0;
      }

      if (g.reader_menu == READER_MENU_CHAPTERS) {
        if (key == KEY_PREV || key == KEY_UP || key == KEY_PREV2) {
          g.chapter_sel--;
          if (g.chapter_sel < 0) g.chapter_sel = 0;
          draw_chapter_picker();
        } else if (key == KEY_NEXT || key == KEY_DOWN || key == KEY_NEXT2) {
          g.chapter_sel++;
          if (g.chapter_sel >= g.chapter_count) g.chapter_sel = g.chapter_count - 1;
          draw_chapter_picker();
        } else if (key == KEY_OK) {
          jump_to_chapter(g.chapter_sel);
        }
        return 0;
      }

      if (g.reader_menu == READER_MENU_DICT_PICK) {
        if (key == KEY_PREV || key == KEY_UP || key == KEY_PREV2) {
          g.dict_sel--;
          if (g.dict_sel < 0) g.dict_sel = 0;
          draw_dict_picker();
        } else if (key == KEY_NEXT || key == KEY_DOWN || key == KEY_NEXT2) {
          g.dict_sel++;
          if (g.dict_sel >= g.dict_count) g.dict_sel = g.dict_count - 1;
          draw_dict_picker();
        } else if (key == KEY_OK) {
          pick_dictionary_at(g.dict_sel);
        }
        return 0;
      }

      if (g.reader_menu == READER_MENU_DICT) {
        if (key == KEY_PREV || key == KEY_UP || key == KEY_PREV2 || key == KEY_LEFT) {
          dict_step_word(-1);
        } else if (key == KEY_NEXT || key == KEY_DOWN || key == KEY_NEXT2 ||
                   key == KEY_RIGHT) {
          dict_step_word(+1);
        } else if (key == KEY_OK) {
          close_dictionary_panel();
        }
        return 0;
      }

      if (g.reader_menu == READER_MENU_WPM) {
        if (key == KEY_PREV || key == KEY_UP || key == KEY_PREV2 || key == KEY_LEFT) {
          g.wpm -= WPM_STEP;
          clamp_wpm();
          save_wpm();
          menu_redraw();
        } else if (key == KEY_NEXT || key == KEY_DOWN || key == KEY_NEXT2 || key == KEY_RIGHT) {
          g.wpm += WPM_STEP;
          clamp_wpm();
          save_wpm();
          menu_redraw();
        } else if (key == KEY_OK) {
          g.reader_menu = READER_MENU_NONE;
          render_reader_full();
        }
        return 0;
      }

      /* Pause screen: ◄/► step one word (and refresh dictionary bar) */
      if (pause_options_on()) {
        if (key == KEY_PREV || key == KEY_UP || key == KEY_PREV2 || key == KEY_LEFT) {
          pause_step_word(-1);
          return 0;
        }
        if (key == KEY_NEXT || key == KEY_DOWN || key == KEY_NEXT2 || key == KEY_RIGHT) {
          pause_step_word(+1);
          return 0;
        }
      }

      if (key == KEY_OK) {
        if (g.playing) show_reader_chrome();
        else set_playing(1, 0);
        return 0;
      }
      return 0;
    }

    if (key == KEY_BACK) {
      CloseApp();
      return 0;
    }

    if (key == KEY_MENU) {
      if (g.word_count <= 0) OpenFileDialog();
      return 0;
    }

    return 0;
  }

  return 0;
}

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;

  // Uruchom InkView - aplikacja będzie obsługiwać EVT_* w main_handler
  InkViewMain(main_handler);
  return 0;
}

