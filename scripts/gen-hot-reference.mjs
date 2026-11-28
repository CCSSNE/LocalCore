// Build-time generator: extracts the REAL parsing/validation source into a TS module.
// No hand-written summaries. Any source change is reflected after `node scripts/gen-hot-reference.mjs`.
import {readFileSync, writeFileSync} from 'node:fs';
import {fileURLToPath} from 'node:url';
import {dirname, resolve} from 'node:path';

const root = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const read = rel => readFileSync(resolve(root, rel), 'utf8').replace(/\r\n/g, '\n');
const out = resolve(root, 'HotReference.generated.ts');

// Capture a balanced-brace block starting at the first line containing `anchor`.
// Strings, template literals and comments are skipped so braces inside them do not count.
function extractBlock(src, anchor, label) {
  const lines = src.split('\n');
  const start = lines.findIndex(line => line.includes(anchor));
  if (start < 0) throw new Error(`[gen-hot-reference] anchor not found: ${label} (${anchor})`);
  const text = lines.slice(start).join('\n');
  const at = text.indexOf(anchor);
  let depth = 0, seen = false, quote = null, lineComment = false, blockComment = false;
  for (let i = at; i < text.length; i++) {
    const c = text[i], n = text[i + 1];
    if (lineComment) { if (c === '\n') lineComment = false; continue; }
    if (blockComment) { if (c === '*' && n === '/') { blockComment = false; i++; } continue; }
    if (quote) {
      if (c === '\\') { i++; continue; }
      if (c === quote) quote = null;
      continue;
    }
    if (c === '/' && n === '/') { lineComment = true; i++; continue; }
    if (c === '/' && n === '*') { blockComment = true; i++; continue; }
    if (c === '"' || c === "'" || c === '`') { quote = c; continue; }
    if (c === '{') { depth++; seen = true; }
    else if (c === '}') {
      depth--;
      if (seen && depth === 0) {
        const end = text[i + 1] === ';' ? i + 2 : i + 1;
        return text.slice(0, end);
      }
    }
  }
  throw new Error(`[gen-hot-reference] unbalanced block: ${label}`);
}

// Type aliases are brace-balanced per union member; capture lines up to the first blank line.
function extractType(src, anchor, label) {
  const lines = src.split('\n');
  const start = lines.findIndex(line => line.includes(anchor));
  if (start < 0) throw new Error(`[gen-hot-reference] anchor not found: ${label} (${anchor})`);
  const block = [];
  for (let i = start; i < lines.length; i++) {
    if (i > start && lines[i].trim() === '') break;
    block.push(lines[i]);
  }
  return block.join('\n');
}

const app = read('App.tsx');
const java = read('android/app/src/main/java/com/localcore/config/HotSettings.java');
const runtime = read('android/app/src/main/java/com/localcore/runtime/RuntimeManager.java');
const example = read('配置示例.txt');

const sections = [
  ['App.tsx :: HotControl', extractType(app, 'type HotControl =', 'HotControl')],
  ['App.tsx :: parseHotDefinitions', extractBlock(app, 'const parseHotDefinitions =', 'parseHotDefinitions')],
  ['App.tsx :: hotControlValueValid', extractBlock(app, 'const hotControlValueValid =', 'hotControlValueValid')],
  ['App.tsx :: mappedHotParams', extractBlock(app, 'const mappedHotParams =', 'mappedHotParams')],
  ['HotSettings.java :: 保存校验（全文）', java],
  ['RuntimeManager.java :: requestKey', extractBlock(runtime, 'private static String requestKey(', 'requestKey')],
  ['配置示例.txt :: 真实示例', example],
];

const header = [
  '// 热设置 JSON 解析参考 — 构建时从真实源码自动提取，禁止手工编辑。',
  '// 生成入口：scripts/gen-hot-reference.mjs；每个 section 标题后为源码原文。',
  '// 源码变动后重新编译 APK 即同步；本文件由 package.json build:android:release 自动刷新。',
  '',
].join('\n');

const body = sections.map(([title, code]) => `===== ${title} =====\n${code.trimEnd()}`).join('\n\n');
writeFileSync(out, header + 'export const HOT_JSON_REFERENCE = ' + JSON.stringify(body) + ';\n', 'utf8');
console.log(`[gen-hot-reference] wrote ${out} (${sections.length} sections, ${body.length} chars)`);
