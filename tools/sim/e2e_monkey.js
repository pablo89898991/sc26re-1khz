// Remapper monkey test: random clicks, selects, checkboxes and numbers all over the page (all tabs),
// against the virtual controller. No page error may come, and every profile must stay a valid v10
// profile of the right size. Needs a fresh sim_server.py on 8765. Usage: node e2e_monkey.js [seed] [steps]
const { chromium } = require('/opt/npm-tools/node_modules/playwright');
let seed = +(process.argv[2] || 1); const steps = +(process.argv[3] || 1500);
const rnd = () => (seed = (seed * 1103515245 + 12345) >>> 0) / 4294967296, ri = n => Math.floor(rnd() * n);
(async () => {
  const br = await chromium.launch({ executablePath: '/usr/bin/google-chrome', args: ['--no-sandbox'] });
  const pg = await br.newPage({ viewport: { width: 1400, height: 1000 } });
  const errs = []; pg.on('pageerror', e => errs.push(e.message + ' @' + (e.stack || '').split('\n')[1]));
  pg.on('dialog', d => (rnd() < 0.7 ? d.accept() : d.dismiss()).catch(() => {}));
  await pg.addInitScript({ path: __dirname + '/webhid_shim.js' });
  await pg.goto('file://' + __dirname + '/../../web/remap.html');
  await pg.click('#connect');
  await pg.waitForFunction(() => /loaded/.test(document.querySelector('#pstatus').textContent), null, { timeout: 60000 });
  /* never: file pickers, downloads, links away, flashing / factory reset, pairing */
  const SKIP = '#connect,#vimport,#import,#export,#vexport,a[href],#factory,[id*="pair"],[id*="Pair"],#stRun,#cGyFull,#tFull';
  let last = ''; const kinds = {};
  for (let i = 0; i < steps; i++) {
    const act = await pg.evaluate(([r1, r2, r3, SKIP]) => {
      const vis = e => { const s = e.getBoundingClientRect(); return s.width > 0 && s.height > 0 && !e.disabled && !e.closest('[hidden]') && !e.matches(SKIP) && !e.closest(SKIP); };
      const els = [...document.querySelectorAll('button,select,input,.item,[data-s],[data-sub],[data-v],.tab,summary')].filter(vis);
      if (!els.length) return 'none';
      /* half the time inside an open dialog or the editor, so their controls get most of the work */
      const inner = els.filter(x => x.closest('dialog[open],#ed'));
      const pool = inner.length && r3 < 0.6 ? inner : els;
      const e = pool[Math.floor(r1 * pool.length)], id = e.id || e.dataset.s || e.dataset.sub || e.dataset.v || e.className || e.tagName;
      try {
        if (e.tagName === 'SELECT') { const o = e.options; if (!o.length) return 'empty'; e.selectedIndex = Math.floor(r2 * o.length); e.dispatchEvent(new Event('input', { bubbles: true })); e.dispatchEvent(new Event('change', { bubbles: true })); return 'sel ' + id + '=' + e.value; }
        if (e.tagName === 'INPUT') {
          if (e.type === 'checkbox' || e.type === 'radio') { e.click(); return 'chk ' + id; }
          if (e.type === 'file') return 'file';
          const lo = e.min !== '' ? +e.min : -100, hi = e.max !== '' ? +e.max : 1000;
          const v = r3 < 0.1 ? '' : r3 < 0.15 ? String(hi * 3) : String(Math.round((lo + r2 * (hi - lo)) * 100) / 100);
          e.value = v; e.dispatchEvent(new Event('input', { bubbles: true })); e.dispatchEvent(new Event('change', { bubbles: true })); return 'inp ' + id + '=' + v; }
        e.dispatchEvent(new MouseEvent('click', { bubbles: true })); return 'clk ' + id;
      } catch (x) { return 'threw ' + id + ' ' + x.message; }
    }, [rnd(), rnd(), rnd(), SKIP]);
    last = act; kinds[act.split(' ')[0] + ' ' + (act.split(' ')[1] || '').slice(0, 12)] = (kinds[act.split(' ')[0] + ' ' + (act.split(' ')[1] || '').slice(0, 12)] || 0) + 1;
    if (/threw/.test(act)) errs.push(act);
    if (rnd() < 0.05) await pg.waitForTimeout(150); /* let a controller request finish now and then */
    if (errs.length) { console.log('step', i, act); break; }
    if (i % 100 === 99) {
      const ok = await pg.evaluate(() => prof.every(b => b.length === PROF_SIZE && (b[0] === 0 || (b[0] === 0xA7 && b[1] === PROF_VER))));
      if (!ok) { errs.push('a profile is not v10 after step ' + i + ' (' + act + ')'); break; }
    }
  }
  await pg.waitForTimeout(1500);
  /* save every profile and read them back: the controller must keep exactly what the page has */
  if (!errs.length) {
    const rt = await pg.evaluate(async () => { try { await profIdle(); bulk++; for (let k = 0; k < 4; k++) dirtyP.add(k); collect(); for (let k = 0; k < 4; k++) if (!await saveSlot(k)) return 'save ' + (k + 1) + ' differs';
      for (let k = 0; k < 4; k++) { const b = await readProfile(k); for (let i = 0; i < PROF_SIZE; i++) if (i !== 1 && b[i] !== prof[k][i]) return `profile ${k + 1} byte ${i}: controller ${b[i]}, page ${prof[k][i]}`;
        const c = await crvRead(k); if (c && c.some((v, i) => v !== crv[k][i])) return 'curves ' + (k + 1) + ' differ'; const a = await accRead(k); if (a && a.some((v, i) => v !== acc[k][i])) return 'accel ' + (k + 1) + ' differs'; }
      return 'ok'; } catch (e) { return 'threw ' + e.message; } });
    if (rt !== 'ok') errs.push('round trip: ' + rt);
  }
  const views = await pg.evaluate(() => window.__mv || null);
  console.log(errs.length ? 'FAIL ' + errs.slice(0, 5).join(' | ') : `monkey seed ${process.argv[2] || 1}: ${steps} steps, no page errors`);
  if (process.env.KINDS) console.log(Object.keys(kinds).length + ' distinct controls: ' + Object.entries(kinds).sort((a, b) => b[1] - a[1]).slice(0, 40).map(([k, n]) => k + ':' + n).join(', '));
  await br.close(); process.exit(errs.length ? 1 : 0);
})();
