// solve.js — a fast, exact drop-in for makefun-diff 1.0.0.
//
// run(input) returns makefun-diff 1.0.0's patch of { old, new }, as one
// string. Myers's greedy line diff with make.fun's own tie-break (a
// deletion wins when deletion and insertion reach the same point), the
// common prefix and suffix trimmed first, 3 lines of context per hunk,
// runs at most 6 kept lines apart sharing a hunk. Lines are interned to
// small integer ids, so equality is one integer compare, and the search
// keeps one V row per edit distance and walks the winning path back from
// the far end — no per-path objects, no history lists.
//
// This module is the fallback main.ts uses when no C compiler is present;
// the primary path is the native binary built from diff.c at run time.

const NONE = -2; // V-row slot: no path reaches this diagonal
const CONTEXT = 3; // kept lines a hunk shows before and after a run

/** A text's lines, each with its "\n" (the last one without, when the text does not end in one). */
function tokenize(text) {
  const parts = text.split('\n');
  const lines = [];
  const last = parts.length - 1;
  for (let i = 0; i < last; i++) lines.push(`${parts[i]}\n`);
  if (parts[last] !== '') lines.push(parts[last]);
  return lines;
}

/** Intern every line of both texts; returns the two id arrays. */
function intern(aLines, bLines) {
  const ids = new Map();
  const toIds = (lines) => {
    const out = new Int32Array(lines.length);
    for (let i = 0; i < lines.length; i++) {
      let id = ids.get(lines[i]);
      if (id === undefined) {
        id = ids.size;
        ids.set(lines[i], id);
      }
      out[i] = id;
    }
    return out;
  };
  return [toIds(aLines), toIds(bLines)];
}

/**
 * The edit script of the middle slices a[0..n), b[0..m): runs of
 * { kind, count } (0 keep, 1 delete, 2 insert), in order.
 */
function myersRuns(a, n, b, m) {
  if (n === 0 && m === 0) return [];
  const maxD = n + m;
  const v = new Array(maxD + 1);
  let foundD = -1;
  let foundK = 0;
  let foundX = -1;

  // d = 0: the snake from (-1, -1) on diagonal 0.
  {
    const row = new Int32Array(1);
    let x = -1;
    let y = -1;
    while (x + 1 < n && y + 1 < m && a[x + 1] === b[y + 1]) { x++; y++; }
    row[0] = x;
    v[0] = row;
    if (x + 1 >= n && y + 1 >= m) {
      foundD = 0;
      foundK = 0;
      foundX = x;
    }
  }

  const at = (d, k) => (k < -d || k > d ? NONE : v[d][k + d]);

  for (let d = 1; foundD < 0 && d <= maxD; d++) {
    const row = new Int32Array(2 * d + 1).fill(NONE);
    for (let k = -d; k <= d; k += 2) {
      const vd = at(d - 1, k - 1);
      const vu = at(d - 1, k + 1);
      // A move past the end of either text is no candidate.
      const canDel = vd !== NONE && vd + 1 < n;
      const canIns = vu !== NONE && vu - k < m;
      if (!canDel && !canIns) continue;
      // Further into the old text wins; a deletion wins a tie.
      let x;
      if (canDel && (!canIns || vd + 1 >= vu)) x = vd + 1;
      else x = vu;
      let y = x - k;
      while (x + 1 < n && y + 1 < m && a[x + 1] === b[y + 1]) { x++; y++; }
      row[k + d] = x;
      if (x + 1 >= n && y + 1 >= m) {
        foundD = d;
        foundK = k;
        foundX = x;
        break;
      }
    }
    v[d] = row;
  }
  if (foundD < 0) throw new Error('makefun-diff: the search ended without reaching both ends');

  // Walk the winning path back: at each distance the choice is remade
  // from the previous row exactly as the forward search made it.
  const rev = [];
  const push = (kind, count) => {
    if (count <= 0) return;
    const last = rev[rev.length - 1];
    if (last !== undefined && last.kind === kind) last.count += count;
    else rev.push({ kind, count });
  };
  let x = foundX;
  let y = x - foundK;
  let d = foundD;
  let k = foundK;
  while (d > 0) {
    const vd = at(d - 1, k - 1);
    const vu = at(d - 1, k + 1);
    const canDel = vd !== NONE && vd + 1 < n;
    const canIns = vu !== NONE && vu - k < m;
    let isDel;
    let lx;
    let ly;
    if (canDel && (!canIns || vd + 1 >= vu)) {
      isDel = true;
      lx = vd + 1;
      ly = lx - k;
    } else if (canIns) {
      isDel = false;
      lx = vu;
      ly = lx - k;
    } else {
      throw new Error('makefun-diff: backtrack found no predecessor');
    }
    push(0, x - lx); // the snake after this edit
    push(isDel ? 1 : 2, 1);
    if (isDel) { x = lx - 1; y = ly; k = k - 1; }
    else { x = lx; y = ly - 1; k = k + 1; }
    d--;
  }
  push(0, x + 1); // the d = 0 snake from (-1, -1)

  // Reverse, merging neighbours of one kind (the forward search merges
  // them the same way).
  const out = [];
  for (let i = rev.length - 1; i >= 0; i--) {
    const r = rev[i];
    const last = out[out.length - 1];
    if (last !== undefined && last.kind === r.kind) last.count += r.count;
    else out.push({ kind: r.kind, count: r.count });
  }
  return out;
}

