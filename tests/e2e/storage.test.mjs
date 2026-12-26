// S3 API 的細節（分段上傳、aws-chunked、presigned URL、事件通知）與 Images 的像素
import { test, before, after } from 'node:test';
import assert from 'node:assert/strict';
import { createHash, createHmac, randomBytes } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import net from 'node:net';
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { BIN, cli, start, freePort, sleep } from './helpers.mjs';

let rc, dir, port, s3;

before(async () => {
  dir = mkdtempSync(join(tmpdir(), 'lc-s3-'));
  mkdirSync(join(dir, 'src'));
  writeFileSync(join(dir, 'wrangler.jsonc'), JSON.stringify({
    name: 'store', main: 'src/index.js',
    kv_namespaces: [{ binding: 'KV', id: 'box' }],
    r2_buckets: [{ binding: 'BOX', bucket_name: 'box', event_notifications: [{ queue: 'events', prefix: 'n/' }] }],
    queues: { consumers: [{ queue: 'events', max_batch_timeout: 0 }] },
    images: { binding: 'IMAGES' },
  }));
  writeFileSync(join(dir, 'src/index.js'), `export default {
    async fetch(req, env) {
      const u = new URL(req.url);
      if (u.pathname === '/image') {
        const { image, steps, output } = await req.json();
        let t = env.IMAGES.input(Uint8Array.from(atob(image), (c) => c.charCodeAt(0)));
        for (const s of steps) t = s.draw ? t.draw(Uint8Array.from(atob(s.draw), (c) => c.charCodeAt(0)), s.options) : t.transform(s);
        try { return (await t.output(output)).response(); } catch (e) { return new Response(e.message, { status: 400 }); }
      }
      if (u.pathname === '/info') return Response.json(await env.IMAGES.info(req.body));
      if (u.pathname === '/seen') return Response.json((await env.BOX.list({ prefix: 'seen/' })).objects.map((o) => o.key));
      return new Response('ok');
    },
    async queue(batch, env) {
      for (const m of batch.messages) await env.BOX.put('seen/' + m.body.action + '/' + m.body.object.key, 'x');
    },
  };`);
  port = await freePort();
  s3 = await freePort();
  rc = await start({
    args: ['dev', dir, '--port', String(port), '--s3-port', String(s3), '--state', join(dir, '.state')],
    env: { LEECLOUD_S3_ACCESS_KEY_ID: 'id', LEECLOUD_S3_SECRET_ACCESS_KEY: 'secret' },
    ready: `http://127.0.0.1:${port}/`,
  });
});
after(async () => { await rc?.stop(); rmSync(dir, { recursive: true, force: true }); });

