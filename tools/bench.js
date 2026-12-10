// Vex benchmark suite: representative workloads, each timed alone. One line per workload:
// "name result milliseconds". The result is printed so that each engine is seen to compute the same thing.
// Run by tools/bench.sh under this engine and under JavaScriptCore, each with and without its JITs.
const out = typeof print === 'function' ? print : console.log;
function time(name, work) {
  const start = Date.now();
  const result = work();
  out(name, result, Date.now() - start);
}

// Calls: a recursive function, nothing else.
function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
time('calls', () => fib(30));

// A counting loop of integer arithmetic and comparison.
time('loop', () => {
  let s = 0;
  for (let i = 0; i < 30000000; i++) { s = s + i; if (s > 1000000000) s = s - 1000000000; }
  return s;
});

// Property reads over an array of objects of one shape.
const points = [];
for (let i = 0; i < 1000; i++) points.push({ x: i, y: i * 2 });
time('fields', () => {
  let acc = 0;
  for (let r = 0; r < 3000; r++) for (let i = 0; i < points.length; i++) acc = acc + points[i].x - points[i].y;
  return acc;
});

// Method calls on class instances, with this.
class Counter {
  constructor() { this.count = 0; }
  add(n) { this.count += n; return this; }
}
time('methods', () => {
  const c = new Counter();
  for (let i = 0; i < 3000000; i++) c.add(i & 7);
  return c.count;
});

// Closures through the array methods.
const numbers = Array.from({ length: 100000 }, (_, i) => i);
time('closures', () => {
  let total = 0;
  for (let r = 0; r < 20; r++) total += numbers.map(n => n * 3).filter(n => n % 2 === 0).reduce((a, b) => a + b, 0);
  return total;
});

// Allocation: many short-lived objects and arrays.
time('objects', () => {
  let kept = 0;
  for (let i = 0; i < 1000000; i++) { const o = { a: i, b: [i, i + 1], c: 'x' }; kept += o.b[1] - o.a; }
  return kept;
});

// Strings: building, splitting, joining, templates.
time('strings', () => {
  let length = 0;
  for (let r = 0; r < 200; r++) {
    const parts = [];
    for (let i = 0; i < 1000; i++) parts.push(`item-${i}:${i % 7}`);
    const text = parts.join(',');
    length += text.split(',').filter(p => p.endsWith(':3')).join('|').length;
  }
  return length;
});

// JSON both ways.
const record = { id: 7, name: 'record', tags: ['a', 'b', 'c'], nested: { values: Array.from({ length: 50 }, (_, i) => i / 4) } };
time('json', () => {
  let size = 0;
  for (let i = 0; i < 20000; i++) size += JSON.parse(JSON.stringify(record)).nested.values.length;
  return size;
});

// A Map as a counter.
const words = [];
for (let i = 0; i < 200000; i++) words.push('w' + (i % 977));
time('map', () => {
  const m = new Map();
  for (const w of words) m.set(w, (m.get(w) || 0) + 1);
  return m.size;
});

// Sorting with a comparator.
time('sort', () => {
  let seed = 1;
  const values = Array.from({ length: 200000 }, () => (seed = (seed * 16807) % 2147483647));
  values.sort((a, b) => a - b);
  return values[1000];
});
