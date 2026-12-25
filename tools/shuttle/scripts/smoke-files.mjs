// File tools smoke (docs/MCP.md "Files and downloads"): node scripts/smoke-files.mjs <port> --phase1|--phase2 <user-data-dir>
// Run by scripts/smoke-all.sh on its own fresh profile; phase 2 restarts the same profile.
//   --phase1: capabilities and tools/list; file workspace (put/read/list/delete, 512 KiB chunks, empty, large,
//             Unicode, traversal/absolute/overwrite refusals, 0700/0600 modes, symlink/hard link refusals, links
//             omitted from lists); upload-file via the agent-browser sidecar (jpg, mp4, pdf, zip, empty, large,
//             Unicode, several files, non-multiple input, wrong expectedOrigin, staging copy immutable to workspace
//             edits, staging mode, path scrubbing, docs/escape errors, scoped CDP DOM.setFileInputFiles and drag
//             files outside the staging dir denied); downloads via a local HTTP server (direct URL, duplicate
//             UNIQUIFY name, cookie of the tab's session, PDF, Content-Disposition traversal, <a download>, blob,
//             POST, new tab, concurrent, cancel, server drop, dangerous .sh stays blocked, session close cancels,
//             unknown/other-agent scoping, list-files sees out/, file modes, no download history). Leaves agent
//             "smoke-files" and out/persist.bin for phase 2.
//   --phase2: out/persist.bin survives restart through list-files/read-file (SHA-256); list-downloads is empty
//             (no history restore); unknown downloadId; delete-agent removes the workspace.
import http from 'node:http';
import { createHash } from 'node:crypto';
import { existsSync, linkSync, readFileSync, readdirSync, statSync, symlinkSync, unlinkSync, writeFileSync } from 'node:fs';
import { dirname, join, relative } from 'node:path';
import { args, cdp, check, cleanup, finish, gone, mcp, rpc, skipCheck, sleep } from './lib/smoke.mjs';

const phase = args[0];
const udd = args[1];
if (!['--phase1', '--phase2'].includes(phase) || !udd) {
  console.error('usage: smoke-files.mjs <port> --phase1|--phase2 <user-data-dir>');
  process.exit(2);
}
const AGENT = 'smoke-files';
const OTHER = 'smoke-other';
const profileDir = existsSync(join(udd, 'Default')) ? join(udd, 'Default') : udd;
const filesRoot = join(profileDir, 'shuttle', 'files');
const stagingRoot = join(profileDir, 'shuttle', 'staging');
const workspaceIn = (agent = AGENT) => join(filesRoot, agent, 'in');
const workspaceOut = (agent = AGENT) => join(filesRoot, agent, 'out');

// Raw call: keeps isError results (mcp() throws on them).
const call = async (name, a = {}) => (await rpc('tools/call', { name, arguments: a })).body?.result ?? { isError: true };
const text = (res) => String(res?.content?.find((p) => p.type === 'text')?.text ?? '');
const payload = (res) => res?.structuredContent ?? (() => { try { return JSON.parse(text(res)); } catch { return null; } })();
const errCode = (res) => payload(res)?.error?.code ?? null;
const sha = (buf) => createHash('sha256').update(buf).digest('hex');
// Deterministic pseudo-random bytes: the server and the probe build the same buffer for a label and size,
// so SHA-256 equality is checked in both directions without storing fixtures.
const bufFor = (label, size = 16 * 1024) => {
  const out = Buffer.alloc(size);
  const seed = createHash('sha256').update(String(label)).digest();
  for (let i = 0; i < size; i++) out[i] = seed[i % 32] ^ ((i * 131 + 17) & 0xff);
  return out;
};
const waitUntil = async (fn, timeoutMs = 20000, everyMs = 150) => {
  const end = Date.now() + timeoutMs;
  for (;;) {
    try {
      const value = await fn();
      if (value) return value;
    } catch { /* retry until deadline */ }
    if (Date.now() >= end) return null;
    await sleep(everyMs);
  }
};
const modeOf = (path) => statSync(path).mode & 0o777;
const inside = (root, path) => {
  const rel = relative(root, path);
  return rel !== '' && !rel.startsWith('..') && rel !== '..';
};

const DIRECT_SIZES = {
  'direct.bin': 48 * 1024,
  'persist.bin': 16 * 1024,
  'dup.bin': 8 * 1024,
  'link.bin': 24 * 1024,
  'newtab.bin': 12 * 1024,
  'installer.sh': 8 * 1024,
};
const SLOW_SIZES = {
  'one.bin': 32 * 1024,
  'two.bin': 32 * 1024,
  'cancel.bin': 256 * 1024,
  'close.bin': 256 * 1024,
};
const directBuf = (name) => name === 'installer.sh'
  ? Buffer.concat([Buffer.from('#!/bin/sh\n', 'latin1'), bufFor(name, DIRECT_SIZES[name] - 10)])
  : bufFor(name, DIRECT_SIZES[name]);
const pdfBuf = () => Buffer.concat([Buffer.from('%PDF-1.4\n', 'latin1'), bufFor('report.pdf', 16 * 1024), Buffer.from('\n%%EOF\n', 'latin1')]);
const POST_BUF = () => bufFor('post.bin', 20 * 1024);
const PROTECTED_BUF = () => bufFor('protected.bin', 16 * 1024);
const TRAVERSAL_BUF = () => bufFor('traversal.bin', 4096);
const blobBuf = () => {
  const out = Buffer.alloc(4096);
  for (let i = 0; i < out.length; i++) out[i] = (i * 31 + 7) & 255;
  return out;
};

const fixtureBuffers = {
  'in/photo.jpg': Buffer.concat([Buffer.from([0xff, 0xd8, 0xff, 0xe0]), bufFor('photo.jpg', 24 * 1024), Buffer.from([0xff, 0xd9])]),
  'in/clip.mp4': Buffer.concat([Buffer.from('ftypisom\0\0\0\0', 'latin1'), bufFor('clip.mp4', 20 * 1024)]),
  'in/doc.pdf': Buffer.concat([Buffer.from('%PDF-1.4\n', 'latin1'), bufFor('doc.pdf', 12 * 1024), Buffer.from('\n%%EOF\n', 'latin1')]),
  'in/archive.zip': Buffer.concat([Buffer.from([0x50, 0x4b, 0x03, 0x04]), bufFor('archive.zip', 16 * 1024)]),
  'in/empty.bin': Buffer.alloc(0),
  'in/large.bin': bufFor('large.bin', 1258291),
  'in/Ảnh đồ ăn.jpg': Buffer.concat([Buffer.from([0xff, 0xd8, 0xff, 0xe0]), bufFor('unicode-jpg', 10 * 1024), Buffer.from([0xff, 0xd9])]),
  'in/thư mục/báo cáo.pdf': Buffer.concat([Buffer.from('%PDF-1.4\n', 'latin1'), bufFor('unicode-pdf', 9 * 1024)]),
  'in/stage-immutable.bin': bufFor('stage-immutable', 18 * 1024),
  'in/delete-me.bin': bufFor('delete-me', 2048),
};
const PERSIST_BUF = bufFor('persist.bin', DIRECT_SIZES['persist.bin']);

const putBuffer = async (agent, path, buf, { chunk = 512 * 1024 } = {}) => {
  if (buf.length === 0) return mcp('put-file', { agent, path, data: '', offset: 0, final: true });
  let off = 0;
  let last;
  while (off < buf.length) {
    const part = buf.subarray(off, Math.min(buf.length, off + chunk));
    const isFinal = off + part.length >= buf.length;
    last = await mcp('put-file', { agent, path, data: part.toString('base64'), offset: off, final: isFinal });
    off += part.length;
  }
  return last;
};
const readBuffer = async (agent, path) => {
  const parts = [];
  let off = 0;
  let meta;
  for (;;) {
    const r = await mcp('read-file', { agent, path, offset: off });
    meta = r;
    const piece = Buffer.from(r.data, 'base64');
    if (piece.length !== r.length) throw new Error(`length field mismatch: ${piece.length} != ${r.length}`);
    parts.push(piece);
    off += piece.length;
    if (r.eof) break;
    if (piece.length === 0) throw new Error('empty chunk without eof');
  }
  const buf = Buffer.concat(parts);
  if (buf.length !== meta.size || off !== buf.length) throw new Error(`size mismatch: ${buf.length} != ${meta.size}`);
  return buf;
};

