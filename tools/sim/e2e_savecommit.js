// Remapper page: Save stores a value the controller only had applied (not saved), e.g. from an
// earlier connection or another page. Until v51.22 / Companion 1.7.0 Save skipped a value equal to
// what it had read, and the value was gone after the next power-off. Needs a fresh sim_server.py on
// 8765 and the web folder served on 8766 is not needed (file://).
const { chromium } = require('/opt/npm-tools/node_modules/playwright');
const SRV = 'http://127.0.0.1:8765';
const post = (p, b) => fetch(SRV + p, { method: 'POST', body: typeof b === 'string' ? b : JSON.stringify(b) }).then(r => r.json());
let bad = 0, total = 0;
const check = (name, ok, info = '') => { total++; if (!ok) bad++; console.log((ok ? 'PASS ' : 'FAIL ') + name + (info ? ' — ' + info : '')); };
async function feature(op, path, data = []) {
  const p = Buffer.from(path), req = Buffer.alloc(64); req[0] = op; req[1] = p.length + 1 + data.length; p.copy(req, 2); Buffer.from(data).copy(req, 3 + p.length);
  return post('/feature', req.toString('hex'));
}
async function fw(name) { const r = Buffer.from((await feature(0xED, 'sc26re/' + name)).rsp, 'hex'); return r[1] >= 3 ? r.readInt16LE(3) : null; }
const apply = (name, v) => feature(0xEE, 'sc26re/' + name, [v & 255, (v >> 8) & 255]);

(async () => {
  /* applied only: gyro mouse sensitivity (gyro tab) and trigger dead zone (controller tab) */
  await apply('gm_sens', 175); await apply('trig_deadzone', 13);
  check('applied live', (await fw('gm_sens')) === 175 && (await fw('trig_deadzone')) === 13);
  const br = await chromium.launch({ executablePath: '/usr/bin/google-chrome', args: ['--no-sandbox'] });
  const pg = await br.newPage({ viewport: { width: 1300, height: 1000 } });
  const errs = []; pg.on('pageerror', e => errs.push(e.message)); pg.on('dialog', d => d.accept());
  await pg.addInitScript({ path: __dirname + '/webhid_shim.js' });
  await pg.goto('file://' + __dirname + '/../../web/remap.html');
  await pg.click('#connect');
  await pg.waitForFunction(() => /loaded/.test(document.querySelector('#pstatus').textContent), null, { timeout: 60000 });
  await pg.click('[data-v="gyro"]');
  await pg.waitForFunction(() => /read|err/.test(document.querySelector('#gyStatus').textContent), null, { timeout: 60000 }).catch(() => {});
  check('the gyro tab shows the applied value', (await pg.inputValue('#g_gm_sens')) === '1.75', await pg.inputValue('#g_gm_sens'));
  await pg.click('#gySave');
  await pg.waitForFunction(() => /saved|err/.test(document.querySelector('#gyStatus').textContent), null, { timeout: 60000 }).catch(() => {});
  await pg.click('[data-v="ctl"]');
  await pg.click('#lvSave');
  await pg.waitForFunction(() => /saved|err/.test(document.querySelector('#lvStatus').textContent), null, { timeout: 60000 }).catch(() => {});
  await post('/restart', '{}');
  await new Promise(r => setTimeout(r, 300));
  check('gyro Save kept the applied value over a power-off', (await fw('gm_sens')) === 175, String(await fw('gm_sens')));
  check('controller Save kept the applied value over a power-off', (await fw('trig_deadzone')) === 13, String(await fw('trig_deadzone')));
  /* the controller changes a setting by itself after the page read it (a 360° calibration with its
   * buttons): a Save of another box must not put the page's old value back */
  await pg.click('[data-v="gyro"]');
  await feature(0xEE, 'sc26re/gm_cal_lo', [0x40, 0x1f]); await feature(0xEF, 'sc26re/gm_cal_lo'); /* 8000 */
  await pg.fill('#g_gm_sens', '2.5'); await pg.evaluate(() => { document.querySelector('#gyStatus').textContent = ''; }); await pg.click('#gySave');
  await pg.waitForFunction(() => /saved|err/.test(document.querySelector('#gyStatus').textContent), null, { timeout: 60000 }).catch(() => {});
  await post('/restart', '{}'); await new Promise(r => setTimeout(r, 300));
  check('a changed box is saved', (await fw('gm_sens')) === 250, String(await fw('gm_sens')));
  check('an untouched box does not undo the controller\'s own change', (await fw('gm_cal_lo')) === 8000, String(await fw('gm_cal_lo')));
  /* a cleared profile: its stick curves go off too */
  const cleared = await pg.evaluate(() => { crvSetOn(cur, 0, true); prof[cur][256] = 0; profExtrasClear(cur); return crvOn(cur, 0); });
  check('Clear profile switches its custom curves off', cleared === false);
  /* Profile scope: profile 1 has its own gyro mouse speed, profile 2 none; on profile 2 the boxes show the global one */
  const sc = await pg.evaluate(async () => { const dv = new DataView(prof[0].buffer); prof[0][17] |= 2; dv.setInt16(44 + 6 * 2, 300, true); prof[1][17] &= ~2;
    cur = 0; render(); $("#gyScope").value = "p"; gyScopeShow(); const a = $("#g_gm_sens").value;
    cur = 1; render(); gyScopeShow(); const bb = $("#g_gm_sens").value; $("#gyScope").value = "g"; await gyRead(); gyScopeShow(); return [a, bb, $("#g_gm_sens").value]; });
  check('profile scope: own value, then the global one for a profile without its own', +sc[0] === 3 && +sc[1] === +sc[2], JSON.stringify(sc));
  check('no page errors', !errs.length, errs.join(' | '));
  console.log(`${total} checks, ${bad} failed`);
  await br.close(); process.exit(bad ? 1 : 0);
})();
