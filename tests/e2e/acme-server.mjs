// 測試用的 ACME 伺服器（RFC 8555）：檢查簽章、nonce、金鑰授權，真的去做 TLS-ALPN-01 或查 TXT 記錄，用 openssl 發證
import https from 'node:https';
import tls from 'node:tls';
import { createHash, createPublicKey, randomBytes, verify, X509Certificate } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const url64 = (b) => Buffer.from(b).toString('base64url');
const sha = (s) => createHash('sha256').update(s).digest();

/// tlsPort：TLS-ALPN-01 驗證時連的埠（正式的 CA 固定連 443）
export async function acmeServer(tlsPort) {
  const dir = mkdtempSync(join(tmpdir(), 'lc-acme-ca-'));
  const run = (...a) => execFileSync('openssl', a, { cwd: dir, stdio: 'pipe' }).toString();
  const ec = ['-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:prime256v1', '-nodes'];
  run('req', '-x509', ...ec, '-keyout', 'ca.key', '-out', 'ca.pem', '-days', '2', '-subj', '/CN=leecloud test ca');
  run('req', ...ec, '-keyout', 'key.pem', '-out', 'req.csr', '-subj', '/CN=localhost');
  writeFileSync(join(dir, 'ext.cnf'), 'subjectAltName=DNS:localhost,IP:127.0.0.1\n');
  run('x509', '-req', '-in', 'req.csr', '-CA', 'ca.pem', '-CAkey', 'ca.key', '-CAcreateserial', '-out', 'cert.pem', '-days', '2', '-extfile', 'ext.cnf');

  const txt = [];                    // { name, value }
  const seen = { orders: [], accounts: 0, badNonces: 0 };
  const nonces = new Set();
  const accounts = new Map();        // kid → 公鑰與指紋
  const objects = new Map();         // 網址 → 訂單、授權、驗證、憑證
  let next = 1;
  let base;
  const id = (kind) => `${base}/${kind}/${next++}`;
  const problem = (status, type, detail) => Object.assign(new Error(detail), { status, type });

  function check(url, body) {
    const { protected: p, payload, signature } = JSON.parse(body);
    const head = JSON.parse(Buffer.from(p, 'base64url'));
    if (!nonces.delete(head.nonce)) throw problem(400, 'badNonce', 'bad nonce');
    if (head.url !== url || head.alg !== 'ES256') throw problem(400, 'malformed', 'url / alg');
    if (!!head.jwk === !!head.kid) throw problem(400, 'malformed', 'jwk xor kid');
    let who = head.kid && accounts.get(head.kid);
    if (head.kid && !who) throw problem(400, 'accountDoesNotExist', head.kid);
    if (head.jwk) {
      const { crv, kty, x, y } = head.jwk;
      who = { key: createPublicKey({ key: head.jwk, format: 'jwk' }), thumb: url64(sha(JSON.stringify({ crv, kty, x, y }))) };
    }
    if (!verify('sha256', Buffer.from(`${p}.${payload}`), { key: who.key, dsaEncoding: 'ieee-p1363' }, Buffer.from(signature, 'base64url'))) throw problem(403, 'unauthorized', 'signature');
    return { who, jwk: !!head.jwk, payload: payload ? JSON.parse(Buffer.from(payload, 'base64url')) : null };
  }

  // 連到應用的 HTTPS 埠，只提 acme-tls/1，看憑證裡的 acmeIdentifier
  const tlsAlpn = (host, auth) => new Promise((resolve, reject) => {
    const s = tls.connect({ host: '127.0.0.1', port: tlsPort, servername: host, ALPNProtocols: ['acme-tls/1'], rejectUnauthorized: false }, () => {
      const cert = new X509Certificate(s.getPeerCertificate().raw);
      s.destroy();
      const oid = Buffer.from([0x06, 0x08, 0x2b, 6, 1, 5, 5, 7, 1, 31, 0x01, 0x01, 0xff, 0x04, 0x22, 0x04, 0x20]);
      const at = cert.raw.indexOf(oid);
      if (s.alpnProtocol !== 'acme-tls/1') reject(new Error(`ALPN ${s.alpnProtocol}`));
      else if (cert.subjectAltName !== `DNS:${host}`) reject(new Error(`SAN ${cert.subjectAltName}`));
      else if (at < 0 || !cert.raw.subarray(at + oid.length, at + oid.length + 32).equals(sha(auth))) reject(new Error('acmeIdentifier 不對'));
      else resolve();
    });
    s.on('error', reject);
  });

  async function prove(ch) {
    const { authz, order } = ch;
    const name = authz.identifier.value;
    const auth = `${ch.token}.${order.who.thumb}`;
    try {
      if (ch.type === 'tls-alpn-01') await tlsAlpn(name, auth);
      else if (!txt.some((t) => t.name === `_acme-challenge.${name}` && t.value === url64(sha(auth)))) throw new Error(`找不到 TXT _acme-challenge.${name}`);
      authz.status = ch.status = 'valid';
      if (order.authzs.every((a) => a.status === 'valid')) order.status = 'ready';
    } catch (e) {
      ch.error = { type: 'urn:ietf:params:acme:error:unauthorized', detail: e.message };
      authz.status = ch.status = order.status = 'invalid';
    }
  }

  function sign(order, csr) {
    const n = next++;
    writeFileSync(join(dir, `${n}.der`), Buffer.from(csr, 'base64url'));
    const text = run('req', '-inform', 'DER', '-in', `${n}.der`, '-noout', '-text', '-verify');
    const names = [...text.matchAll(/DNS:([^,\s]+)/g)].map((m) => m[1]).sort();
    if (names.join() !== order.identifiers.map((i) => i.value).sort().join()) throw problem(400, 'badCSR', names.join());
    writeFileSync(join(dir, `${n}.cnf`), `subjectAltName=${names.map((x) => `DNS:${x}`).join(',')}\n`);
    run('x509', '-req', '-inform', 'DER', '-in', `${n}.der`, '-CA', 'ca.pem', '-CAkey', 'ca.key', '-CAcreateserial', '-out', `${n}.pem`, '-days', '90', '-extfile', `${n}.cnf`);
    return readFileSync(join(dir, `${n}.pem`), 'utf8');
  }

  const view = {
    order: (o) => ({ status: o.status, identifiers: o.identifiers, authorizations: o.authzs.map((a) => a.url), finalize: `${o.url}/finalize`, ...(o.cert ? { certificate: o.cert } : {}) }),
    authz: (a) => ({ status: a.status, identifier: a.identifier, ...(a.wildcard ? { wildcard: true } : {}), challenges: a.challenges.map(view.challenge) }),
    challenge: (c) => ({ type: c.type, url: c.url, token: c.token, status: c.status, ...(c.error ? { error: c.error } : {}) }),
  };

  function answer(url, body) {
    const { who, jwk, payload } = check(url, body);
    if (url === `${base}/new-account`) {
      if (!jwk || !payload.termsOfServiceAgreed) throw problem(400, 'malformed', 'new-account');
      const kid = id('account');
      accounts.set(kid, who);
      seen.accounts++;
      return { status: 201, location: kid, json: { status: 'valid' } };
    }
    if (jwk) throw problem(400, 'malformed', '要用 kid');
    if (url === `${base}/new-order`) {
      const o = { kind: 'order', url: id('order'), who, status: 'pending', identifiers: payload.identifiers };
      seen.orders.push(payload.identifiers.map((i) => i.value).join());
      o.authzs = payload.identifiers.map((i) => {
        const wildcard = i.value.startsWith('*.');
        const a = { kind: 'authz', url: id('authz'), order: o, status: 'pending', wildcard, identifier: { type: 'dns', value: i.value.replace(/^\*\./, '') } };
        a.challenges = (wildcard ? ['dns-01'] : ['http-01', 'dns-01', 'tls-alpn-01']).map((type) => {
          const c = { kind: 'challenge', url: id('challenge'), type, authz: a, order: o, status: 'pending', token: url64(randomBytes(16)) };
          objects.set(c.url, c);
          return c;
        });
        objects.set(a.url, a);
        return a;
      });
      objects.set(o.url, o);
      return { status: 201, location: o.url, json: view.order(o) };
    }
    const o = objects.get(url.replace(/\/finalize$/, ''));
    if (!o || (o.who ?? o.order.who) !== who) throw problem(404, 'malformed', '沒有這個物件');
    if (url.endsWith('/finalize')) {
      if (o.status !== 'ready') throw problem(403, 'orderNotReady', o.status);
      const pem = sign(o, payload.csr);
      o.status = 'processing';
      setTimeout(() => { o.cert = id('cert'); objects.set(o.cert, { kind: 'cert', who, pem }); o.status = 'valid'; }, 300);
      return { status: 200, location: o.url, json: view.order(o) };
    }
    if (o.kind === 'cert') return { status: 200, text: o.pem };
    if (o.kind === 'challenge' && payload && o.status === 'pending') { o.status = 'processing'; prove(o); }
    return { status: 200, json: view[o.kind](o) };
  }

  const server = https.createServer({ cert: readFileSync(join(dir, 'cert.pem')), key: readFileSync(join(dir, 'key.pem')) }, async (req, res) => {
    let body = '';
    for await (const c of req) body += c;
    const nonce = url64(randomBytes(12));
    nonces.add(nonce);
    // 偶爾給一個已經用過的 nonce：用戶端要會重試
    if (seen.badNonces === 0 && seen.orders.length === 1) { nonces.delete(nonce); seen.badNonces++; }
    const send = (status, type, text, more = {}) => { res.writeHead(status, { 'replay-nonce': nonce, 'cache-control': 'no-store', 'content-type': type, ...more }); res.end(text); };
    const url = base + req.url;
    try {
      if (url === `${base}/dir`) return send(200, 'application/json', JSON.stringify({ newNonce: `${base}/new-nonce`, newAccount: `${base}/new-account`, newOrder: `${base}/new-order` }));
      if (url === `${base}/new-nonce`) return send(200, 'text/plain', '');
      if (req.method !== 'POST' || req.headers['content-type'] !== 'application/jose+json' || !req.headers['user-agent']) throw problem(405, 'malformed', 'method');
      const r = answer(url, body);
      send(r.status, r.text ? 'application/pem-certificate-chain' : 'application/json', r.text ?? JSON.stringify(r.json), r.location ? { location: r.location } : {});
    } catch (e) {
      send(e.status ?? 500, 'application/problem+json', JSON.stringify({ type: `urn:ietf:params:acme:error:${e.type ?? 'serverInternal'}`, detail: e.message }));
    }
  });
  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  base = `https://127.0.0.1:${server.address().port}`;
  return {
    toml: `directory = "${base}/dir"\nca_root = "${join(dir, 'ca.pem')}"\n`,
    root: readFileSync(join(dir, 'ca.pem'), 'utf8'),
    txt, seen,
    stop() { server.closeAllConnections(); server.close(); rmSync(dir, { recursive: true, force: true }); },
  };
}