// Local HTTP site: upload page, direct downloads, PDF, cookie-gated, POST, slow streams and an abrupt drop.
const sockets = new Set();
const timers = new Set();
const requests = [];
const record = (req, pathname) => {
  const entry = { method: req.method, path: pathname, cookie: req.headers.cookie ?? '' };
  requests.push(entry);
  return entry;
};
const html = `<!doctype html>
<meta charset="utf-8"><title>files smoke</title>
<input id="single" type="file">
<input id="multi" type="file" multiple>
<a id="dl-link" href="/direct/link.bin" download="link.bin">link download</a>
<a id="dl-newtab" href="/direct/newtab.bin" download="newtab.bin" target="_blank">new tab download</a>
<form id="postform" method="POST" action="/post"><button id="dl-post" type="submit">post download</button></form>
<button id="dl-blob" type="button">blob download</button>
<script>
document.getElementById('dl-blob').addEventListener('click', () => {
  const b = new Uint8Array(4096);
  for (let i = 0; i < b.length; i++) b[i] = (i * 31 + 7) & 255;
  const blob = new Blob([b], { type: 'application/octet-stream' });
  const a = document.createElement('a');
  a.href = URL.createObjectURL(blob);
  a.download = 'blob.bin';
  document.body.appendChild(a);
  a.click();
  setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
});
</script>`;
const site = http.createServer((req, res) => {
  const url = new URL(req.url, 'http://x');
  const pathname = url.pathname;
  record(req, pathname);
  if (req.method === 'GET' && pathname === '/upload') {
    const body = Buffer.from(html, 'utf8');
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Content-Length': body.length });
    res.end(body);
    return;
  }
  if (req.method === 'GET' && pathname === '/setcookie') {
    res.setHeader('Set-Cookie', 'sid=ok; Path=/; Max-Age=3600');
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    res.end('<title>cookie</title><p>ok</p>');
    return;
  }
  if (req.method === 'POST' && pathname === '/post') {
    req.resume();
    req.on('end', () => {
      const buf = POST_BUF();
      res.writeHead(200, {
        'Content-Type': 'application/octet-stream',
        'Content-Length': buf.length,
        'Content-Disposition': 'attachment; filename="post.bin"',
      });
      res.end(buf);
    });
    return;
  }
  if (req.method === 'GET' && pathname.startsWith('/slow/')) {
    const name = pathname.slice('/slow/'.length);
    const size = SLOW_SIZES[name];
    if (!size) {
      res.writeHead(404);
      res.end();
      return;
    }
    const buf = bufFor(name, size);
    const chunk = Math.max(1024, Number(url.searchParams.get('chunk')) || 8192);
    const delay = Math.max(10, Number(url.searchParams.get('ms')) || 100);
    res.writeHead(200, {
      'Content-Type': 'application/octet-stream',
      'Content-Length': buf.length,
      'Content-Disposition': `attachment; filename="${name}"`,
    });
    let off = 0;
    let closed = false;
    res.on('close', () => { closed = true; });
    const pump = () => {
      if (closed) return;
      if (off >= buf.length) {
        res.end();
        return;
      }
      const part = buf.subarray(off, Math.min(buf.length, off + chunk));
      off += part.length;
      res.write(part, () => {
        if (closed) return;
        if (off >= buf.length) {
          res.end();
          return;
        }
        const timer = setTimeout(() => { timers.delete(timer); pump(); }, delay);
        timers.add(timer);
      });
    };
    pump();
    return;
  }
  if (req.method === 'GET' && pathname === '/drop/drop.bin') {
    const buf = bufFor('drop.bin', 200 * 1024);
    res.writeHead(200, {
      'Content-Type': 'application/octet-stream',
      'Content-Length': buf.length,
      'Content-Disposition': 'attachment; filename="drop.bin"',
    });
    res.write(buf.subarray(0, 4096), () => {
      const timer = setTimeout(() => {
        timers.delete(timer);
        res.destroy();
        if (req.socket) req.socket.destroy();
      }, 50);
      timers.add(timer);
    });
    return;
  }
  if (req.method === 'GET' && pathname === '/cookie/protected.bin') {
    if (/(?:^|;\s*)sid=ok(?:;|$)/.test(req.headers.cookie ?? '')) {
      const buf = PROTECTED_BUF();
      res.writeHead(200, {
        'Content-Type': 'application/octet-stream',
        'Content-Length': buf.length,
        'Content-Disposition': 'attachment; filename="protected.bin"',
      });
      res.end(buf);
    } else {
      res.writeHead(403, { 'Content-Type': 'text/plain' });
      res.end('forbidden');
    }
    return;
  }
  if (req.method === 'GET' && pathname === '/pdf/report.pdf') {
    const buf = pdfBuf();
    res.writeHead(200, {
      'Content-Type': 'application/pdf',
      'Content-Length': buf.length,
      'Content-Disposition': 'attachment; filename="report.pdf"',
    });
    res.end(buf);
    return;
  }
  if (req.method === 'GET' && pathname.startsWith('/direct/')) {
    const name = pathname.slice('/direct/'.length);
    if (name === 'traversal') {
      const buf = TRAVERSAL_BUF();
      res.writeHead(200, {
        'Content-Type': 'application/octet-stream',
        'Content-Length': buf.length,
        'Content-Disposition': 'attachment; filename="../../escape.txt"',
      });
      res.end(buf);
      return;
    }
    if (DIRECT_SIZES[name]) {
      const buf = directBuf(name);
      res.writeHead(200, {
        'Content-Type': 'application/octet-stream',
        'Content-Length': buf.length,
        'Content-Disposition': `attachment; filename="${name}"`,
      });
      res.end(buf);
      return;
    }
  }
  res.writeHead(404, { 'Content-Type': 'text/plain' });
  res.end('not found');
});
site.on('connection', (socket) => {
  sockets.add(socket);
  socket.on('close', () => sockets.delete(socket));
});
await new Promise((resolve) => site.listen(0, '127.0.0.1', resolve));
const sitePort = site.address().port;
const siteUrl = (path) => `http://127.0.0.1:${sitePort}${path}`;
const origin = `http://127.0.0.1:${sitePort}`;

const opened = [];
let haveSidecar = false;
// Registered first: cleanup runs LIFO, so the site is torn down after sessions/agents close.
cleanup(() => {
  for (const timer of timers) clearTimeout(timer);
  timers.clear();
  for (const socket of sockets) socket.destroy();
  sockets.clear();
  return new Promise((resolve) => site.close(() => resolve()));
});
cleanup(async () => {
  for (const id of opened) await mcp('close-session', { sessionId: id }).catch(gone);
  if (phase === '--phase1') await mcp('delete-agent', { id: OTHER }).catch(gone);
  else await mcp('delete-agent', { id: AGENT }).catch(gone);
});

if (phase === '--phase2') {
  const caps = await mcp('get-capabilities');
  check('phase2: capabilities still fileTools version 1', caps.capabilitiesVersion === 1 && caps.fileTools?.version === 1, JSON.stringify(caps.fileTools));
  const listed = (await mcp('list-files', { agent: AGENT })).files ?? [];
  const persisted = listed.find((f) => f.path === 'out/persist.bin');
  check('finished download survives restart through list-files', persisted?.size === PERSIST_BUF.length, JSON.stringify(persisted ?? listed.slice(0, 5)));
  const got = await readBuffer(AGENT, 'out/persist.bin').catch((e) => { check('read-file opens the persisted download', false, e.message); return null; });
  if (got) {
    check('read-file SHA-256 after restart matches the source', got.length === PERSIST_BUF.length && sha(got) === sha(PERSIST_BUF), `${got.length} bytes`);
  }
  const downloads = (await mcp('list-downloads', { agent: AGENT })).downloads ?? [];
  check('no download history restored after restart', downloads.length === 0, `${downloads.length} entries`);
  const ghost = await call('get-download', { agent: AGENT, downloadId: '00000000-0000-4000-8000-000000000000' });
  check('unknown downloadId after restart -> unknown_download', errCode(ghost) === 'unknown_download', text(ghost).slice(0, 100));
  const del = await mcp('delete-agent', { id: AGENT });
  check('delete-agent removes the agent', del.deleted === true, JSON.stringify(del).slice(0, 100));
  const removed = await waitUntil(() => !existsSync(join(filesRoot, AGENT)), 10000);
  check('delete-agent removes the file workspace', !!removed && !existsSync(join(filesRoot, AGENT)), join(filesRoot, AGENT));
  finish();
}

