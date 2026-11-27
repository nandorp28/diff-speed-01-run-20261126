// diffbin — a fast, exact drop-in for makefun-diff 1.0.0.
//
// A standalone program that reads cases on stdin and writes patches on
// stdout, one framed message per case: 8-byte little-endian length, then
// the bytes. A case frame is the old text followed by the new text, each
// length-prefixed the same way; the reply frame is the patch text.
//
// The algorithm is Myers's greedy line diff with make.fun's own tie-break
// (a deletion wins when deletion and insertion reach the same point), the
// common prefix and suffix trimmed first, and the patch rendered with
// 3 lines of context, runs at most 6 kept lines apart sharing a hunk.
// Lines are interned to small integer ids, so equality is one integer
// compare, and the search keeps one V row per edit distance and walks the
// winning path back from the far end — no per-path objects, no history
// lists, one integer per diagonal per distance.
//
// Usage: diffbin < cases.bin > patches.bin   (binary protocol, see above)

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>

#define NONE (-2)          // V-row slot: no path reaches this diagonal
#define CONTEXT 3          // kept lines a hunk shows before/after a run

static void die(const char *msg) {
  fprintf(stderr, "diffbin: %s\n", msg);
  exit(1);
}

static void *xmalloc(size_t n) {
  void *p = malloc(n ? n : 1);
  if (!p) die("out of memory");
  return p;
}

static void *xrealloc(void *p, size_t n) {
  void *q = realloc(p, n ? n : 1);
  if (!q) die("out of memory");
  return q;
}

// ------------------------------------------------------------------ I/O

static void read_exact(uint8_t *buf, size_t n) {
  while (n > 0) {
    ssize_t r = read(STDIN_FILENO, buf, n);
    if (r == 0) die("unexpected end of input");
    if (r < 0) die("read failed");
    buf += r;
    n -= (size_t)r;
  }
}

static void write_all(const uint8_t *buf, size_t n) {
  while (n > 0) {
    ssize_t w = write(STDOUT_FILENO, buf, n);
    if (w <= 0) die("write failed");
    buf += w;
    n -= (size_t)w;
  }
}

// One framed message; returns 0 at a clean EOF before any byte, else 1.
static int read_frame(uint8_t **out, uint64_t *out_len) {
  uint8_t hdr[8];
  size_t got = 0;
  while (got < 8) {
    ssize_t r = read(STDIN_FILENO, hdr + got, 8 - got);
    if (r == 0) {
      if (got == 0) return 0;
      die("truncated frame header");
    }
    if (r < 0) die("read failed");
    got += (size_t)r;
  }
  uint64_t n = 0;
  for (int i = 7; i >= 0; i--) n = (n << 8) | hdr[i];
  uint8_t *buf = xmalloc((size_t)n + 1);
  read_exact(buf, (size_t)n);
  buf[n] = 0;
  *out = buf;
  *out_len = n;
  return 1;
}

static void write_frame(const uint8_t *buf, uint64_t n) {
  uint8_t hdr[8];
  for (int i = 0; i < 8; i++) hdr[i] = (uint8_t)(n >> (8 * i));
  write_all(hdr, 8);
  write_all(buf, (size_t)n);
}

// ------------------------------------------------------------------ lines

typedef struct {
  const uint8_t *ptr;
  uint32_t len;
} Span;

// Cut a text into lines: after every '\n', and a last line with no '\n'
// is a line too. The empty text has no lines.
static Span *split_lines(const uint8_t *text, uint64_t len, uint32_t *count_out) {
  uint32_t count = 0;
  for (uint64_t i = 0; i < len; i++) {
    if (text[i] == '\n') count++;
  }
  if (len > 0 && text[len - 1] != '\n') count++;
  Span *lines = xmalloc(count * sizeof(Span));
  uint32_t n = 0;
  uint64_t start = 0;
  for (uint64_t i = 0; i < len; i++) {
    if (text[i] == '\n') {
      lines[n].ptr = text + start;
      lines[n].len = (uint32_t)(i + 1 - start);
      n++;
      start = i + 1;
    }
  }
  if (start < len) {
    lines[n].ptr = text + start;
    lines[n].len = (uint32_t)(len - start);
    n++;
  }
  *count_out = n;
  return lines;
}

