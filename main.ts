// main.ts — the program the harness runs (`node /bot/main.ts`, node 22).
// It reads every case from /input/cases.json (a JSON array of {id, input}),
// answers each one alone, and writes /output/answers.json: a JSON array of
// the answers, one per case and in the cases' order. Outside a container
// MAKEFUN_INPUT_DIR and MAKEFUN_OUTPUT_DIR stand in for /input and /output.
//
// The fast path is the native binary built from diff.c at run time: the
// repository ships C source only (no prebuilt binary), main.ts compiles it
// into a scratch directory (the harness mounts /bot read-only) and talks
// to it over pipes with length-prefixed frames. Any failure — no compiler,
// a failed build, a broken pipe — falls back to solve.js, the same exact
// algorithm in plain JavaScript, so the entry still answers every case.
//
// V8's incremental marking off, set before solve.js is imported so all of
// its work runs under it (the rules: the house baseline runs with
// --no-incremental-marking, and an entry may tune V8's flags too).

import { readFileSync, writeFileSync, mkdtempSync, existsSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { setFlagsFromString } from 'node:v8';
import { spawn, spawnSync } from 'node:child_process';

setFlagsFromString('--no-incremental-marking');

const INPUT_DIR = process.env.MAKEFUN_INPUT_DIR ?? '/input';
const OUTPUT_DIR = process.env.MAKEFUN_OUTPUT_DIR ?? '/output';

const cases = JSON.parse(readFileSync(join(INPUT_DIR, 'cases.json'), 'utf8')) as { id: string; input: unknown }[];

// ---------------------------------------------------------------- native

/** Compile diff.c into a scratch directory; the binary path, or null. */
function buildNative(): string | null {
  try {
    const here = dirname(fileURLToPath(import.meta.url));
    const src = join(here, 'diff.c');
    if (!existsSync(src)) return null;
    const dir = mkdtempSync(join(tmpdir(), 'diffbin-'));
    const bin = join(dir, 'diffbin');
    const tries: string[][] = [
      ['-O2', '-march=native', '-std=c11', '-o', bin, src],
      ['-O2', '-std=c11', '-o', bin, src],
    ];
    for (const args of tries) {
      const r = spawnSync('cc', args, { timeout: 8000 });
      if (r.status === 0 && !r.error && existsSync(bin)) return bin;
    }
    return null;
  } catch {
    return null;
  }
}

/** A byte stream that hands out exact reads, one frame at a time. */
class FrameReader {
  private chunks: Buffer[] = [];
  private total = 0;
  private wake: Array<() => void> = [];
  private closed = false;

  push(chunk: Buffer): void {
    this.chunks.push(chunk);
    this.total += chunk.length;
    const w = this.wake;
    this.wake = [];
    for (const fn of w) fn();
  }

  end(): void {
    this.closed = true;
    const w = this.wake;
    this.wake = [];
    for (const fn of w) fn();
  }

  private take(n: number): Buffer {
    const out = Buffer.allocUnsafe(n);
    let off = 0;
    while (off < n) {
      const head = this.chunks[0];
      const need = n - off;
      if (head.length <= need) {
        head.copy(out, off);
        off += head.length;
        this.chunks.shift();
        this.total -= head.length;
      } else {
        head.copy(out, off, 0, need);
        this.chunks[0] = head.subarray(need);
        this.total -= need;
        off = n;
      }
    }
    return out;
  }

  async readExact(n: number): Promise<Buffer> {
    while (this.total < n) {
      if (this.closed) throw new Error('diffbin closed the pipe early');
      await new Promise<void>((resolve) => this.wake.push(resolve));
    }
    return this.take(n);
  }

  async readFrame(): Promise<Buffer> {
    const hdr = await this.readExact(8);
    const len = Number(hdr.readBigUInt64LE(0));
    return this.readFrameBody(len);
  }

  private async readFrameBody(len: number): Promise<Buffer> {
    return this.readExact(len);
  }
}

function frameOf(text: string): Buffer {
  const body = Buffer.from(text, 'utf8');
  const hdr = Buffer.allocUnsafe(8);
  hdr.writeBigUInt64LE(BigInt(body.length), 0);
  return Buffer.concat([hdr, body]);
}

/** One case frame: the old text, then the new text, each length-prefixed. */
function caseFrame(input: { old: string; new: string }): Buffer {
  const oldBuf = Buffer.from(input.old, 'utf8');
  const newBuf = Buffer.from(input.new, 'utf8');
  const parts: Buffer[] = [];
  for (const b of [oldBuf, newBuf]) {
    const hdr = Buffer.allocUnsafe(8);
    hdr.writeBigUInt64LE(BigInt(b.length), 0);
    parts.push(hdr, b);
  }
  const body = Buffer.concat(parts);
  const hdr = Buffer.allocUnsafe(8);
  hdr.writeBigUInt64LE(BigInt(body.length), 0);
  return Buffer.concat([hdr, body]);
}

async function runNative(bin: string): Promise<unknown[]> {
  const child = spawn(bin, [], { stdio: ['pipe', 'pipe', 'inherit'] });
  const reader = new FrameReader();
  child.stdout.on('data', (c: Buffer) => reader.push(c));
  child.stdout.on('end', () => reader.end());
  const failure = new Promise<never>((_resolve, reject) => {
    child.on('error', reject);
    child.on('exit', (code) => {
      if (code !== 0) reject(new Error(`diffbin exited with ${code}`));
    });
  });
  const answers: unknown[] = [];
  try {
    for (const c of cases) {
      const input = c.input as { old: string; new: string };
      const req = caseFrame(input);
      const written = child.stdin.write(req);
      if (!written) {
        await Promise.race([
          new Promise<void>((resolve) => child.stdin.once('drain', resolve)),
          failure,
        ]);
      }
      const patch = await Promise.race([reader.readFrame(), failure]);
      answers.push(patch.toString('utf8'));
    }
  } finally {
    child.stdin.end();
  }
  await Promise.race([
    new Promise<void>((resolve) => child.on('exit', () => resolve())),
    failure,
  ]);
  return answers;
}

// ---------------------------------------------------------------- driver

let answers: unknown[] | null = null;
const bin = buildNative();
if (bin !== null) {
  try {
    answers = await runNative(bin);
  } catch {
    answers = null; // any native failure falls back to solve.js
  }
}
if (answers === null) {
  const { run } = (await import(new URL('./solve.js', import.meta.url).href)) as { run: (input: unknown) => unknown };
  answers = [];
  for (const c of cases) answers.push(run(c.input));
}
writeFileSync(join(OUTPUT_DIR, 'answers.json'), JSON.stringify(answers));