// --- Phase 1 -------------------------------------------------------------------------------------------------------
const list = (await mcp('list-agents')).agents ?? [];
for (const id of [AGENT, OTHER]) {
  if (list.some((a) => a.id === id)) await mcp('delete-agent', { id }).catch(gone);
}
await mcp('create-agent', { id: AGENT, name: 'Smoke files' });
await mcp('create-agent', { id: OTHER, name: 'Smoke other' });

const caps = await mcp('get-capabilities');
check('get-capabilities: capabilitiesVersion 1 and fileTools', caps.capabilitiesVersion === 1 &&
  caps.fileTools?.version === 1 && caps.fileTools?.upload === true && caps.fileTools?.download === true &&
  caps.fileTools?.transfer === true, JSON.stringify({ v: caps.capabilitiesVersion, fileTools: caps.fileTools }));

const toolNames = ((await rpc('tools/list')).body?.result?.tools ?? []).map((t) => t.name);
const requiredTools = ['upload-file', 'put-file', 'read-file', 'list-files', 'delete-file', 'download-url',
  'list-downloads', 'get-download', 'cancel-download'];
const missingTools = requiredTools.filter((n) => !toolNames.includes(n));
check('tools/list has the file and download tools', missingTools.length === 0, missingTools.join(',') || `${toolNames.length} tools`);

// Workspace round trip: put chunks (including a multi-chunk large file), read back, list, delete.
const firstChunk = fixtureBuffers['in/large.bin'].subarray(0, 512 * 1024);
const secondChunk = fixtureBuffers['in/large.bin'].subarray(512 * 1024, 1024 * 1024);
const lastChunk = fixtureBuffers['in/large.bin'].subarray(1024 * 1024);
const p1 = await mcp('put-file', { agent: AGENT, path: 'in/large.bin', data: firstChunk.toString('base64'), offset: 0, final: false });
check('put-file first chunk is partial (final false, size 512 KiB)', p1.final === false && p1.size === 512 * 1024, JSON.stringify(p1));
const midList = (await mcp('list-files', { agent: AGENT })).files ?? [];
check('unfinished put-file is not listed', !midList.some((f) => f.path === 'in/large.bin'));
const p2 = await mcp('put-file', { agent: AGENT, path: 'in/large.bin', data: secondChunk.toString('base64'), offset: 512 * 1024, final: false });
check('put-file second chunk continues at offset', p2.final === false && p2.size === 1024 * 1024, JSON.stringify(p2));
const p3 = await mcp('put-file', { agent: AGENT, path: 'in/large.bin', data: lastChunk.toString('base64'), offset: 1024 * 1024, final: true });
check('put-file last chunk publishes final size', p3.final === true && p3.size === fixtureBuffers['in/large.bin'].length, JSON.stringify(p3));
for (const [path, buf] of Object.entries(fixtureBuffers)) {
  if (path === 'in/large.bin') continue;
  const r = await putBuffer(AGENT, path, buf);
  check(`put-file ${path}`, r.final === true && r.size === buf.length && r.path === path, JSON.stringify(r).slice(0, 120));
}

const firstRead = await mcp('read-file', { agent: AGENT, path: 'in/large.bin' });
check('read-file default chunk is 512 KiB with eof false', firstRead.length === 512 * 1024 && firstRead.eof === false &&
  firstRead.size === fixtureBuffers['in/large.bin'].length, JSON.stringify({ length: firstRead.length, size: firstRead.size, eof: firstRead.eof }));
const largeRead = await readBuffer(AGENT, 'in/large.bin');
check('read-file large file SHA-256 round trip', largeRead.length === fixtureBuffers['in/large.bin'].length &&
  sha(largeRead) === sha(fixtureBuffers['in/large.bin']), `${largeRead.length} bytes`);
for (const [path, buf] of Object.entries(fixtureBuffers)) {
  if (path === 'in/large.bin') continue;
  const got = await readBuffer(AGENT, path);
  check(`read-file ${path} SHA-256 round trip`, got.length === buf.length && sha(got) === sha(buf), `${got.length} bytes`);
}

let files = (await mcp('list-files', { agent: AGENT })).files ?? [];
let sizes = Object.fromEntries(files.map((f) => [f.path, f.size]));
check('list-files lists every complete file with size', Object.entries(fixtureBuffers).every(([p, b]) => sizes[p] === b.length),
  files.map((f) => f.path).join(' ').slice(0, 200));
const inOnly = (await mcp('list-files', { agent: AGENT, path: 'in' })).files ?? [];
const outEmpty = (await mcp('list-files', { agent: AGENT, path: 'out' })).files ?? [];
check('list-files path filter (in/ and empty out/)', inOnly.length === files.length && inOnly.every((f) => f.path.startsWith('in/')) &&
  outEmpty.length === 0, `${inOnly.length}/${outEmpty.length}`);
const oneFile = (await mcp('list-files', { agent: AGENT, path: 'in/photo.jpg' })).files ?? [];
check('list-files accepts a single file path', oneFile.length === 1 && oneFile[0].path === 'in/photo.jpg' &&
  oneFile[0].size === fixtureBuffers['in/photo.jpg'].length, JSON.stringify(oneFile));

// Errors: overwrite refusal, bad paths, missing files, chunk limits.
const overwrite = await call('put-file', { agent: AGENT, path: 'in/photo.jpg', data: Buffer.from('x').toString('base64'), offset: 0, final: true });
check('put-file never overwrites an existing file', errCode(overwrite) === 'invalid_path', text(overwrite).slice(0, 120));
const badPutPaths = ['../escape.txt', 'in/../escape.txt', '/etc/passwd', 'in/', 'in\\evil.txt', 'in/bad\u0001name'];
for (const path of badPutPaths) {
  const r = await call('put-file', { agent: AGENT, path, data: Buffer.from('x').toString('base64'), offset: 0, final: true });
  check(`put-file rejects ${JSON.stringify(path)} -> invalid_path`, errCode(r) === 'invalid_path', text(r).slice(0, 100));
}
const badRead = await call('read-file', { agent: AGENT, path: '../../etc/passwd' });
const badDelete = await call('delete-file', { agent: AGENT, path: '../escape.txt' });
const badList = await call('list-files', { agent: AGENT, path: '../' });
check('read-file/delete-file/list-files reject traversal -> invalid_path',
  errCode(badRead) === 'invalid_path' && errCode(badDelete) === 'invalid_path' && errCode(badList) === 'invalid_path',
  [text(badRead), text(badDelete), text(badList)].join(' | ').slice(0, 160));
const missingRead = await call('read-file', { agent: AGENT, path: 'out/missing.bin' });
const missingDelete = await call('delete-file', { agent: AGENT, path: 'in/missing.bin' });
const missingList = await call('list-files', { agent: AGENT, path: 'in/nope' });
check('missing files -> file_not_found', errCode(missingRead) === 'file_not_found' &&
  errCode(missingDelete) === 'file_not_found' && errCode(missingList) === 'file_not_found',
  [text(missingRead), text(missingDelete), text(missingList)].join(' | ').slice(0, 160));
const tooLongRead = await call('read-file', { agent: AGENT, path: 'in/photo.jpg', offset: 0, length: 512 * 1024 + 1 });
const tooBigChunk = await call('put-file', { agent: AGENT, path: 'in/too-big-chunk.bin', data: Buffer.alloc(512 * 1024 + 1).toString('base64'), offset: 0, final: true });
check('read-file length and put-file chunk over 512 KiB -> file_too_large',
  errCode(tooLongRead) === 'file_too_large' && errCode(tooBigChunk) === 'file_too_large',
  [text(tooLongRead), text(tooBigChunk)].join(' | ').slice(0, 140));
const negative = await call('read-file', { agent: AGENT, path: 'in/photo.jpg', offset: -1 });
const negativeLength = await call('read-file', { agent: AGENT, path: 'in/photo.jpg', offset: 0, length: -1 });
check('negative offset/length -> invalid_path', errCode(negative) === 'invalid_path' && errCode(negativeLength) === 'invalid_path');

