// Persona consistency smoke test: node scripts/smoke-persona-consistency.mjs <port>
// Cross-checks page, iframe, dedicated worker, shared worker, and service worker
// against the active profile persona and privacy protection settings.
import http from 'node:http';
import { cdp, check, cleanup, finish, rpc, skip } from './lib/smoke.mjs';

let tools;
try {
  tools = (await rpc('tools/list'))?.body?.result?.tools;
} catch (e) {
  await skip(`no browser answering MCP on this port (${e.message}); build and launch the browser first`);
}
if (!tools?.find((t) => t.name === 'set-fingerprint')) {
  await skip('no set-fingerprint tool in this build');
}

async function call(name, a = {}) {
  const { status, body } = await rpc('tools/call', { name, arguments: a });
  if (status !== 200 || !body?.result) {
    throw new Error(`${name}: HTTP ${status} ${JSON.stringify(body?.error ?? body).slice(0, 200)}`);
  }
  if (body.result.isError) return { error: body.result.content?.[0]?.text ?? 'error' };
  return body.result.structuredContent ?? body.result;
}

const headerHits = [];
const server = http.createServer((req, res) => {
  const u = new URL(req.url, 'http://127.0.0.1');
  if (u.pathname === '/ping') {
    headerHits.push({ tag: u.searchParams.get('tag'), headers: { ...req.headers } });
    res.writeHead(200, { 'Content-Type': 'text/plain', 'Cache-Control': 'no-store' });
    return res.end('ok');
  }
  if (u.pathname === '/worker.js') {
    res.writeHead(200, { 'Content-Type': 'application/javascript', 'Cache-Control': 'no-store' });
    return res.end(`
      self.onmessage = async (e) => {
        await fetch('/ping?tag=' + encodeURIComponent(e.data.tag));
        const dtf = Intl.DateTimeFormat().resolvedOptions();
        let canvasHash = null;
        if (typeof OffscreenCanvas !== 'undefined') {
          const c = new OffscreenCanvas(32, 32);
          const ctx = c.getContext('2d');
          ctx.fillStyle = '#336699';
          ctx.fillRect(0, 0, 32, 32);
          const img = ctx.getImageData(0, 0, 32, 32).data;
          canvasHash = Array.from(img.slice(0, 16)).join(',');
        }
        self.postMessage({
          ua: navigator.userAgent,
          platform: navigator.platform,
          hc: navigator.hardwareConcurrency,
          dm: navigator.deviceMemory,
          langs: navigator.languages,
          tz: dtf.timeZone,
          locale: dtf.locale,
          canvasHash,
        });
      };
    `);
  }
  if (u.pathname === '/shared.js') {
    res.writeHead(200, { 'Content-Type': 'application/javascript', 'Cache-Control': 'no-store' });
    return res.end(`
      self.onconnect = (ev) => {
        const port = ev.ports[0];
        port.onmessage = async () => {
          await fetch('/ping?tag=shared');
          const dtf = Intl.DateTimeFormat().resolvedOptions();
          port.postMessage({
            ua: navigator.userAgent,
            platform: navigator.platform,
            hc: navigator.hardwareConcurrency,
            dm: navigator.deviceMemory,
            langs: navigator.languages,
            tz: dtf.timeZone,
            locale: dtf.locale,
          });
        };
      };
    `);
  }
  if (u.pathname === '/sw.js') {
    res.writeHead(200, { 'Content-Type': 'application/javascript', 'Cache-Control': 'no-store' });
    return res.end(`
      self.addEventListener('activate', (e) => e.waitUntil(self.clients.claim()));
      self.addEventListener('message', async (e) => {
        await fetch('/ping?tag=sw');
        const dtf = Intl.DateTimeFormat().resolvedOptions();
        e.source.postMessage({
          ua: navigator.userAgent,
          platform: navigator.platform,
          hc: navigator.hardwareConcurrency,
          dm: navigator.deviceMemory,
          langs: navigator.languages,
          tz: dtf.timeZone,
          locale: dtf.locale,
        });
      });
    `);
  }
  if (u.pathname === '/frame.html') {
    res.writeHead(200, { 'Content-Type': 'text/html', 'Cache-Control': 'no-store' });
    return res.end(`<!doctype html><script>
      window.addEventListener('message', (e) => {
        const dtf = Intl.DateTimeFormat().resolvedOptions();
        e.source.postMessage({
          ua: navigator.userAgent,
          platform: navigator.platform,
          tz: dtf.timeZone,
          locale: dtf.locale,
        }, '*');
      });
    </script>`);
  }
  res.writeHead(200, { 'Content-Type': 'text/html', 'Cache-Control': 'no-store' });
  res.end('<!doctype html><iframe id="f" src="/frame.html"></iframe><div id="box" style="width:123.5px;height:45.25px;">hello</div>');
});

await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
const baseUrl = `http://127.0.0.1:${server.address().port}`;