// ------------------------------------------------------------------ interning

typedef struct {
  uint64_t hash;
  uint32_t len;
  const uint8_t *ptr;
  uint32_t id;
  uint8_t used;
} InternSlot;

static uint64_t span_hash(const uint8_t *p, uint32_t len) {
  uint64_t h = 1469598103934665603ULL;
  for (uint32_t i = 0; i < len; i++) {
    h ^= p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

// Intern every line of both texts; returns the two id arrays (owned).
static void intern(const Span *a_lines, uint32_t na, const Span *b_lines, uint32_t nb,
                   uint32_t **a_out, uint32_t **b_out) {
  uint64_t total = (uint64_t)na + nb;
  uint64_t cap = 64;
  while (cap < total * 2 + 16) cap *= 2;
  InternSlot *table = xmalloc(cap * sizeof(InternSlot));
  memset(table, 0, cap * sizeof(InternSlot));
  uint64_t mask = cap - 1;
  uint32_t next_id = 0;
  uint32_t *a = xmalloc((na ? na : 1) * sizeof(uint32_t));
  uint32_t *b = xmalloc((nb ? nb : 1) * sizeof(uint32_t));
  const Span *sides[2] = {a_lines, b_lines};
  const uint32_t counts[2] = {na, nb};
  uint32_t *outs[2] = {a, b};
  for (int side = 0; side < 2; side++) {
    for (uint32_t i = 0; i < counts[side]; i++) {
      Span s = sides[side][i];
      uint64_t h = span_hash(s.ptr, s.len);
      uint64_t j = h & mask;
      while (1) {
        InternSlot *slot = &table[j];
        if (!slot->used) {
          slot->used = 1;
          slot->hash = h;
          slot->len = s.len;
          slot->ptr = s.ptr;
          slot->id = next_id++;
          outs[side][i] = slot->id;
          break;
        }
        if (slot->hash == h && slot->len == s.len && memcmp(slot->ptr, s.ptr, s.len) == 0) {
          outs[side][i] = slot->id;
          break;
        }
        j = (j + 1) & mask;
      }
    }
  }
  free(table);
  *a_out = a;
  *b_out = b;
}

// ------------------------------------------------------------------ Myers

// Snake from (x, y): furthest point on this diagonal over equal lines.
static inline int32_t snake_to(const uint32_t *a, int32_t n, const uint32_t *b, int32_t m,
                               int32_t x, int32_t y) {
  int32_t max = n - 1 - x;
  int32_t alt = m - 1 - y;
  if (alt < max) max = alt;
  const uint32_t *ap = a + x + 1;
  const uint32_t *bp = b + y + 1;
  int32_t l = 0;
  while (l + 4 <= max && ap[l] == bp[l] && ap[l + 1] == bp[l + 1] &&
         ap[l + 2] == bp[l + 2] && ap[l + 3] == bp[l + 3]) l += 4;
  while (l < max && ap[l] == bp[l]) l++;
  return x + l;
}


typedef struct {
  int8_t kind; // 0 keep, 1 delete, 2 insert
  int32_t count;
} Run;

typedef struct {
  Run *runs;
  size_t len;
  size_t cap;
} RunList;

static void runs_push(RunList *l, int8_t kind, int32_t count) {
  if (count <= 0) return;
  if (l->len > 0 && l->runs[l->len - 1].kind == kind) {
    l->runs[l->len - 1].count += count;
    return;
  }
  if (l->len == l->cap) {
    l->cap = l->cap ? l->cap * 2 : 16;
    l->runs = xrealloc(l->runs, l->cap * sizeof(Run));
  }
  l->runs[l->len].kind = kind;
  l->runs[l->len].count = count;
  l->len++;
}

// The edit script of the middle slices a[0..n), b[0..m): runs of keep /
// delete / insert, in order. V rows are kept, one per edit distance, so
// the winning path is walked back from the far end.
static Run *myers_runs(const uint32_t *a, int32_t n, const uint32_t *b, int32_t m,
                       size_t *runs_out) {
  if (n == 0 && m == 0) {
    *runs_out = 0;
    return NULL;
  }
  // Worst-case edit distance: every line deleted and inserted.
  int32_t max_d = n + m;
  int32_t **v = xmalloc((max_d + 1) * sizeof(int32_t *));
  int32_t found_d = -1;
  int32_t found_k = 0;
  int32_t found_x = -1;

  // d = 0: the snake from (-1, -1) on diagonal 0.
  {
    int32_t *row = xmalloc(sizeof(int32_t));
    int32_t x = snake_to(a, n, b, m, -1, -1);
    int32_t y = x;
    row[0] = x;
    v[0] = row;
    if (x + 1 >= n && y + 1 >= m) {
      found_d = 0;
      found_k = 0;
      found_x = x;
    }
  }

  for (int32_t d = 1; found_d < 0 && d <= max_d; d++) {
    int32_t *row = xmalloc((size_t)(2 * d + 1) * sizeof(int32_t));
    for (int32_t i = 0; i < 2 * d + 1; i++) row[i] = NONE;
    for (int32_t k = -d; k <= d; k += 2) {
      // Previous row holds diagonals -(d-1)..(d-1); k-1 and k+1 may lie
      // outside it, which means no path reaches them.
      int32_t vd = NONE, vu = NONE;
      if (k - 1 >= -(d - 1) && k - 1 <= d - 1) vd = v[d - 1][(k - 1) + (d - 1)];
      if (k + 1 >= -(d - 1) && k + 1 <= d - 1) vu = v[d - 1][(k + 1) + (d - 1)];
      // A move past the end of either text is no candidate.
      int can_del = vd != NONE && vd + 1 < n;
      int can_ins = vu != NONE && vu - k < m;
      if (!can_del && !can_ins) continue;
      // Further into the old text wins; a deletion wins a tie.
      int32_t x;
      if (can_del && (!can_ins || vd + 1 >= vu)) x = vd + 1;
      else x = vu;
      int32_t y = x - k;
      x = snake_to(a, n, b, m, x, y);
      row[k + d] = x;
      if (x + 1 >= n && y + 1 >= m) {
        found_d = d;
        found_k = k;
        found_x = x;
        break;
      }
    }
    v[d] = row;
  }
  if (found_d < 0) die("search ended without reaching both ends");

  // Walk the winning path back: at each distance the choice is remade
  // from the previous row exactly as the forward search made it.
  RunList rev = {0, 0, 0};
  int32_t x = found_x;
  int32_t y = x - found_k;
  int32_t d = found_d;
  int32_t k = found_k;
  while (d > 0) {
    int32_t vd = NONE, vu = NONE;
    if (k - 1 >= -(d - 1) && k - 1 <= d - 1) vd = v[d - 1][(k - 1) + (d - 1)];
    if (k + 1 >= -(d - 1) && k + 1 <= d - 1) vu = v[d - 1][(k + 1) + (d - 1)];
    int can_del = vd != NONE && vd + 1 < n;
    int can_ins = vu != NONE && vu - k < m;
    int is_del;
    int32_t lx, ly;
    if (can_del && (!can_ins || vd + 1 >= vu)) {
      is_del = 1;
      lx = vd + 1;
      ly = lx - k;
    } else if (can_ins) {
      is_del = 0;
      lx = vu;
      ly = lx - k;
    } else {
      die("backtrack found no predecessor");
    }
    if (x < lx) die("backtrack snake runs backwards");
    runs_push(&rev, 0, x - lx); // the snake after this edit
    runs_push(&rev, is_del ? 1 : 2, 1);
    if (is_del) { x = lx - 1; y = ly; k = k - 1; }
    else { x = lx; y = ly - 1; k = k + 1; }
    d--;
  }
  runs_push(&rev, 0, x + 1); // the d = 0 snake from (-1, -1)
  (void)y;

  for (int32_t i = 0; i <= found_d; i++) free(v[i]);
  free(v);

  // Reverse, merging neighbours of one kind (the forward search merges
  // them the same way).
  Run *out = xmalloc((rev.len ? rev.len : 1) * sizeof(Run));
  size_t nout = 0;
  for (size_t i = rev.len; i-- > 0;) {
    if (nout > 0 && out[nout - 1].kind == rev.runs[i].kind) out[nout - 1].count += rev.runs[i].count;
    else out[nout++] = rev.runs[i];
  }
  free(rev.runs);
  *runs_out = nout;
  return out;
}

// ------------------------------------------------------------------ patch

typedef struct {
  uint8_t *buf;
  size_t len;
  size_t cap;
} Str;

static void str_reserve(Str *s, size_t extra) {
  if (s->len + extra > s->cap) {
    while (s->len + extra > s->cap) s->cap = s->cap ? s->cap * 2 : 1024;
    s->buf = xrealloc(s->buf, s->cap);
  }
}

static void str_add(Str *s, const void *p, size_t n) {
  str_reserve(s, n);
  memcpy(s->buf + s->len, p, n);
  s->len += n;
}

static void str_adds(Str *s, const char *p) { str_add(s, p, strlen(p)); }

static void str_addf(Str *s, const char *fmt, ...) {
  char tmp[160];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  if (n < 0) die("format failed");
  str_add(s, tmp, (size_t)n);
}

// One patch line: its op, the line, a newline, and '%' on a line of its
// own when the line had none.
static void str_written(Str *s, char op, const Span *line) {
  str_add(s, &op, 1);
  str_add(s, line->ptr, line->len);
  if (line->len == 0 || line->ptr[line->len - 1] != '\n') str_adds(s, "\n%\n");
}

typedef struct {
  int32_t o, p;    // old / new line where the change starts
  int32_t dels, ins;
} Change;

// The whole patch of { old, new }.
static Str diff_patch(const uint8_t *old_text, uint64_t old_len,
                      const uint8_t *new_text, uint64_t new_len) {
  uint32_t na, nb;
  Span *a_lines = split_lines(old_text, old_len, &na);
  Span *b_lines = split_lines(new_text, new_len, &nb);
  uint32_t *a = NULL, *b = NULL;
  intern(a_lines, na, b_lines, nb, &a, &b);

  int32_t n = (int32_t)na, m = (int32_t)nb;
  int32_t prefix = 0;
  while (prefix < n && prefix < m && a[prefix] == b[prefix]) prefix++;
  int32_t suffix = 0;
  while (suffix < n - prefix && suffix < m - prefix && a[n - 1 - suffix] == b[m - 1 - suffix]) suffix++;

  size_t mid_len = 0;
  Run *mid = myers_runs(a + prefix, n - prefix - suffix, b + prefix, m - prefix - suffix, &mid_len);

  // Full run list: prefix keeps, middle runs, suffix keeps.
  RunList runs = {0, 0, 0};
  runs_push(&runs, 0, prefix);
  for (size_t i = 0; i < mid_len; i++) runs_push(&runs, mid[i].kind, mid[i].count);
  runs_push(&runs, 0, suffix);
  free(mid);

  // Change runs: stretches of deletions/insertions between kept lines.
  Change *changes = xmalloc((runs.len ? runs.len : 1) * sizeof(Change));
  size_t nchanges = 0;
  int32_t o = 0, p = 0, deleted = 0, inserted = 0;
  for (size_t i = 0; i < runs.len; i++) {
    Run r = runs.runs[i];
    if (r.kind == 0) { o += r.count; p += r.count; continue; }
    Change *c = NULL;
    if (nchanges > 0) {
      Change *last = &changes[nchanges - 1];
      if (last->o + last->dels == o && last->p + last->ins == p) c = last;
    }
    if (!c) {
      c = &changes[nchanges++];
      c->o = o; c->p = p; c->dels = 0; c->ins = 0;
    }
    if (r.kind == 1) { c->dels += r.count; o += r.count; deleted += r.count; }
    else { c->ins += r.count; p += r.count; inserted += r.count; }
  }

  // Hunks: change runs at most 2 * CONTEXT kept lines apart share one.
  // Hunk boundaries are change indexes; a hunk holds a run of changes.
  size_t *hunk_start = xmalloc((nchanges ? nchanges : 1) * sizeof(size_t));
  size_t *hunk_end = xmalloc((nchanges ? nchanges : 1) * sizeof(size_t));
  size_t nhunks = 0;
  for (size_t i = 0; i < nchanges; i++) {
    if (nhunks > 0) {
      Change *prev = &changes[hunk_end[nhunks - 1] - 1];
      if (changes[i].o - (prev->o + prev->dels) <= 2 * CONTEXT) {
        hunk_end[nhunks - 1] = i + 1;
        continue;
      }
    }
    hunk_start[nhunks] = i;
    hunk_end[nhunks] = i + 1;
    nhunks++;
  }

  Str s = {0, 0, 0};
  str_addf(&s, "makefun-diff/1 old=%d new=%d hunks=%d deleted=%d inserted=%d\n",
           n, m, (int32_t)nhunks, deleted, inserted);
  for (size_t h = 0; h < nhunks; h++) {
    Change *first = &changes[hunk_start[h]];
    Change *last = &changes[hunk_end[h] - 1];
    int32_t old_start = first->o - CONTEXT;
    if (old_start < 0) old_start = 0;
    int32_t new_start = first->p - (first->o - old_start);
    int32_t after = CONTEXT;
    if (after > n - (last->o + last->dels)) after = n - (last->o + last->dels);
    int32_t old_end = last->o + last->dels + after;
    int32_t new_end = last->p + last->ins + after;
    str_addf(&s, "@ %d %d %d %d\n", old_start + 1, old_end - old_start,
             new_start + 1, new_end - new_start);
    int32_t at = old_start;
    for (size_t i = hunk_start[h]; i < hunk_end[h]; i++) {
      Change *c = &changes[i];
      for (; at < c->o; at++) str_written(&s, '=', &a_lines[at]);
      for (int32_t j = 0; j < c->dels; j++) str_written(&s, '-', &a_lines[c->o + j]);
      for (int32_t j = 0; j < c->ins; j++) str_written(&s, '+', &b_lines[c->p + j]);
      at = c->o + c->dels;
    }
    for (; at < old_end; at++) str_written(&s, '=', &a_lines[at]);
  }

  free(hunk_start);
  free(hunk_end);
  free(changes);
  free(runs.runs);
  free(a);
  free(b);
  free(a_lines);
  free(b_lines);
  return s;
}

// ------------------------------------------------------------------ main

int main(void) {
  for (;;) {
    uint8_t *frame = NULL;
    uint64_t frame_len = 0;
    if (!read_frame(&frame, &frame_len)) return 0;
    // A case frame: old text, then new text, each length-prefixed.
    if (frame_len < 16) die("short case frame");
    uint64_t old_len = 0, new_len = 0;
    for (int i = 7; i >= 0; i--) old_len = (old_len << 8) | frame[i];
    if (frame_len < 8 + old_len + 8) die("short case frame");
    const uint8_t *old_text = frame + 8;
    const uint8_t *nl = frame + 8 + old_len;
    for (int i = 7; i >= 0; i--) new_len = (new_len << 8) | nl[i];
    if (frame_len != 8 + old_len + 8 + new_len) die("long case frame");
    const uint8_t *new_text = nl + 8;
    Str patch = diff_patch(old_text, old_len, new_text, new_len);
    write_frame(patch.buf, patch.len);
    free(patch.buf);
    free(frame);
  }
}