const deleted = await mcp('delete-file', { agent: AGENT, path: 'in/delete-me.bin' });
check('delete-file removes a regular file', deleted.deleted === true && deleted.path === 'in/delete-me.bin', JSON.stringify(deleted));
const afterDelete = (await mcp('list-files', { agent: AGENT })).files ?? [];
check('deleted file is gone from list-files', !afterDelete.some((f) => f.path === 'in/delete-me.bin'));
const deleteAgain = await call('delete-file', { agent: AGENT, path: 'in/delete-me.bin' });
check('delete-file on a missing file -> file_not_found', errCode(deleteAgain) === 'file_not_found', text(deleteAgain).slice(0, 100));

// Host modes: <profile>/shuttle/files/<agent>/{in,out} 0700, files 0600, nested directories 0700.
const agentDir = join(filesRoot, AGENT);
const nestedDir = join(workspaceIn(), 'thư mục');
const outMode = existsSync(workspaceOut()) ? modeOf(workspaceOut()) : null;
check('workspace directories are 0700', modeOf(agentDir) === 0o700 && modeOf(workspaceIn()) === 0o700 &&
  (outMode === null || outMode === 0o700) && modeOf(nestedDir) === 0o700,
  [modeOf(agentDir), modeOf(workspaceIn()), outMode, modeOf(nestedDir)].map((m) => (m === null ? 'lazy' : m.toString(8))).join(','));
check('workspace files are 0600', modeOf(join(workspaceIn(), 'photo.jpg')) === 0o600 &&
  modeOf(join(nestedDir, 'báo cáo.pdf')) === 0o600 && modeOf(join(workspaceIn(), 'large.bin')) === 0o600,
  [modeOf(join(workspaceIn(), 'photo.jpg')), modeOf(join(nestedDir, 'báo cáo.pdf'))].map((m) => m.toString(8)).join(','));

// Symlink and hard link planted in the workspace: refused by read/delete/upload and omitted from lists.
const outside = join(profileDir, 'shuttle-smoke-outside.txt');
const symlinkPath = join(workspaceIn(), 'symlink.txt');
const hardlinkPath = join(workspaceIn(), 'hardlink.txt');
let linkChecksRun = false;
try {
  writeFileSync(outside, 'outside secret\n');
  symlinkSync(outside, symlinkPath);
  linkSync(outside, hardlinkPath);
  const rdSym = await call('read-file', { agent: AGENT, path: 'in/symlink.txt' });
  const rdHard = await call('read-file', { agent: AGENT, path: 'in/hardlink.txt' });
  check('read-file refuses symlink and hard link -> invalid_path', errCode(rdSym) === 'invalid_path' && errCode(rdHard) === 'invalid_path',
    `${text(rdSym)} | ${text(rdHard)}`.slice(0, 160));
  const delSym = await call('delete-file', { agent: AGENT, path: 'in/symlink.txt' });
  const delHard = await call('delete-file', { agent: AGENT, path: 'in/hardlink.txt' });
  check('delete-file refuses symlink and hard link -> invalid_path', errCode(delSym) === 'invalid_path' && errCode(delHard) === 'invalid_path',
    `${text(delSym)} | ${text(delHard)}`.slice(0, 160));
  const linkList = (await mcp('list-files', { agent: AGENT })).files.map((f) => f.path);
  check('list-files omits symlink and hard link', !linkList.includes('in/symlink.txt') && !linkList.includes('in/hardlink.txt'));
  linkChecksRun = true;
} finally {
  try { unlinkSync(symlinkPath); } catch { /* not created */ }
  try { unlinkSync(hardlinkPath); } catch { /* not created */ }
  try { unlinkSync(outside); } catch { /* not created */ }
}
if (!linkChecksRun) check('symlink/hard link host fixture created', false, 'could not plant links');

