// Remapper page (v51.23): trackpad "Finger haptics" box - shown for every trackpad mode but "to Steam",
// writes v10.pad_move of that pad (3749 left, 3750 right). No controller needed (file://).
const { chromium } = require('/opt/npm-tools/node_modules/playwright');
let bad = 0, total = 0;
const check = (name, ok, info = '') => { total++; if (!ok) bad++; console.log((ok ? 'PASS ' : 'FAIL ') + name + (info ? ' — ' + info : '')); };
(async () => {
  const br = await chromium.launch({ executablePath: '/usr/bin/google-chrome', args: ['--no-sandbox'] });
  const pg = await br.newPage({ viewport: { width: 1300, height: 1000 } });
  const errs = []; pg.on('pageerror', e => errs.push(e.message)); pg.on('dialog', d => d.accept());
  await pg.addInitScript({ path: __dirname + '/webhid_shim.js' });
  await pg.goto('file://' + __dirname + '/../../web/remap.html');
  const r = await pg.evaluate(() => {
    const b = prof[cur], out = {};
    b[0] = b[0] || 0; b[aOffL("rp", 0)] = 3; openSel("rp");
    out.shown = !!$("#pmove"); out.def = $("#pmove") && $("#pmove").value;
    out.dzNoteMouse = /dead zone/.test($("#pmove").parentNode.textContent);
    $("#pmove").value = "1"; $("#pmove").dispatchEvent(new Event("change")); out.off = b[3750]; out.left = b[3749];
    $("#pmove").value = "4"; $("#pmove").dispatchEvent(new Event("change")); out.strong = b[3750];
    openSel("lp"); b[aOffL("lp", 0)] = 6; openSel("lp"); out.dzNoteJoy = /dead zone/.test($("#pmove").parentNode.textContent);
    b[3749] = 3; openSel("lp"); out.three = $("#pmove").value;
    b[aOffL("lp", 0)] = 0; openSel("lp"); out.pass = !!$("#pmove");
    openSel("rp"); out.back = $("#pmove").value;
    b[aOffL("rs", 0)] = 3; openSel("rs"); out.stick = !!$("#pmove");
    return out; });
  check('shown for a trackpad in mouse mode', r.shown);
  check('default = medium (default)', r.def === '0', r.def);
  check('mouse: no dead-zone note', !r.dzNoteMouse);
  check('off written to the right pad only', r.off === 1 && r.left === 0, JSON.stringify(r));
  check('strong written', r.strong === 4);
  check('joystick: dead-zone note', r.dzNoteJoy);
  check('3 (medium) shows as the default', r.three === '0');
  check('not shown in "to Steam"', !r.pass);
  check('reopen shows the stored value', r.back === '4', r.back);
  check('not shown for sticks', !r.stick);
  check('no page errors', !errs.length, errs.join(' | '));
  console.log(`${total} checks, ${bad} failed`);
  await br.close(); process.exit(bad ? 1 : 0);
})();
