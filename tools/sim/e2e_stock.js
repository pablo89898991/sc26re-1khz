// Remapper page, "Stock settings" tab (v51.25): Stock haptics is stored in the controller, STOCK
// CONTROLLER MODE includes it, and an older firmware without it leaves the mode usable.
const { chromium } = require('/opt/npm-tools/node_modules/playwright');
let bad = 0, total = 0;
const check = (name, ok, info = '') => { total++; if (!ok) bad++; console.log((ok ? 'PASS ' : 'FAIL ') + name + (info ? ' — ' + info : '')); };
(async () => {
  const br = await chromium.launch({ executablePath: '/usr/bin/google-chrome', args: ['--no-sandbox'] });
  const pg = await br.newPage({ viewport: { width: 420, height: 900 } });
  const errs = []; pg.on('pageerror', e => errs.push(e.message)); pg.on('dialog', d => d.accept());
  await pg.addInitScript({ path: __dirname + '/webhid_shim.js' });
  await pg.goto('file://' + __dirname + '/../../web/remap.html');
  await pg.click('#connect');
  await pg.waitForFunction(() => /loaded/.test(document.querySelector('#pstatus').textContent), null, { timeout: 30000 });
  const get = () => pg.evaluate(async () => { const o = {}; for (const n of ['haptic_stock', 'tp_stock', 'trig_stock', 'rate_stock', 'imu_stock']) o[n] = await cfgGet(n); return o; });
  const set = (id, v) => pg.evaluate(async ([id, v]) => { const e = document.getElementById(id); e.checked = v; await e.onchange({ target: e }); }, [id, v]);
  await pg.evaluate(async () => { await stockSwRead(); await imuStockRead(); });
  check('Stock haptics can be used', await pg.evaluate(() => !$('#hapticStock').disabled));
  await set('hapticStock', true); let v = await get();
  check('stored, alone', v.haptic_stock === 1 && v.tp_stock === 0, JSON.stringify(v));
  check('says so', /stock haptics on/.test(await pg.textContent('#hapticStockSt')));
  check('the mode shows "some"', await pg.evaluate(() => $('#stockAll').indeterminate));
  await set('hapticStock', false); v = await get(); check('off again', v.haptic_stock === 0);
  await set('stockAll', true); v = await get();
  check('STOCK CONTROLLER MODE turns it on, not the report rate', v.haptic_stock === 1 && v.trig_stock === 1 && v.imu_stock === 1 && v.rate_stock === 0, JSON.stringify(v));
  await set('stockAll', false); v = await get(); check('and off', v.haptic_stock === 0 && v.trig_stock === 0, JSON.stringify(v));
  await pg.evaluate(async () => { const g = cfgGet; cfgGet = async n => n === 'haptic_stock' ? null : g(n); await stockSwRead(); });
  check('older firmware: says which version has it', /v51\.25\+/.test(await pg.textContent('#hapticStockSt')) && await pg.evaluate(() => $('#hapticStock').disabled && !$('#stockAll').disabled));
  await pg.evaluate(() => { document.querySelectorAll('section').forEach(s => s.hidden = s.id !== 'v_stock'); document.getElementById('hapticStock').closest('.card').scrollIntoView(); });
  await pg.screenshot({ path: '/tmp/stock.png' });
  check('the card fits a phone', await pg.evaluate(() => document.getElementById('hapticStock').closest('.card').getBoundingClientRect().right <= innerWidth));
  check('no page errors', !errs.length, errs.join(' | '));
  console.log(`${total} checks, ${bad} failed`);
  await br.close(); process.exit(bad ? 1 : 0);
})();