// Page tab and sidecar availability.
const session = await mcp('open-session', { agent: AGENT });
const sessionId = session.sessionId;
opened.push(sessionId);
const mainTab = await mcp('allocate-tab', { sessionId });
const mainTargetId = mainTab.targetId;
await mcp('navigate-tab', { targetId: mainTargetId, url: siteUrl('/upload') });
const pageEvalTab = async (tab, expression, userGesture = false) => {
  const c = await cdp(tab.cdpUrl);
  try {
    const r = await c.send('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true, userGesture });
    if (r.error) throw new Error(r.error.message ?? JSON.stringify(r.error));
    return r.result?.result?.value;
  } finally {
    c.close();
  }
};
const pageEval = (expression, userGesture = false) => pageEvalTab(mainTab, expression, userGesture);
const loaded = await waitUntil(async () => (await pageEval('document.readyState === "complete" && !!document.querySelector("#single") && !!document.querySelector("#multi")')) === true, 10000);
check('upload page tab loaded', !!loaded);
const domFiles = (selector) => pageEval(`(() => { const el = document.querySelector(${JSON.stringify(selector)}); return el && el.files ? Array.from(el.files).map((f) => ({ name: f.name, size: f.size })) : null; })()`);

const sidecarProbe = await call('eval', { targetId: mainTargetId, script: '1 + 1' });
const noSidecar = /agent-browser is not installed/.test(text(sidecarProbe));
haveSidecar = !noSidecar;
if (!haveSidecar) {
  skipCheck('upload-file via agent-browser sidecar', 'no agent-browser sidecar');
} else {
  check('agent-browser sidecar answers eval', !sidecarProbe.isError, text(sidecarProbe).slice(0, 120));
}

// Uploads (sidecar): file types, empty, large, Unicode, several files, non-multiple, origin, staging.
if (haveSidecar) {
  // Symlink / hard link paths are refused before staging.
  writeFileSync(outside, 'outside secret\n');
  symlinkSync(outside, symlinkPath);
  linkSync(outside, hardlinkPath);
  const upSym = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/symlink.txt'] });
  const upHard = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/hardlink.txt'] });
  try { unlinkSync(symlinkPath); } catch { /* ignore */ }
  try { unlinkSync(hardlinkPath); } catch { /* ignore */ }
  try { unlinkSync(outside); } catch { /* ignore */ }
  check('upload-file refuses symlink and hard link -> invalid_path',
    errCode(upSym) === 'invalid_path' && errCode(upHard) === 'invalid_path',
    `${text(upSym)} | ${text(upHard)}`.slice(0, 160));

  const up1 = await mcp('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/photo.jpg'], expectedOrigin: origin });
  const dom1 = await domFiles('#single');
  check('upload-file single jpg: attached and visible in DOM', up1.attached === true && up1.files?.length === 1 &&
    up1.files[0].name === 'photo.jpg' && up1.files[0].size === fixtureBuffers['in/photo.jpg'].length &&
    dom1?.length === 1 && dom1[0].name === 'photo.jpg' && dom1[0].size === fixtureBuffers['in/photo.jpg'].length,
    JSON.stringify({ result: up1, dom: dom1 }).slice(0, 240));

  const badOrigin = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/photo.jpg'], expectedOrigin: 'https://example.com' });
  const badOriginUrl = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/photo.jpg'], expectedOrigin: 'not-an-origin' });
  check('upload-file wrong/malformed expectedOrigin -> origin_mismatch',
    errCode(badOrigin) === 'origin_mismatch' && errCode(badOriginUrl) === 'origin_mismatch',
    `${text(badOrigin)} | ${text(badOriginUrl)}`.slice(0, 160));
  const domAfterBadOrigin = await domFiles('#single');
  check('origin_mismatch leaves the input untouched', domAfterBadOrigin?.length === 1 && domAfterBadOrigin[0].name === 'photo.jpg');

  const multiPaths = ['in/clip.mp4', 'in/doc.pdf', 'in/archive.zip', 'in/empty.bin', 'in/Ảnh đồ ăn.jpg', 'in/thư mục/báo cáo.pdf'];
  const multiNames = multiPaths.map((p) => p.split('/').pop());
  const upMulti = await mcp('upload-file', { targetId: mainTargetId, selector: '#multi', files: multiPaths, expectedOrigin: origin });
  const domMulti = await domFiles('#multi');
  const domSorted = [...(domMulti ?? [])].sort((a, b) => a.name.localeCompare(b.name));
  const wantSorted = multiNames.map((name, i) => ({ name, size: fixtureBuffers[multiPaths[i]].length })).sort((a, b) => a.name.localeCompare(b.name));
  check('upload-file multiple: mp4/pdf/zip/empty/Unicode attached', upMulti.attached === true &&
    upMulti.files?.length === multiPaths.length &&
    upMulti.files.every((f, i) => f.name === multiNames[i] && f.size === fixtureBuffers[multiPaths[i]].length) &&
    domSorted.length === wantSorted.length && domSorted.every((f, i) => f.name === wantSorted[i].name && f.size === wantSorted[i].size),
    JSON.stringify({ result: upMulti.files, dom: domMulti }).slice(0, 260));

  const notMultiple = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/photo.jpg', 'in/doc.pdf'] });
  check('upload-file several files to non-multiple input -> not_multiple', errCode(notMultiple) === 'not_multiple', text(notMultiple).slice(0, 120));
  const domSingle = await domFiles('#single');
  check('not_multiple leaves the input untouched', domSingle?.length === 1 && domSingle[0].name === 'photo.jpg', JSON.stringify(domSingle));
  const missingInput = await call('upload-file', { targetId: mainTargetId, selector: '#does-not-exist', files: ['in/photo.jpg', 'in/doc.pdf'] });
  check('upload-file several files to a missing input -> not_multiple', errCode(missingInput) === 'not_multiple', text(missingInput).slice(0, 120));
  const refMulti = await call('upload-file', { targetId: mainTargetId, selector: '@e1', files: ['in/photo.jpg', 'in/doc.pdf'] });
  check('upload-file several files with @ref -> unsupported', errCode(refMulti) === 'unsupported', text(refMulti).slice(0, 120));

  const upLarge = await mcp('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/large.bin'] });
  const domLarge = await domFiles('#single');
  check('upload-file large file (1.2 MiB)', upLarge.files?.[0]?.name === 'large.bin' &&
    upLarge.files[0].size === fixtureBuffers['in/large.bin'].length &&
    domLarge?.[0]?.name === 'large.bin' && domLarge[0].size === fixtureBuffers['in/large.bin'].length,
    JSON.stringify({ result: upLarge.files, dom: domLarge }).slice(0, 180));
  const upUnicode = await mcp('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/thư mục/báo cáo.pdf'] });
  const domUnicode = await domFiles('#single');
  check('upload-file nested Unicode path keeps the basename', upUnicode.files?.[0]?.name === 'báo cáo.pdf' &&
    domUnicode?.[0]?.name === 'báo cáo.pdf' && domUnicode[0].size === fixtureBuffers['in/thư mục/báo cáo.pdf'].length,
    JSON.stringify({ result: upUnicode.files, dom: domUnicode }).slice(0, 180));

  const upMissing = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/missing.bin'] });
  const upOut = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['out/persist.bin'] });
  const upTrav = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/../photo.jpg'] });
  const upAbs = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['/etc/passwd'] });
  check('upload-file missing workspace file -> file_not_found', errCode(upMissing) === 'file_not_found', text(upMissing).slice(0, 120));
  check('upload-file rejects out/, ../ and absolute paths -> invalid_path',
    errCode(upOut) === 'invalid_path' && errCode(upTrav) === 'invalid_path' && errCode(upAbs) === 'invalid_path',
    [text(upOut), text(upTrav), text(upAbs)].join(' | ').slice(0, 160));
  const leaks = [up1, upMulti, upLarge, upUnicode, upMissing, upOut, upTrav, upAbs, badOrigin, notMultiple]
    .filter((r) => JSON.stringify(r).includes(stagingRoot) || JSON.stringify(r).includes(profileDir) || JSON.stringify(r).includes('shuttle/staging'));
  check('upload results and errors never expose staging/profile paths', leaks.length === 0,
    leaks.map((r) => text(r)).join(' | ').slice(0, 200));

  // Staging copy: private 0700/0600, inside the session's staging dir, immutable to later workspace edits.
  const upStage = await mcp('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/stage-immutable.bin'] });
  check('upload-file stage-immutable.bin attached', upStage.attached === true && upStage.files?.[0]?.name === 'stage-immutable.bin');
  const sessionStaging = join(stagingRoot, sessionId);
  const findStaged = (base) => {
    const found = [];
    const walk = (dir, depth) => {
      if (depth > 4 || !existsSync(dir)) return;
      for (const entry of readdirSync(dir, { withFileTypes: true })) {
        const p = join(dir, entry.name);
        if (entry.isDirectory()) walk(p, depth + 1);
        else if (entry.name === base) found.push(p);
      }
    };
    walk(sessionStaging, 0);
    return found.at(-1) ?? null;
  };
  const staged = findStaged('stage-immutable.bin');
  check('staged copy exists inside the session staging directory', !!staged && inside(sessionStaging, staged), staged ?? sessionStaging);
  check('staging directory and staged file modes (0700/0600)', existsSync(sessionStaging) &&
    modeOf(sessionStaging) === 0o700 && !!staged && modeOf(staged) === 0o600 && modeOf(dirname(staged)) === 0o700,
    staged ? `${modeOf(sessionStaging).toString(8)}/${modeOf(staged).toString(8)}` : 'no staged file');
  if (staged) {
    const original = fixtureBuffers['in/stage-immutable.bin'];
    const stagedBefore = sha(readFileSync(staged));
    const wsPath = join(workspaceIn(), 'stage-immutable.bin');
    writeFileSync(wsPath, Buffer.from('tampered after staging'));
    const stagedAfter = sha(readFileSync(staged));
    check('staging copy is immune to later workspace edits', stagedBefore === sha(original) && stagedAfter === sha(original) &&
      sha(readFileSync(wsPath)) !== sha(original), `${stagedBefore.slice(0, 12)} -> ${stagedAfter.slice(0, 12)}`);
    await mcp('delete-file', { agent: AGENT, path: 'in/stage-immutable.bin' });
    check('staging copy survives deleting the workspace source (until session close)', sha(readFileSync(staged)) === sha(original));
  } else {
    check('staging copy is immune to later workspace edits', false, 'staged file not found');
    check('staging copy survives deleting the workspace source (until session close)', false, 'staged file not found');
  }

  // Scoped CDP: only paths inside this session's staging directory are accepted for files.
  const scoped = await cdp(session.cdpEndpoint);
  const attach = await scoped.send('Target.attachToTarget', { targetId: mainTargetId, flatten: true });
  const child = attach.result?.sessionId;
  check('scoped CDP attaches to the session tab', !!child, JSON.stringify(attach).slice(0, 120));
  if (child) {
    const denyPasswd = await scoped.send('DOM.setFileInputFiles', { files: ['/etc/passwd'], nodeId: 1 }, child);
    const denyTraversal = await scoped.send('DOM.setFileInputFiles', { files: [join(sessionStaging, '..', 'escape')], nodeId: 1 }, child);
    const denyDrag = await scoped.send('Input.dispatchDragEvent', { type: 'dragEnter', x: 1, y: 1, data: { items: [], files: ['/etc/passwd'] } }, child);
    const denyDragMalformed = await scoped.send('Input.dispatchDragEvent', { type: 'dragEnter', x: 1, y: 1, data: { files: 'not-a-list' } }, child);
    check('scoped CDP DOM.setFileInputFiles /etc/passwd denied', !!denyPasswd.error &&
      /staging directory/.test(denyPasswd.error.message ?? ''), JSON.stringify(denyPasswd).slice(0, 160));
    check('scoped CDP DOM.setFileInputFiles traversal outside staging denied', !!denyTraversal.error &&
      /staging directory/.test(denyTraversal.error.message ?? ''), JSON.stringify(denyTraversal).slice(0, 160));
    check('scoped CDP drag files outside staging denied', !!denyDrag.error &&
      /staging directory/.test(denyDrag.error.message ?? ''), JSON.stringify(denyDrag).slice(0, 160));
    check('scoped CDP malformed drag files denied', !!denyDragMalformed.error &&
      /malformed drag data|staging directory/.test(denyDragMalformed.error.message ?? ''),
      JSON.stringify(denyDragMalformed).slice(0, 160));
  }
  scoped.close();
} else {
  // Still cover the local-only validation paths of upload-file (no sidecar needed for these errors).
  const upTrav = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/../photo.jpg'] });
  const upAbs = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['/etc/passwd'] });
  const upOut = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['out/persist.bin'] });
  check('upload-file rejects out/, ../ and absolute paths -> invalid_path',
    errCode(upOut) === 'invalid_path' && errCode(upTrav) === 'invalid_path' && errCode(upAbs) === 'invalid_path',
    [text(upOut), text(upTrav), text(upAbs)].join(' | ').slice(0, 160));
  const upMissing = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/missing.bin'] });
  check('upload-file missing workspace file -> file_not_found', errCode(upMissing) === 'file_not_found', text(upMissing).slice(0, 120));
  const upSym = await call('upload-file', { targetId: mainTargetId, selector: '#single', files: ['in/symlink.txt'] });
  check('upload-file symlink path -> invalid_path or file_not_found', ['invalid_path', 'file_not_found'].includes(errCode(upSym)), text(upSym).slice(0, 120));
  skipCheck('upload-file single/multi/large/Unicode/non-multiple/origin/staging', 'no agent-browser sidecar');
  skipCheck('scoped CDP staging path checks', 'no agent-browser sidecar (no staging dir created)');
}