try {
  const caps = await call('get-capabilities');
  check('capabilitiesVersion === 1', caps.capabilitiesVersion === 1);
  check('hostOs present', ['windows', 'macos', 'linux'].includes(caps.hostOs));
  check('personaFeatures.protection includes standard', caps.personaFeatures?.protection?.includes('standard'));

  const setRes = await call('set-fingerprint', {
    fingerprint: {
      preset: 'linux-chrome',
      locale: 'fr-FR',
      languages: ['fr-FR', 'fr'],
      timezone: 'Europe/Paris',
      screen: { width: 1280, height: 720, devicePixelRatio: 1, colorDepth: 24 },
      protection: {
        level: 'standard',
        fonts: { mode: 'allowlist', families: ['Arial', 'Liberation Sans'] },
        webrtc: 'disable_non_proxied_udp',
      },
    },
  });
  check('set-fingerprint succeeded', !setRes.error);
  const fpText = JSON.stringify(await call('get-fingerprint'));
  check('no seed in get-fingerprint', !fpText.includes('"seed"'));

  const agentId = `persona-${Date.now().toString(36)}`;
  const agent = await call('create-agent', { id: agentId, name: 'persona-consistency' });
  if (agent.error) throw new Error(`create-agent: ${agent.error}`);
  cleanup(async () => {
    try { await call('delete-agent', { agent: agent.id }); } catch {}
  });
  const session = await call('open-session', { agent: agent.id });
  if (session.error) throw new Error(`open-session: ${session.error}`);
  cleanup(async () => {
    try { await call('close-session', { sessionId: session.sessionId }); } catch {}
  });
  const tab = await call('allocate-tab', { sessionId: session.sessionId });
  if (tab.error) throw new Error(`allocate-tab: ${tab.error}`);
  await call('navigate-tab', { sessionId: session.sessionId, targetId: tab.targetId, url: baseUrl });

  const client = await cdp(tab.cdpUrl);
  const report = (await client.send('Runtime.evaluate', {
    awaitPromise: true,
    returnByValue: true,
    expression: `(async () => {
      if (document.readyState !== 'complete') {
        await new Promise((r) => window.addEventListener('load', r, { once: true }));
      }
      const dtf = Intl.DateTimeFormat().resolvedOptions();
      const mq = (q) => window.matchMedia(q).matches;
      const box = document.getElementById('box');
      const rect = box.getBoundingClientRect();
      const canvas = document.createElement('canvas');
      canvas.width = 32; canvas.height = 32;
      const ctx = canvas.getContext('2d');
      ctx.fillStyle = '#336699';
      ctx.fillRect(0, 0, 32, 32);
      const fullImg = ctx.getImageData(0, 0, 32, 32).data;
      const subImg = ctx.getImageData(4, 4, 8, 8).data;
      const dw = await new Promise((res) => {
        const w = new Worker('/worker.js');
        w.onmessage = (e) => res(e.data);
        w.postMessage({ tag: 'dedicated' });
      });
      const sw = await new Promise((res) => {
        const s = new SharedWorker('/shared.js');
        s.port.onmessage = (e) => res(e.data);
        s.port.start();
        s.port.postMessage({});
      });
      let regSw = null;
      if (navigator.serviceWorker) {
        const reg = await navigator.serviceWorker.register('/sw.js');
        await navigator.serviceWorker.ready;
        regSw = await new Promise((res) => {
          navigator.serviceWorker.addEventListener('message', (e) => res(e.data), { once: true });
          (reg.active || navigator.serviceWorker.controller).postMessage({});
        });
      }
      const frame = await new Promise((res) => {
        window.addEventListener('message', (e) => res(e.data), { once: true });
        document.getElementById('f').contentWindow.postMessage({}, '*');
      });
      const bat = navigator.getBattery ? await navigator.getBattery() : null;
      const voices = window.speechSynthesis ? speechSynthesis.getVoices().length : -1;
      return {
        page: {
          ua: navigator.userAgent,
          platform: navigator.platform,
          tz: dtf.timeZone,
          locale: dtf.locale,
          screenW: screen.width,
          screenH: screen.height,
          outerW: window.outerWidth,
          outerH: window.outerHeight,
          mqWidth: mq('(device-width: 1280px)'),
          mqHeight: mq('(device-height: 720px)'),
          rectConsistent: Math.abs((rect.x + rect.width) - rect.right) < 1e-4 && Math.abs((rect.y + rect.height) - rect.bottom) < 1e-4,
          fullSlice: Array.from(fullImg.slice(0, 16)).join(','),
          subMatch: fullImg[(4 * 32 + 4) * 4] === subImg[0],
          voices,
          battery: bat ? { charging: bat.charging, level: bat.level, chargingTime: bat.chargingTime, dischargingTime: bat.dischargingTime } : null,
        },
        frame, dw, sw, regSw,
      };
    })()`,
  }))?.result;

  const v = report?.result?.value;
  check('page report collected', !!v?.page, !v?.page ? JSON.stringify(report).slice(0, 400) : '');
  if (v?.page) {
    check('CSS media query matches persona width', v.page.mqWidth === true);
    check('CSS media query matches persona height', v.page.mqHeight === true);
    check('outerWidth <= screen.width', v.page.outerW <= v.page.screenW);
    check('outerHeight <= screen.height', v.page.outerH <= v.page.screenH);
    check('ClientRects x + width == right', v.page.rectConsistent === true);
    check('getImageData sub-rect matches full snapshot', v.page.subMatch === true);
    check('speechSynthesis voices hidden', v.page.voices === 0);
    if (v.page.battery) {
      check('battery fixed charging/100%', v.page.battery.charging === true && v.page.battery.level === 1 && v.page.battery.chargingTime === 0 && v.page.battery.dischargingTime === null);
    }
    check('iframe matches page', v.frame.ua === v.page.ua && v.frame.tz === v.page.tz && v.frame.locale === v.page.locale);
    check('dedicated worker matches page', v.dw.ua === v.page.ua && v.dw.tz === v.page.tz && v.dw.canvasHash === v.page.fullSlice, JSON.stringify({ dw: v.dw, page: { ua: v.page.ua, tz: v.page.tz, fullSlice: v.page.fullSlice } }));
    check('shared worker matches page', v.sw.ua === v.page.ua && v.sw.tz === v.page.tz && v.sw.locale === v.page.locale);
    if (v.regSw) {
      check('service worker matches page', v.regSw.ua === v.page.ua && v.regSw.tz === v.page.tz && v.regSw.locale === v.page.locale);
    }
  }
} finally {
  server.close();
}

finish();
