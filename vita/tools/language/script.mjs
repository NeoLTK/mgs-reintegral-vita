// GCL scripts and Codec (radio) dialogues, read as trees without executing
// or rewriting them. Port of RE:INTEGRAL's tools/language_script.py (MIT);
// layouts follow the recovered libgcl parser and menu/radiomes interpreter.
import { fail } from "./disc.mjs";

const EMPTY = Buffer.alloc(0);
const WIDTHS = new Map([[0, 0], [1, 2], [2, 1], [3, 1], [4, 1], [6, 2], [8, 2], [9, 4], [10, 4], [0x20, 1], [0x31, 1]]);
const hex = (n) => `0x${n.toString(16)}`;

/** A token: GCL codes as in the script, radio codes as 0x100 + code. */
export class Node {
  constructor(code, value = EMPTY, children = []) {
    this.code = code;
    this.value = value;
    this.children = children;
  }

  /** The value the shape compares: strings, numbers and speech references are left out. */
  shapeValue() {
    const c = this.code;
    return c === 7 || c === 10 || c === 0x102 || c === 0x101 || (c & 0xf0) === 0x10 ? EMPTY : this.value;
  }

  /** The structure of the tree, as a string that equals another tree's exactly when the shapes do. */
  shape() {
    this._shape ??= `(${this.code}:${this.shapeValue().toString("hex")}:${this.children.map((c) => c.shape()).join(",")})`;
    return this._shape;
  }

  /** The nodes of a code, in order (the node itself first, then its children's). */
  walk(code, out = []) {
    if (this.code === code) out.push(this);
    for (const child of this.children) child.walk(code, out);
    return out;
  }
}

class Reader {
  constructor(data, offset = 0, end = data.length) {
    this.data = data;
    this.pos = offset;
    this.end = end;
    if (!(offset >= 0 && offset <= end && end <= data.length)) fail("Script extent exceeds its resource");
  }

  take(size) {
    if (size < 0 || this.pos + size > this.end) fail("Truncated script token");
    const result = this.data.subarray(this.pos, this.pos + size);
    this.pos += size;
    return result;
  }

  number(size) {
    let value = 0;
    for (const byte of this.take(size)) value = value * 256 + byte;
    return value;
  }

  block(size) {
    return new Reader(this.take(size));
  }

  sequence(radio, depth) {
    const result = [];
    while (this.pos < this.end) result.push(radio ? this.radio(depth + 1) : this.gcl(depth + 1));
    return result;
  }

  gcl(depth = 0) {
    if (depth > 64) fail("Script nesting exceeds 64 levels");
    const code = this.number(1);
    if (WIDTHS.has(code) || (code & 0xf0) === 0x10) {
      return new Node(code, this.take((code & 0xf0) === 0x10 ? 3 : WIDTHS.get(code)));
    }
    if (code === 7) {
      const value = this.take(this.number(1));
      if (!value.length || value[value.length - 1] || value.subarray(0, value.length - 1).includes(0)) {
        fail("Invalid GCL string");
      }
      return new Node(code, value.subarray(0, value.length - 1));
    }
    if (code === 0x50) {
      const letter = this.take(1);
      this.take(1); // some original options have an inaccurate size field
      const children = [];
      while (this.pos < this.end && this.data[this.pos] !== 0 && this.data[this.pos] !== 0x50) {
        children.push(this.gcl(depth + 1));
      }
      return new Node(code, letter, children);
    }
    if (code !== 0x30 && code !== 0x40 && code !== 0x60 && code !== 0x70) fail(`Unsupported GCL token ${hex(code)}`);
    const width = code === 0x40 || code === 0x60 ? 2 : 1;
    const body = this.block(this.number(width) - width);
    const value = code === 0x60 || code === 0x70 ? body.take(2) : EMPTY;
    if (code === 0x60) body.take(1);
    return new Node(code, value, body.sequence(false, depth));
  }

  radio(depth = 0) {
    if (depth > 64) fail("Radio nesting exceeds 64 levels");
    const code = this.number(1);
    if (code === 0 || code === 0xff) return new Node(0x100 + code);
    const body = this.block(this.number(2) - 2);
    if (code === 1) {
      const speaker = body.take(6);
      const text = body.take(body.end - body.pos);
      if (!text.length || text[text.length - 1] || text.subarray(0, text.length - 1).includes(0)) {
        fail("Invalid radio text");
      }
      return new Node(0x101, text.subarray(0, text.length - 1), [new Node(0x103, speaker)]);
    }
    if (code === 2) return new Node(0x102, body.take(4), body.sequence(true, depth));
    if (code === 0x80) return new Node(0x180, EMPTY, body.sequence(true, depth));
    if (code === 5 || code === 7 || code === 8 || code === 0x40) {
      return new Node(0x100 + code, EMPTY, body.sequence(false, depth));
    }
    if (code === 0x10) {
      const children = [body.gcl(depth + 1), body.radio(depth + 1)];
      while (body.pos < body.end) {
        const branch = body.data[body.pos];
        if (branch === 0x11 || branch === 0x12) {
          body.take(1);
          children.push(new Node(0x100 + branch));
          if (branch === 0x12) children.push(body.gcl(depth + 1));
        } else {
          children.push(body.radio(depth + 1));
        }
      }
      return new Node(0x110, EMPTY, children);
    }
    if (code === 0x30) {
      const value = body.take(2);
      const children = [];
      while (body.pos < body.end) {
        const branch = body.number(1);
        if (branch === 0) break;
        if (branch !== 0x31) fail("Invalid radio random branch");
        children.push(new Node(0x131, body.take(2), [body.radio(depth + 1)]));
      }
      return new Node(0x130, value, children);
    }
    if (code === 4) {
      const value = body.take(2);
      let text = body.take(body.end - body.pos);
      let end = text.length;
      while (end > 0 && text[end - 1] === 0) --end;
      return new Node(0x104, value, [new Node(7, text.subarray(0, end))]);
    }
    if (code !== 3 && code !== 6) fail(`Unsupported radio token ${hex(code)}`);
    return new Node(0x100 + code, body.take(body.end));
  }
}