// --- Downloads -----------------------------------------------------------------------------------------------------
const listDownloads = async (agent = AGENT, targetId) => {
  const r = await mcp('list-downloads', targetId ? { agent, targetId } : { agent });
  return r.downloads ?? [];
};
const waitState = async (downloadId, want, timeoutMs = 20000) => {
  let last = null;
  const ok = await waitUntil(async () => {
    const r = await mcp('get-download', { agent: AGENT, downloadId });
    last = r.download;
    return want(last) ? last : null;
  }, timeoutMs);
  return { ok: !!ok, last };
};
const startDirect = async (url, targetId = mainTargetId) => {
  const before = new Set((await listDownloads()).map((d) => d.downloadId));
  const r = await mcp('download-url', { targetId, url });
  const entry = await waitUntil(async () => {
    const all = await listDownloads();
    return all.find((d) => !before.has(d.downloadId) && d.url === r.url) ?? null;
  }, 10000);
  return { r, entry };
};
const newDownloadAfter = async (action, timeoutMs = 15000) => {
  const before = new Set((await listDownloads()).map((d) => d.downloadId));
  const actionResult = await action();
  const entry = await waitUntil(async () => (await listDownloads()).find((d) => !before.has(d.downloadId)) ?? null, timeoutMs);
  return { entry, actionResult };
};

// Capabilities/tools already checked. Invalid schemes are refused before touching DownloadManager.
for (const bad of ['file:///etc/passwd', 'ftp://example.com/a.bin', 'javascript:void(0)']) {
  const r = await call('download-url', { targetId: mainTargetId, url: bad });
  check(`download-url ${bad.split(':')[0]}: -> unsupported`, errCode(r) === 'unsupported', text(r).slice(0, 100));
}
const unknownDl = await call('get-download', { agent: AGENT, downloadId: '00000000-0000-4000-8000-000000000000' });
const unknownCancel = await call('cancel-download', { agent: AGENT, downloadId: '00000000-0000-4000-8000-000000000000' });
check('unknown downloadId -> unknown_download', errCode(unknownDl) === 'unknown_download' && errCode(unknownCancel) === 'unknown_download',
  `${text(unknownDl)} | ${text(unknownCancel)}`.slice(0, 120));

// Direct download: Content-Disposition name, out/ target, SHA-256, mode.
const directUrl = siteUrl('/direct/direct.bin');
const directStart = await startDirect(directUrl);
check('download-url returns started and lists the download', directStart.r.started === true && directStart.r.targetId === mainTargetId &&
  !!directStart.entry && directStart.entry.agent === AGENT, JSON.stringify(directStart.entry ?? directStart.r).slice(0, 180));
const directDone = directStart.entry ? (await waitState(directStart.entry.downloadId, (d) => d.state === 'complete' || d.state === 'interrupted' || d.state === 'blocked')).last : null;
check('direct download completes onto out/direct.bin', directDone?.state === 'complete' && directDone.path === 'out/direct.bin' &&
  directDone.filename === 'direct.bin' && directDone.receivedBytes === DIRECT_SIZES['direct.bin'] &&
  directDone.totalBytes === DIRECT_SIZES['direct.bin'], JSON.stringify(directDone).slice(0, 200));
if (directDone?.state === 'complete') {
  const got = await readBuffer(AGENT, 'out/direct.bin');
  check('direct download SHA-256 matches the source', got.length === DIRECT_SIZES['direct.bin'] && sha(got) === sha(directBuf('direct.bin')), `${got.length} bytes`);
  check('downloaded file mode is 0600', modeOf(join(workspaceOut(), 'direct.bin')) === 0o600, modeOf(join(workspaceOut(), 'direct.bin')).toString(8));
  const listedDirect = (await mcp('list-files', { agent: AGENT })).files.find((f) => f.path === 'out/direct.bin');
  check('list-files sees the downloaded file with its size', listedDirect?.size === DIRECT_SIZES['direct.bin'], JSON.stringify(listedDirect));
} else {
  check('direct download SHA-256 matches the source', false, 'download did not complete');
  check('downloaded file mode is 0600', false, 'download did not complete');
  check('list-files sees the downloaded file with its size', false, 'download did not complete');
}

// Duplicate filename: UNIQUIFY gives a separate path, neither overwritten.
const dupUrl = siteUrl('/direct/dup.bin');
const dupAStart = await startDirect(dupUrl);
const dupADone = dupAStart.entry ? (await waitState(dupAStart.entry.downloadId, (d) => d.state === 'complete')).last : null;
const dupBStart = await startDirect(dupUrl);
const dupBDone = dupBStart.entry ? (await waitState(dupBStart.entry.downloadId, (d) => d.state === 'complete')).last : null;
check('duplicate download gets a UNIQUIFY name under out/', dupADone?.state === 'complete' && dupADone.path === 'out/dup.bin' &&
  dupBDone?.state === 'complete' && dupBDone.path !== dupADone.path && /^out\/[^/]+$/.test(dupBDone.path ?? '') &&
  !(dupBDone.path ?? '').includes('..'), JSON.stringify({ a: dupADone?.path, b: dupBDone?.path }));
if (dupADone?.state === 'complete' && dupBDone?.state === 'complete') {
  const aGot = await readBuffer(AGENT, dupADone.path);
  const bGot = await readBuffer(AGENT, dupBDone.path);
  check('both duplicate downloads match the source SHA-256', sha(aGot) === sha(directBuf('dup.bin')) && sha(bGot) === sha(directBuf('dup.bin')),
    `${sha(aGot).slice(0, 12)} ${sha(bGot).slice(0, 12)}`);
} else {
  check('both duplicate downloads match the source SHA-256', false, 'duplicate download did not complete');
}

// Second tab + cookie of the agent partition; list-downloads targetId filter.
const cookieTab = await mcp('allocate-tab', { sessionId });
await mcp('navigate-tab', { targetId: cookieTab.targetId, url: siteUrl('/setcookie') });
const cookieSet = await waitUntil(async () => String(await pageEvalTab(cookieTab, 'document.cookie')).includes('sid=ok'), 8000);
check('cookie set on the second tab', !!cookieSet, String(await pageEvalTab(cookieTab, 'document.cookie').catch(() => '')));
const ckUrl = siteUrl('/cookie/protected.bin');
const ckStart = await startDirect(ckUrl, cookieTab.targetId);
const ckDone = ckStart.entry ? (await waitState(ckStart.entry.downloadId, (d) => d.state === 'complete' || d.state === 'interrupted')).last : null;
const ckReq = requests.find((r) => r.path === '/cookie/protected.bin');
check('cookie-gated download completes using the session cookie', ckDone?.state === 'complete' &&
  ckDone.path === 'out/protected.bin' && ckDone.targetId === cookieTab.targetId && /(?:^|;\s*)sid=ok(?:;|$)/.test(ckReq?.cookie ?? ''),
  JSON.stringify({ state: ckDone?.state, path: ckDone?.path, targetId: ckDone?.targetId, cookie: ckReq?.cookie }).slice(0, 220));
if (ckDone?.state === 'complete') {
  const got = await readBuffer(AGENT, 'out/protected.bin');
  check('cookie-gated download SHA-256 matches the source', sha(got) === sha(PROTECTED_BUF()), `${got.length} bytes`);
  const filtered = await listDownloads(AGENT, cookieTab.targetId);
  check('list-downloads targetId filter returns only that tab', filtered.length === 1 &&
    filtered[0].downloadId === ckDone.downloadId && filtered[0].targetId === cookieTab.targetId, JSON.stringify(filtered).slice(0, 160));
} else {
  check('cookie-gated download SHA-256 matches the source', false, 'download did not complete');
  check('list-downloads targetId filter returns only that tab', false, 'download did not complete');
}