/** A line as the patch writes it: its op, the line, a newline, and "%" on a line of its own when it had none. */
function written(op, line) {
  return line.endsWith('\n') ? `${op}${line}` : `${op}${line}\n%\n`;
}

/** makefun-diff 1.0.0's answer for one case's input. */
export function run(input) {
  if (input === null || typeof input !== 'object' || typeof input.old !== 'string' || typeof input.new !== 'string') {
    throw new TypeError('makefun-diff: the input is { old, new }, two strings');
  }
  const aLines = tokenize(input.old);
  const bLines = tokenize(input.new);
  const [a, b] = intern(aLines, bLines);
  const n = a.length;
  const m = b.length;
  // The common prefix, then the common suffix of what is left.
  let prefix = 0;
  while (prefix < n && prefix < m && a[prefix] === b[prefix]) prefix++;
  let suffix = 0;
  while (suffix < n - prefix && suffix < m - prefix && a[n - 1 - suffix] === b[m - 1 - suffix]) suffix++;
  const runs = [];
  const push = (kind, count) => {
    if (count <= 0) return;
    const last = runs[runs.length - 1];
    if (last !== undefined && last.kind === kind) last.count += count;
    else runs.push({ kind, count });
  };
  push(0, prefix);
  for (const r of myersRuns(a.subarray(prefix, n - suffix), n - prefix - suffix, b.subarray(prefix, m - suffix), m - prefix - suffix)) push(r.kind, r.count);
  push(0, suffix);

  // The change runs: each a stretch of deletions and insertions between two kept lines, at old line o and new line p.
  const changes = [];
  let o = 0;
  let p = 0;
  let deleted = 0;
  let inserted = 0;
  for (const r of runs) {
    if (r.kind === 0) {
      o += r.count;
      p += r.count;
      continue;
    }
    let c = changes.at(-1);
    if (c === undefined || c.o + c.dels !== o || c.p + c.ins !== p) {
      c = { o, p, dels: 0, ins: 0 };
      changes.push(c);
    }
    if (r.kind === 1) {
      c.dels += r.count;
      o += r.count;
      deleted += r.count;
    } else {
      c.ins += r.count;
      p += r.count;
      inserted += r.count;
    }
  }

  // The hunks: change runs at most 2 * CONTEXT kept lines apart share one.
  const hunks = [];
  for (const c of changes) {
    const h = hunks.at(-1);
    const prev = h?.at(-1);
    if (prev !== undefined && c.o - (prev.o + prev.dels) <= 2 * CONTEXT) h.push(c);
    else hunks.push([c]);
  }
  const out = [`makefun-diff/1 old=${n} new=${m} hunks=${hunks.length} deleted=${deleted} inserted=${inserted}\n`];
  for (const h of hunks) {
    const first = h[0];
    const last = h.at(-1);
    const oldStart = Math.max(0, first.o - CONTEXT);
    const newStart = first.p - (first.o - oldStart);
    const after = Math.min(CONTEXT, n - (last.o + last.dels));
    const oldEnd = last.o + last.dels + after;
    const newEnd = last.p + last.ins + after;
    out.push(`@ ${oldStart + 1} ${oldEnd - oldStart} ${newStart + 1} ${newEnd - newStart}\n`);
    let at = oldStart;
    for (const c of h) {
      for (; at < c.o; at++) out.push(written('=', aLines[at]));
      for (let i = 0; i < c.dels; i++) out.push(written('-', aLines[c.o + i]));
      for (let i = 0; i < c.ins; i++) out.push(written('+', bLines[c.p + i]));
      at = c.o + c.dels;
    }
    for (; at < oldEnd; at++) out.push(written('=', aLines[at]));
  }
  return out.join('');
}