/** The procedures of a script resource (.g): id -> tree. */
export function procedures(data) {
  const reader = new Reader(data);
  const entries = [];
  for (;;) {
    const identity = reader.number(2);
    const offset = reader.number(2);
    if (identity === 0 && offset === 0) break;
    entries.push([identity, offset]);
  }
  const result = new Map();
  for (const [identity, offset] of entries) {
    result.set(identity, new Reader(data, offset + (identity === 0 ? 8 : reader.pos)).gcl());
  }
  return result;
}

/** The Codec dialogue at a byte offset of RADIO.DAT: [frequency bytes, tree]. */
export function dialogue(data, offset) {
  const reader = new Reader(data, offset);
  const header = reader.take(8);
  const node = reader.radio();
  if (node.code !== 0x180) fail("Radio reference does not point to a dialogue");
  return [header.subarray(0, 2), node];
}

/** Integral's radio reference: a sector (low 16 bits plus the top byte), not a byte offset. */
export const integralRadioOffset = (code) => ((code & 0xffff) + (code >>> 24)) * 2048;

/** The commands of a shape found once in each list, as [left, right]. */
function uniqueShapes(first, second) {
  const [groups, others] = [first, second].map((list) => {
    const commands = new Map();
    for (const command of list) {
      const shape = command.shape();
      if (!commands.has(shape)) commands.set(shape, []);
      commands.get(shape).push(command);
    }
    return commands;
  });
  const result = [];
  for (const [shape, left] of groups) {
    const right = others.get(shape);
    if (right && left.length === 1 && right.length === 1) result.push([left[0], right[0]]);
  }
  return result;
}

/** The commands (0x60) two versions of the same procedures share, as [id, left, right]. */
export function matchedCommands(first, second) {
  const result = [];
  const ids = [...first.keys()].filter((id) => second.has(id)).sort((a, b) => a - b);
  for (const id of ids) {
    const [a, b] = [first.get(id), second.get(id)];
    if (a.shape() === b.shape()) {
      const [left, right] = [a.walk(0x60), b.walk(0x60)];
      for (let i = 0; i < Math.min(left.length, right.length); ++i) result.push([id, left[i], right[i]]);
      continue;
    }
    for (const [left, right] of uniqueShapes(a.walk(0x60), b.walk(0x60))) result.push([id, left, right]);
  }
  return result;
}

/** Items of two lists paired in order by equal keys (a longest common subsequence); null if too long to align. */
export function alignInOrder(first, second, keyOf) {
  const [a, b] = [first.map((item) => keyOf(item, 0)), second.map((item) => keyOf(item, 1))];
  const [n, m] = [a.length, b.length];
  if (n * m > 4_000_000) return null;
  const table = Array.from({ length: n + 1 }, () => new Uint16Array(m + 1));
  for (let i = n - 1; i >= 0; --i) {
    for (let j = m - 1; j >= 0; --j) {
      table[i][j] = a[i] === b[j] ? table[i + 1][j + 1] + 1 : Math.max(table[i + 1][j], table[i][j + 1]);
    }
  }
  const pairs = [];
  for (let i = 0, j = 0; i < n && j < m; ) {
    if (a[i] === b[j]) pairs.push([first[i++], second[j++]]);
    else if (table[i + 1][j] >= table[i][j + 1]) ++i;
    else ++j;
  }
  return pairs;
}

/**
 * matchedCommands, but where the procedures differ, the commands `aligned`
 * selects are paired in order by `keyOf(command, side)` (0 Integral, 1 the
 * donor) rather than by a shape unique on both sides: a procedure with
 * commands of its own (Integral's Codec calls on 140.07, say) then still
 * pairs its repeated ones. The unique-shape rule still pairs the rest.
 */
export function alignedCommands(first, second, aligned, keyOf) {
  const result = [];
  const ids = [...first.keys()].filter((id) => second.has(id)).sort((a, b) => a - b);
  for (const id of ids) {
    const [a, b] = [first.get(id), second.get(id)];
    const [left, right] = [a.walk(0x60), b.walk(0x60)];
    if (a.shape() === b.shape()) {
      for (let i = 0; i < Math.min(left.length, right.length); ++i) result.push([id, left[i], right[i]]);
      continue;
    }
    const pairs = alignInOrder(left.filter(aligned), right.filter(aligned), keyOf) ?? [];
    const used = new Set(pairs.flat());
    for (const [x, y] of pairs) result.push([id, x, y]);
    for (const [x, y] of uniqueShapes(left, right)) if (!used.has(x) && !used.has(y)) result.push([id, x, y]);
  }
  return result;
}