// PDF by URL (Content-Disposition attachment, never rendered inline).
const pdfUrl = siteUrl('/pdf/report.pdf');
const pdfStart = await startDirect(pdfUrl);
const pdfDone = pdfStart.entry ? (await waitState(pdfStart.entry.downloadId, (d) => d.state === 'complete' || d.state === 'interrupted')).last : null;
check('PDF download completes onto out/report.pdf', pdfDone?.state === 'complete' && pdfDone.path === 'out/report.pdf' &&
  pdfDone.filename === 'report.pdf' && pdfDone.totalBytes === pdfBuf().length, JSON.stringify(pdfDone).slice(0, 200));
if (pdfDone?.state === 'complete') {
  const got = await readBuffer(AGENT, 'out/report.pdf');
  check('PDF download SHA-256 matches the source', sha(got) === sha(pdfBuf()), `${got.length} bytes`);
} else {
  check('PDF download SHA-256 matches the source', false, 'download did not complete');
}

// Content-Disposition traversal is sanitized: always a single file name under out/.
const travUrl = siteUrl('/direct/traversal');
const travStart = await startDirect(travUrl);
const travDone = travStart.entry ? (await waitState(travStart.entry.downloadId, (d) => d.state === 'complete' || d.state === 'interrupted')).last : null;
check('Content-Disposition traversal is sanitized under out/', travDone?.state === 'complete' &&
  /^out\/[^/]+$/.test(travDone.path ?? '') && !(travDone.path ?? '').includes('..') &&
  !(travDone.path ?? '').includes('\\'), JSON.stringify(travDone).slice(0, 200));
if (travDone?.state === 'complete') {
  const got = await readBuffer(AGENT, travDone.path);
  check('sanitized traversal download SHA-256 matches the source', sha(got) === sha(TRAVERSAL_BUF()), `${travDone.path}`);
} else {
  check('sanitized traversal download SHA-256 matches the source', false, 'download did not complete');
}

// Another agent cannot see or cancel agent A's download.
const ownerId = directDone?.downloadId ?? ckDone?.downloadId ?? pdfDone?.downloadId;
const otherList = await listDownloads(OTHER);
const otherGet = ownerId ? await call('get-download', { agent: OTHER, downloadId: ownerId }) : null;
const otherCancel = ownerId ? await call('cancel-download', { agent: OTHER, downloadId: ownerId }) : null;
check('another agent cannot list, get or cancel a download', !!ownerId && otherList.length === 0 &&
  errCode(otherGet) === 'unknown_download' && errCode(otherCancel) === 'unknown_download',
  JSON.stringify({ otherList: otherList.length, get: text(otherGet), cancel: text(otherCancel) }).slice(0, 200));

// Downloads triggered by the page itself (no save dialog): <a download>, blob, POST, target=_blank.
const linkUrl = siteUrl('/direct/link.bin');
const link = await newDownloadAfter(() => pageEval('document.querySelector("#dl-link").click()', true));
const linkDone = link.entry ? (await waitState(link.entry.downloadId, (d) => d.state === 'complete' || d.state === 'interrupted')).last : null;
check('<a download> click download completes onto out/link.bin', linkDone?.state === 'complete' &&
  linkDone.path === 'out/link.bin' && linkDone.url === linkUrl, JSON.stringify(linkDone ?? link.actionResult).slice(0, 200));
if (linkDone?.state === 'complete') {
  const got = await readBuffer(AGENT, 'out/link.bin');
  check('<a download> SHA-256 matches the source', sha(got) === sha(directBuf('link.bin')), `${got.length} bytes`);
} else {
  check('<a download> SHA-256 matches the source', false, 'download did not complete');
}

// Chromium's DownloadRequestLimiter keeps per-tab state (one automatic download, then prompt/deny), and the
// earlier CDP-initiated downloads on mainTab already used it up. Each page-triggered case therefore runs on a
// fresh tab so it tests the routing hook and not the limiter.
const freshPageTab = async () => {
  const tab = await mcp('allocate-tab', { sessionId });
  await mcp('navigate-tab', { targetId: tab.targetId, url: siteUrl('/upload') });
  await waitUntil(async () => (await pageEvalTab(tab, 'document.readyState === "complete" && !!document.querySelector("#dl-blob")')) === true, 10000);
  return tab;
};
const blobTab = await freshPageTab();
const blob = await newDownloadAfter(() => pageEvalTab(blobTab, 'document.querySelector("#dl-blob").click()', true));
const blobDone = blob.entry ? (await waitState(blob.entry.downloadId, (d) => d.state === 'complete' || d.state === 'interrupted')).last : null;
check('blob download completes onto out/blob.bin', blobDone?.state === 'complete' && blobDone.filename === 'blob.bin' &&
  blobDone.path === 'out/blob.bin' && /^blob:/.test(blobDone.url ?? ''), String(JSON.stringify(blobDone ?? blob.actionResult)).slice(0, 220));
if (blobDone?.state === 'complete') {
  const got = await readBuffer(AGENT, 'out/blob.bin');
  check('blob download SHA-256 matches the page bytes', got.length === blobBuf().length && sha(got) === sha(blobBuf()), `${got.length} bytes`);
} else {
  check('blob download SHA-256 matches the page bytes', false, 'download did not complete');
}

const postBefore = requests.filter((r) => r.method === 'POST' && r.path === '/post').length;
const postTab = await freshPageTab();
const post = await newDownloadAfter(() => pageEvalTab(postTab, 'document.querySelector("#dl-post").click()', true));
const postDone = post.entry ? (await waitState(post.entry.downloadId, (d) => d.state === 'complete' || d.state === 'interrupted')).last : null;
const postSaw = requests.filter((r) => r.method === 'POST' && r.path === '/post').length > postBefore;
check('POST form download completes onto out/post.bin', postSaw && postDone?.state === 'complete' &&
  postDone.filename === 'post.bin' && postDone.path === 'out/post.bin', String(JSON.stringify(postDone ?? post.actionResult)).slice(0, 200));
if (postDone?.state === 'complete') {
  const got = await readBuffer(AGENT, 'out/post.bin');
  check('POST download SHA-256 matches the response', sha(got) === sha(POST_BUF()), `${got.length} bytes`);
} else {
  check('POST download SHA-256 matches the response', false, 'download did not complete');
}

const newtabSrc = await freshPageTab();
const newtab = await newDownloadAfter(() => pageEvalTab(newtabSrc, 'document.querySelector("#dl-newtab").click()', true), 20000);
const newtabDone = newtab.entry ? (await waitState(newtab.entry.downloadId, (d) => d.state === 'complete' || d.state === 'interrupted', 20000)).last : null;
check('target=_blank download completes onto out/newtab.bin', newtabDone?.state === 'complete' &&
  newtabDone.path === 'out/newtab.bin' && newtabDone.agent === AGENT, String(JSON.stringify(newtabDone ?? newtab.actionResult)).slice(0, 200));
if (newtabDone?.state === 'complete') {
  const got = await readBuffer(AGENT, 'out/newtab.bin');
  check('new tab download SHA-256 matches the source', sha(got) === sha(directBuf('newtab.bin')), `${got.length} bytes`);
} else {
  check('new tab download SHA-256 matches the source', false, 'download did not complete');
}

// Two slow downloads at the same time.
const oneUrl = siteUrl('/slow/one.bin?ms=250&chunk=8192');
const twoUrl = siteUrl('/slow/two.bin?ms=250&chunk=8192');
const beforeConcurrent = new Set((await listDownloads()).map((d) => d.downloadId));
await mcp('download-url', { targetId: mainTargetId, url: oneUrl });
await mcp('download-url', { targetId: mainTargetId, url: twoUrl });
const concurrent = await waitUntil(async () => {
  const fresh = (await listDownloads()).filter((d) => !beforeConcurrent.has(d.downloadId) &&
    (d.url === oneUrl || d.url === twoUrl));
  return fresh.length === 2 ? fresh : null;
}, 10000);
check('two concurrent downloads are listed together', !!concurrent && concurrent.length === 2,
  (await listDownloads()).filter((d) => d.url.includes('/slow/')).map((d) => `${d.path}:${d.state}`).join(' '));