const enc = (s) => encodeURIComponent(s).replace(/[!'()*]/g, (c) => `%${c.charCodeAt(0).toString(16).toUpperCase()}`);
const hash = (b) => createHash('sha256').update(b).digest('hex');
const stamp = (t = Date.now()) => new Date(t).toISOString().replace(/[-:]|\.\d{3}/g, '');

function signature(method, path, q, headers, payload, now) {
  const names = Object.keys(headers).sort();
  const canon = [method, path, q, names.map((n) => `${n}:${headers[n]}\n`).join(''), names.join(';'), payload].join('\n');
  const scope = `${now.slice(0, 8)}/auto/s3/aws4_request`;
  let key = createHmac('sha256', 'AWS4secret').update(now.slice(0, 8)).digest();
  for (const p of ['auto', 's3', 'aws4_request']) key = createHmac('sha256', key).update(p).digest();
  return createHmac('sha256', key).update(`AWS4-HMAC-SHA256\n${now}\n${scope}\n${hash(canon)}`).digest('hex');
}

function call(method, path, { query = {}, body, headers = {}, payload = hash(body ?? ''), at } = {}) {
  const now = stamp(at);
  const h = { host: `127.0.0.1:${s3}`, 'x-amz-date': now, 'x-amz-content-sha256': payload, ...headers };
  const q = Object.keys(query).sort().map((k) => `${enc(k)}=${enc(query[k])}`).join('&');
  const p = path.split('/').map(enc).join('/');
  const sig = signature(method, p, q, h, payload, now);
  return fetch(`http://${h.host}${p}${q ? `?${q}` : ''}`, {
    method, body,
    headers: { ...h, authorization: `AWS4-HMAC-SHA256 Credential=id/${now.slice(0, 8)}/auto/s3/aws4_request, SignedHeaders=${Object.keys(h).sort().join(';')}, Signature=${sig}` },
  });
}

function presign(method, path, seconds, at) {
  const now = stamp(at);
  const host = `127.0.0.1:${s3}`;
  const query = { 'X-Amz-Algorithm': 'AWS4-HMAC-SHA256', 'X-Amz-Credential': `id/${now.slice(0, 8)}/auto/s3/aws4_request`, 'X-Amz-Date': now, 'X-Amz-Expires': String(seconds), 'X-Amz-SignedHeaders': 'host' };
  const q = Object.keys(query).sort().map((k) => `${enc(k)}=${enc(query[k])}`).join('&');
  return `http://${host}${path}?${q}&X-Amz-Signature=${signature(method, path, q, { host }, 'UNSIGNED-PAYLOAD', now)}`;
}

test('S3：分段上傳、Range、放棄上傳', async () => {
  const start = await (await call('POST', '/box/big.bin', { query: { uploads: '' }, headers: { 'content-type': 'application/x-big' } })).text();
  const id = /<UploadId>(.+)<\/UploadId>/.exec(start)[1];
  const parts = [randomBytes(5 << 20), randomBytes(1000)];
  const etags = [];
  for (const [i, body] of parts.entries()) {
    const r = await call('PUT', '/box/big.bin', { query: { partNumber: String(i + 1), uploadId: id }, body });
    assert.equal(r.status, 200);
    etags.push(r.headers.get('etag'));
  }
  const xml = `<CompleteMultipartUpload>${etags.map((e, i) => `<Part><PartNumber>${i + 1}</PartNumber><ETag>${e}</ETag></Part>`).join('')}</CompleteMultipartUpload>`;
  const done = await call('POST', '/box/big.bin', { query: { uploadId: id }, body: xml });
  assert.equal(done.status, 200, await done.clone().text());
  const all = Buffer.concat(parts);
  const got = await call('GET', '/box/big.bin');
  assert.equal(got.headers.get('content-type'), 'application/x-big');
  assert.ok(Buffer.from(await got.arrayBuffer()).equals(all));
  const part = await call('GET', '/box/big.bin', { headers: { range: 'bytes=5242870-5242889' } });
  assert.deepEqual([part.status, part.headers.get('content-range')], [206, `bytes 5242870-5242889/${all.length}`]);
  assert.ok(Buffer.from(await part.arrayBuffer()).equals(all.subarray(5242870, 5242890)));
  assert.equal((await call('GET', '/box/big.bin', { headers: { range: `bytes=${all.length}-` } })).status, 416);

  const other = /<UploadId>(.+)<\/UploadId>/.exec(await (await call('POST', '/box/x', { query: { uploads: '' } })).text())[1];
  assert.equal((await call('DELETE', '/box/x', { query: { uploadId: other } })).status, 204);
  const late = await call('PUT', '/box/x', { query: { partNumber: '1', uploadId: other }, body: 'a' });
  assert.equal(late.status, 404);
  assert.match(await late.text(), /<Code>NoSuchUpload<\/Code>/);
});

test('S3：aws-chunked 的內容會拆開，內容不符 SHA-256 會拒絕', async () => {
  const body = `5;chunk-signature=${'0'.repeat(64)}\r\nhello\r\n6;chunk-signature=${'0'.repeat(64)}\r\n world\r\n0;chunk-signature=${'0'.repeat(64)}\r\nx-amz-checksum-crc32:AAAA\r\n\r\n`;
  const r = await call('PUT', '/box/c.txt', { body, payload: 'STREAMING-AWS4-HMAC-SHA256-PAYLOAD', headers: { 'content-encoding': 'aws-chunked,gzip', 'x-amz-decoded-content-length': '11' } });
  assert.equal(r.status, 200, await r.clone().text());
  const h = await call('HEAD', '/box/c.txt');
  assert.deepEqual([h.headers.get('content-length'), h.headers.get('content-encoding')], ['11', 'gzip']);
  const wrong = await call('PUT', '/box/d.txt', { body: 'abc', payload: hash('abd') });
  assert.equal(wrong.status, 400);
  assert.equal((await call('HEAD', '/box/d.txt')).status, 404);
});

test('S3：列表分頁、批次刪除、複製', async () => {
  for (const k of ['l/a', 'l/b&1', 'l/sub/c', 'l/sub/d', 'l/z']) await call('PUT', `/box/${k}`, { body: k, headers: { 'x-amz-meta-k': 'v' } });
  const seen = [];
  let token;
  do {
    const x = await (await call('GET', '/box', { query: { 'list-type': '2', prefix: 'l/', delimiter: '/', 'max-keys': '2', ...(token ? { 'continuation-token': token } : {}) } })).text();
    seen.push(...[...x.matchAll(/<Key>(.*?)<\/Key>|<CommonPrefixes><Prefix>(.*?)<\/Prefix>/g)].map((m) => m[1] ?? m[2]));
    token = /<NextContinuationToken>(.*?)</.exec(x)?.[1];
  } while (token);
  assert.deepEqual(seen.sort(), ['l/a', 'l/b&amp;1', 'l/sub/', 'l/z']);
  const copy = await call('PUT', '/box/l/copy', { headers: { 'x-amz-copy-source': '/box/l/b%261' } });
  assert.equal(copy.status, 200);
  const got = await call('GET', '/box/l/copy');
  assert.deepEqual([await got.text(), got.headers.get('x-amz-meta-k')], ['l/b&1', 'v']);
  const del = await (await call('POST', '/box', { query: { delete: '' }, body: '<Delete><Object><Key>l/a</Key></Object><Object><Key>l/b&amp;1</Key></Object></Delete>' })).text();
  assert.equal(del.match(/<Deleted>/g).length, 2);
  assert.equal((await call('HEAD', '/box/l/b&1')).status, 404);
  assert.match(await (await call('GET', '/')).text(), /<Name>box<\/Name>/);
  assert.equal((await call('GET', '/nobody')).status, 404);
});

test('S3：presigned URL 與過期、時間差太多', async () => {
  assert.equal((await fetch(presign('PUT', '/box/p.txt', 60), { method: 'PUT', body: 'signed' })).status, 200);
  assert.equal(await (await fetch(presign('GET', '/box/p.txt', 60))).text(), 'signed');
  assert.equal((await fetch(presign('GET', '/box/p.txt', 60, Date.now() - 120000))).status, 403);
  assert.equal((await fetch(presign('GET', '/box/other.txt', 60).replace('other', 'p'))).status, 403, '簽章綁定路徑');
  const old = await call('GET', '/box/p.txt', { at: Date.now() - 3600000 });
  assert.match(await old.text(), /RequestTimeTooSkewed/);
});

test('S3 的寫入與刪除會送出 R2 事件通知', async () => {
  await call('PUT', '/box/n/a', { body: '1' });
  await call('PUT', '/box/other', { body: '1' });
  await call('DELETE', '/box/n/a');
  let seen = [];
  for (let i = 0; i < 50 && seen.length < 2; i++) {
    await sleep(100);
    seen = await (await fetch(`http://127.0.0.1:${port}/seen`)).json();
  }
  assert.deepEqual(seen, ['seen/DeleteObject/n/a', 'seen/PutObject/n/a']);
});

test('沒有要的 Expect 內容不會被當成下一個請求', async () => {
  const c = net.connect(s3, '127.0.0.1');
  let out = '';
  c.on('data', (d) => { out += d; });
  c.write(`PUT /box/no HTTP/1.1\r\nhost: 127.0.0.1:${s3}\r\nexpect: 100-continue\r\ncontent-length: 1\r\n\r\n`);
  await new Promise((r) => c.on('close', r));
  assert.match(out, /^HTTP\/1\.1 403/);
  assert.match(out, /connection: close/i);
  assert.doesNotMatch(out, /100 Continue/);
});

// ---------- Images ----------

const b64 = (b) => Buffer.from(b).toString('base64');
async function image(input, steps, output) {
  const r = await fetch(`http://127.0.0.1:${port}/image`, { method: 'POST', body: JSON.stringify({ image: b64(input), steps, output }) });
  const body = Buffer.from(await r.arrayBuffer());
  if (!r.ok) throw new Error(body.toString());
  return body;
}
const info = async (b) => (await fetch(`http://127.0.0.1:${port}/info`, { method: 'POST', body: b })).json();
// 4×2 的 PNG：左半紅、右半藍
const PNG = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAQAAAACCAIAAADwyuo0AAAAE0lEQVR4nGP4z8AARGDiPwMyBwBnsgf5Q2OaZwAAAABJRU5ErkJggg==', 'base64');
const RED = [255, 0, 0, 255];
const BLUE = [0, 0, 255, 255];
const px = (raw, w, x, y) => [...raw.subarray((y * w + x) * 4, (y * w + x) * 4 + 4)];
const rgba = (steps, input = PNG) => image(input, steps, { format: 'rgba' });
const near = (a, b, d) => a.every((v, i) => Math.abs(v - b[i]) <= d);

test('Images：縮放的大小', async () => {
  const big = await image(PNG, [{ width: 400, height: 200, fit: 'squeeze' }], { format: 'image/png' });
  const size = async (t) => { const i = await info(await image(big, [t], { format: 'image/png' })); return [i.width, i.height]; };
  const cases = [
    [{ width: 100 }, [100, 50]], [{ height: 20 }, [40, 20]],
    [{ width: 800, height: 800 }, [400, 200]], [{ width: 800, height: 800, fit: 'contain' }, [800, 400]],
    [{ width: 100, height: 100, fit: 'cover' }, [100, 100]], [{ width: 100, height: 100, fit: 'pad' }, [100, 100]],
    [{ width: 30, height: 70, fit: 'squeeze' }, [30, 70]], [{ width: 300, height: 300, fit: 'crop' }, [300, 200]],
    [{ rotate: 90 }, [200, 400]], [{ rotate: -90, width: 50 }, [50, 100]],
  ];
  for (const [t, want] of cases) assert.deepEqual(await size(t), want, JSON.stringify(t));
});

test('Images：旋轉、翻轉、裁切、疊圖、色調的像素', async () => {
  assert.deepEqual([px(await rgba([]), 4, 0, 0), px(await rgba([]), 4, 3, 1)], [RED, BLUE]);
  const turned = await rgba([{ rotate: 90 }]);
  assert.deepEqual([px(turned, 2, 0, 0), px(turned, 2, 0, 3)], [RED, BLUE], '順時針 90 度：左邊到上面');
  assert.deepEqual(px(await rgba([{ flip: 'h' }]), 4, 0, 0), BLUE);
  assert.deepEqual(px(await rgba([{ width: 2, height: 2, fit: 'cover', gravity: 'left' }]), 2, 1, 1), RED);
  assert.deepEqual(px(await rgba([{ width: 2, height: 2, fit: 'cover', gravity: { x: 1, y: 0 } }]), 2, 0, 0), BLUE);
  const pad = await rgba([{ width: 4, height: 4, fit: 'pad', background: 'rgba(0,255,0,0.5)' }]);
  assert.deepEqual([px(pad, 4, 0, 0), px(pad, 4, 0, 1)], [[0, 255, 0, 128], RED]);
  const dot = await image(PNG, [{ width: 2, height: 2, fit: 'cover', gravity: 'right' }, { width: 1, height: 1, fit: 'squeeze' }], { format: 'image/png' });
  const over = await rgba([{ draw: b64(dot), options: { left: 0, bottom: 0 } }, { draw: b64(dot), options: { top: -1, right: 3 } }]);
  assert.deepEqual([px(over, 4, 0, 1), px(over, 4, 0, 0)], [BLUE, RED], '超出範圍的疊圖不會畫上去');
  assert.deepEqual(px(await rgba([{ draw: b64(dot), options: { left: 0, top: 0, opacity: 0.5 } }]), 4, 0, 0), [128, 0, 128, 255]);
  assert.deepEqual(px(await rgba([{ brightness: 0.5 }]), 4, 0, 0), [128, 0, 0, 255]);
  const blurred = px(await rgba([{ blur: 2 }]), 4, 1, 0);
  assert.ok(blurred[0] < 255 && blurred[2] > 0, String(blurred));
});

test('Images：各種格式寫得出也讀得回來，錯誤有說明', async () => {
  const big = await image(PNG, [{ width: 64, height: 32, fit: 'squeeze' }], { format: 'image/png' });
  const want = await rgba([], big);
  for (const format of ['image/png', 'image/jpeg', 'image/webp', 'image/gif']) {
    const b = await image(big, [], { format, quality: 90 });
    assert.deepEqual(await info(b), { format, fileSize: b.length, width: 64, height: 32 });
    const raw = await rgba([], b);
    for (const [x, y] of [[2, 2], [20, 16], [61, 30]]) assert.ok(near(px(raw, 64, x, y), px(want, 64, x, y), 6), `${format} ${x},${y}：${px(raw, 64, x, y)}`);
  }
  assert.equal((await image(PNG, [], { format: 'rgb' })).length, 24);
  assert.deepEqual(await info(Buffer.from('<svg xmlns="http://www.w3.org/2000/svg"/>')), { format: 'image/svg+xml' });
  const fails = async (input, steps, output, re) => assert.rejects(image(input, steps, output), re);
  await fails(PNG, [{ rotate: 45 }], { format: 'image/png' }, /rotate/);
  await fails(PNG, [{ width: 99999 }], { format: 'image/png' }, /寬高/);
  await fails(PNG, [{ width: 9, height: 9, fit: 'pad', background: 'pink?' }], { format: 'image/png' }, /顏色/);
  await fails(PNG.subarray(0, 60), [], { format: 'image/png' }, /圖片/);
  await fails(Buffer.from('not an image'), [], { format: 'image/png' }, /認不出/);
});

test('kv export / import 保留二進位的值', () => {
  const file = join(dir, 'bin');
  const bytes = randomBytes(300);
  writeFileSync(file, bytes);
  const at = (s) => ['--binding', 'KV', '--state', join(dir, s)];
  cli('kv', 'put', dir, 'k', '--path', file, ...at('kv1'));
  cli('kv', 'export', dir, '--output', join(dir, 'kv.json'), ...at('kv1'));
  cli('kv', 'import', dir, '--file', join(dir, 'kv.json'), ...at('kv2'));
  const got = execFileSync(BIN, ['kv', 'get', dir, 'k', ...at('kv2')]);
  assert.ok(got.equals(bytes));
});