if (concurrent) {
  const oneDone = (await waitState(concurrent.find((d) => d.url === oneUrl).downloadId, (d) => d.state === 'complete', 20000)).last;
  const twoDone = (await waitState(concurrent.find((d) => d.url === twoUrl).downloadId, (d) => d.state === 'complete', 20000)).last;
  check('both concurrent downloads complete', oneDone?.state === 'complete' && twoDone?.state === 'complete' &&
    oneDone.path === 'out/one.bin' && twoDone.path === 'out/two.bin', JSON.stringify({ one: oneDone?.state, two: twoDone?.state }));
  if (oneDone?.state === 'complete' && twoDone?.state === 'complete') {
    const oneGot = await readBuffer(AGENT, 'out/one.bin');
    const twoGot = await readBuffer(AGENT, 'out/two.bin');
    check('concurrent downloads match their sources', sha(oneGot) === sha(bufFor('one.bin', SLOW_SIZES['one.bin'])) &&
      sha(twoGot) === sha(bufFor('two.bin', SLOW_SIZES['two.bin'])));
  } else {
    check('concurrent downloads match their sources', false, 'not both complete');
  }
} else {
  check('both concurrent downloads complete', false, 'not both listed');
  check('concurrent downloads match their sources', false, 'not both listed');
}

// Cancel mid-flight.
const cancelUrl = siteUrl('/slow/cancel.bin?ms=400&chunk=4096');
const cancelStart = await startDirect(cancelUrl);
const cancelEntry = cancelStart.entry ? (await waitState(cancelStart.entry.downloadId, (d) => d.state === 'in_progress' || d.state === 'pending', 10000)).last : null;
check('slow download reaches in_progress', cancelEntry?.state === 'in_progress' || cancelEntry?.state === 'pending',
  JSON.stringify(cancelEntry).slice(0, 160));
if (cancelStart.entry) {
  const cancelResp = await mcp('cancel-download', { agent: AGENT, downloadId: cancelStart.entry.downloadId });
  check('cancel-download reports cancelled for an in-flight download', cancelResp.cancelled === true, JSON.stringify(cancelResp).slice(0, 180));
  const cancelled = (await waitState(cancelStart.entry.downloadId, (d) => d.state === 'cancelled', 10000)).last;
  const listedCancel = (await mcp('list-files', { agent: AGENT })).files.map((f) => f.path);
  check('cancelled download reaches state cancelled and leaves no final file', cancelled?.state === 'cancelled' &&
    !listedCancel.includes('out/cancel.bin'), JSON.stringify(cancelled).slice(0, 160));
} else {
  check('cancel-download reports cancelled for an in-flight download', false, 'slow download not created');
  check('cancelled download reaches state cancelled and leaves no final file', false, 'slow download not created');
}

// Server drops the connection mid-body: interrupted, never complete.
const dropUrl = siteUrl('/drop/drop.bin');
const dropStart = await startDirect(dropUrl);
const dropDone = dropStart.entry ? (await waitState(dropStart.entry.downloadId, (d) => ['interrupted', 'complete', 'blocked'].includes(d.state), 25000)).last : null;
check('server drop -> interrupted (not complete)', dropDone?.state === 'interrupted', JSON.stringify(dropDone).slice(0, 200));

// Dangerous file type: stays blocked; no tool bypasses the warning.
// A shell script is a dangerous type on Linux (Chromium does not flag .exe/.msi/.bat there, they cannot run).
const exeUrl = siteUrl('/direct/installer.sh');
const exeStart = await startDirect(exeUrl);
const exeSeen = exeStart.entry ? (await waitState(exeStart.entry.downloadId, (d) => ['blocked', 'complete', 'interrupted'].includes(d.state), 25000)).last : null;
check('dangerous executable (.sh) download stays blocked', exeSeen?.state === 'blocked', JSON.stringify(exeSeen).slice(0, 200));
if (exeStart.entry) {
  const cancelBlocked = await mcp('cancel-download', { agent: AGENT, downloadId: exeStart.entry.downloadId });
  await sleep(300);
  const afterBlocked = (await mcp('get-download', { agent: AGENT, downloadId: exeStart.entry.downloadId })).download;
  check('cancel-download cannot bypass a blocked download', afterBlocked?.state === 'blocked',
    JSON.stringify({ cancelled: cancelBlocked.cancelled, state: afterBlocked?.state }).slice(0, 160));
} else {
  check('cancel-download cannot bypass a blocked download', false, 'download not created');
}

// Session close: cancels the session's in-flight download and deletes its staging directory.
const second = await mcp('open-session', { agent: AGENT });
opened.push(second.sessionId);
const secondTab = await mcp('allocate-tab', { sessionId: second.sessionId });
await mcp('navigate-tab', { targetId: secondTab.targetId, url: siteUrl('/upload') });
await waitUntil(async () => (await pageEvalTab(secondTab, 'document.readyState === "complete" && !!document.querySelector("#single")')) === true, 10000);
let secondStaging = false;
if (haveSidecar) {
  await mcp('upload-file', { targetId: secondTab.targetId, selector: '#single', files: ['in/photo.jpg'] });
  secondStaging = existsSync(join(stagingRoot, second.sessionId));
  check('second session upload creates its own staging directory', secondStaging && existsSync(join(stagingRoot, second.sessionId)));
} else {
  skipCheck('second session staging directory', 'no agent-browser sidecar');
}
const closeUrl = siteUrl('/slow/close.bin?ms=400&chunk=4096');
const closeStart = await startDirect(closeUrl, secondTab.targetId);
const closeEntry = closeStart.entry ? (await waitState(closeStart.entry.downloadId, (d) => d.state === 'in_progress' || d.state === 'pending', 10000)).last : null;
check('download in the second session starts', closeEntry?.state === 'in_progress' || closeEntry?.state === 'pending',
  JSON.stringify(closeEntry).slice(0, 160));
await mcp('close-session', { sessionId: second.sessionId });
if (closeStart.entry) {
  const closedDl = (await waitState(closeStart.entry.downloadId, (d) => d.state === 'cancelled', 10000)).last;
  check('closing a session cancels its in-flight downloads', closedDl?.state === 'cancelled', JSON.stringify(closedDl).slice(0, 180));
} else {
  check('closing a session cancels its in-flight downloads', false, 'download not created');
}
if (secondStaging) {
  const stagingGone = await waitUntil(() => !existsSync(join(stagingRoot, second.sessionId)), 10000);
  check('closing a session deletes its staging directory', !!stagingGone, join(stagingRoot, second.sessionId));
} else {
  skipCheck('closing a session deletes its staging directory', 'no staging directory created (no sidecar)');
}

// Persist one finished download for phase 2 (restart), and check session close cleans main staging.
const persistUrl = siteUrl('/direct/persist.bin');
const persistStart = await startDirect(persistUrl);
const persistDone = persistStart.entry ? (await waitState(persistStart.entry.downloadId, (d) => d.state === 'complete', 20000)).last : null;
check('persist.bin download completes onto out/persist.bin', persistDone?.state === 'complete' &&
  persistDone.path === 'out/persist.bin' && persistDone.receivedBytes === PERSIST_BUF.length, JSON.stringify(persistDone).slice(0, 200));
if (persistDone?.state === 'complete') {
  const got = await readBuffer(AGENT, 'out/persist.bin');
  check('persist.bin SHA-256 matches the source', sha(got) === sha(PERSIST_BUF), `${got.length} bytes`);
} else {
  check('persist.bin SHA-256 matches the source', false, 'download did not complete');
}

const mainStagingExisted = existsSync(join(stagingRoot, sessionId));
await mcp('close-session', { sessionId });
if (mainStagingExisted) {
  const goneNow = await waitUntil(() => !existsSync(join(stagingRoot, sessionId)), 10000);
  check('closing the main session deletes its staging directory', !!goneNow, join(stagingRoot, sessionId));
} else {
  skipCheck('closing the main session deletes its staging directory', 'no staging directory created (no sidecar)');
}
const afterClose = (await mcp('list-files', { agent: AGENT })).files ?? [];
check('workspace survives session close (out/persist.bin still listed)', afterClose.some((f) => f.path === 'out/persist.bin' && f.size === PERSIST_BUF.length),
  afterClose.map((f) => f.path).join(' ').slice(0, 200));

if (haveSidecar) {
  // Staging path is never exposed in the final successful upload results.
  const allGood = afterClose;
  check('final workspace listing does not expose staging paths', allGood.every((f) => !f.path.includes('staging') && !f.path.includes('..')),
    allGood.map((f) => f.path).join(' ').slice(0, 160));
}

finish();
