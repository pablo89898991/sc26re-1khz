/*
 * Pair the controller with a Puck without Steam (report meter, remapper, SC26RE-1kHz Companion).
 *
 * A Puck pairing is one random 8-byte id stored on both sides, the same records Steam writes:
 *   Puck, one of its 4 controller slots (command 0xA2 on report 2):  [proteus_uuid 4][ibex_uuid 4][controller serial 16]
 *   controller, esb/bond (slot 1, A + RB) or esb/bond_2 (slot 2, A + LB): [the same 8 bytes][Puck serial 16]
 * The Puck then beacons the id and the controller connects only to a Puck that knows it. Afterwards
 * the controller restarts into Puck mode (Steam's handoff command, 0x95 with its signature).
 * Protocol as documented by the OpenPuck project (github.com/safijari/openpuck, docs/PROTOCOL.md).
 */
(function () {
  "use strict";
  const VALVE = 0x28de, PAD_USB = 0x1302, PUCK = 0x1304;
  const sleep = ms => new Promise(r => setTimeout(r, ms));
  const hex = b => Array.from(b, x => x.toString(16).padStart(2, "0")).join("");
  const ascii = b => { let s = ""; for (const c of b) { if (!c) break; s += String.fromCharCode(c); } return s; };
  const ser16 = s => { const b = new Uint8Array(16); for (let i = 0; i < Math.min(16, s.length); i++) b[i] = s.charCodeAt(i) & 0x7f; return b; };
  const hasFeature = (d, id) => (d.collections || []).some(c => (c.featureReports || []).some(r => r.reportId === id));
  const ZERO24 = new Uint8Array(24);

  /* one command: [cmd][len][payload] on a 63-byte feature report, the reply read back on the same id */
  async function cmd(d, rid, op, payload, wantReply) {
    if (!d.opened) await d.open();
    const b = new Uint8Array(63);
    b[0] = op; b[1] = payload.length; b.set(payload, 2);
    let lastErr = null;
    for (let attempt = 0; attempt < 4; attempt++) {
      try {
        await d.sendFeatureReport(rid, b);
        if (!wantReply) return null;
        for (let k = 0; k < 12; k++) {
          await sleep(20 + k * 10);
          let r;
          try { r = new Uint8Array((await d.receiveFeatureReport(rid)).buffer); } catch (e) { lastErr = e; continue; }
          const o = r[0] === op ? 0 : (r[1] === op ? 1 : -1);
          if (o >= 0) return r.slice(o + 2, o + 2 + r[o + 1]);
        }
        throw lastErr || new Error("no reply");
      } catch (e) { lastErr = e; await sleep(60 + attempt * 60); }
    }
    throw lastErr || new Error("no reply");
  }
  const pathBytes = p => { const t = new TextEncoder().encode(p); const b = new Uint8Array(t.length + 1); b.set(t); return b; };
  const cat = (...a) => { const n = a.reduce((s, x) => s + x.length, 0); const o = new Uint8Array(n); let i = 0; for (const x of a) { o.set(x, i); i += x.length; } return o; };

  /* the Puck: its slot interfaces answer 0xA3 with a 24-byte record; all share the Puck's serial (0xAE 1) */
  async function findPucks(devs) {
    const pucks = {};
    for (const d of devs.filter(x => x.vendorId === VALVE && x.productId === PUCK && hasFeature(x, 2))) {
      try {
        const rec = await cmd(d, 2, 0xA3, [], true);
        if (rec.length < 24) continue;
        const s = await cmd(d, 2, 0xAE, [1], true);
        const serial = ascii(s.slice(1));
        (pucks[serial] = pucks[serial] || { serial, slots: [] }).slots.push({ dev: d, rec: rec.slice(0, 24) });
      } catch (e) { /* not a slot interface */ }
    }
    return Object.values(pucks);
  }
  async function findPad(devs) {
    for (const d of devs.filter(x => x.vendorId === VALVE && x.productId === PAD_USB && hasFeature(x, 1))) {
      try { const s = await cmd(d, 1, 0xAE, [1], true); return { dev: d, serial: ascii(s.slice(1)) }; } catch (e) { }
    }
    return null;
  }
  async function readSetting(d, path) {
    try { return await cmd(d, 1, 0xED, pathBytes(path), true); } catch (e) { return new Uint8Array(0); }
  }
  async function setSetting(d, path, value) {
    await cmd(d, 1, 0xEE, cat(pathBytes(path), value), false);
    await sleep(60);
    await cmd(d, 1, 0xEF, pathBytes(path), false);
    await sleep(150);
  }

  async function devices(ask) {
    let devs = await navigator.hid.getDevices();
    const need = [];
    if (!devs.some(d => d.productId === PAD_USB)) need.push(PAD_USB);
    if (!devs.some(d => d.productId === PUCK)) need.push(PUCK);
    for (const pid of need) {
      if (!ask) break;
      ask(pid === PAD_USB ? "Pick the controller (connected by cable)…" : "Pick the Steam Controller Puck…");
      try { await navigator.hid.requestDevice({ filters: [{ vendorId: VALVE, productId: pid }] }); } catch (e) { }
      devs = await navigator.hid.getDevices();
    }
    return devs;
  }

  /*
   * ui: { log(text, cls), choose(question, options) -> index or -1 }
   * padSlot: 0 (esb/bond, A + RB) or 1 (esb/bond_2, A + LB)
   */
  async function pair(padSlot, ui) {
    const log = ui.log;
    if (!navigator.hid) throw new Error("this browser has no WebHID (use Chrome or Edge, or SC26RE-1kHz Companion)");
    const devs = await devices(log);
    const pad = await findPad(devs);
    if (!pad) throw new Error("no controller on the cable: connect it with the USB cable (it may be off: then switch it on)");
    if (!pad.serial) throw new Error("the controller did not give its serial number");
    const pucks = await findPucks(devs);
    if (!pucks.length) throw new Error("no Puck found: connect the Puck to this computer (and close Steam)");
    let puck = pucks[0];
    if (pucks.length > 1) {
      const i = await ui.choose("Which Puck?", pucks.map(p => "Puck " + p.serial));
      if (i < 0) throw new Error("cancelled");
      puck = pucks[i];
    }
    log(`Controller ${pad.serial}, Puck ${puck.serial} (${puck.slots.length} controller places).`);

    /* the Puck place: this controller's own (pairing again), else the first free, else ask */
    const serialOf = rec => ascii(rec.slice(8, 24));
    const free = rec => !rec.slice(0, 8).some(x => x);
    let place = puck.slots.findIndex(s => !free(s.rec) && serialOf(s.rec) === pad.serial);
    if (place < 0) place = puck.slots.findIndex(s => free(s.rec));
    if (place < 0) {
      const i = await ui.choose("All 4 places on this Puck are taken. Which pairing should be replaced? That controller will need pairing again.",
        puck.slots.map((s, k) => `Place ${k + 1}: controller ${serialOf(s.rec) || "?"}`));
      if (i < 0) throw new Error("cancelled");
      place = i;
    }

    const ids = crypto.getRandomValues(new Uint8Array(8));
    if (!ids.slice(0, 4).some(x => x)) ids[0] = 1;
    if (!ids.slice(4, 8).some(x => x)) ids[4] = 1;
    const puckRec = cat(ids, ser16(pad.serial));
    const padRec = cat(ids, ser16(puck.serial));
    const paths = ["esb/bond", "esb/bond_2"];

    log(`Writing the pairing to the Puck (place ${place + 1})…`);
    await cmd(puck.slots[place].dev, 2, 0xA2, puckRec, false);
    await sleep(300);
    const back = (await cmd(puck.slots[place].dev, 2, 0xA3, [], true)).slice(0, 24);
    if (hex(back) !== hex(puckRec)) throw new Error("the Puck did not keep the pairing (read back " + hex(back) + ")");

    log(`Writing the pairing to the controller (slot ${padSlot + 1}, ${padSlot ? "A + LB" : "A + RB"})…`);
    await setSetting(pad.dev, paths[padSlot], padRec);
    const got = await readSetting(pad.dev, paths[padSlot]);
    if (hex(got.slice(0, 24)) !== hex(padRec)) {
      await cmd(puck.slots[place].dev, 2, 0xA2, ZERO24, false).catch(() => { });
      throw new Error("the controller did not keep the pairing; the Puck place was cleared again");
    }
    /* the same Puck on the controller's other slot: moved here (like the Bluetooth slots) */
    const other = await readSetting(pad.dev, paths[1 - padSlot]);
    if (other.length >= 24 && ascii(other.slice(8, 24)) === puck.serial) {
      log(`This Puck was also on slot ${2 - padSlot}: removed there.`);
      await cmd(pad.dev, 1, 0xF0, pathBytes(paths[1 - padSlot]), false).catch(() => { });
      await sleep(150);
    }
    await setSetting(pad.dev, "user/wireless_transport", new Uint8Array([padSlot ? 3 : 2]));

    log("Paired. The controller restarts in Puck mode: unplug the cable and it connects to the Puck.", "ok");
    await cmd(pad.dev, 1, 0x95, [0x52, 0xaf, 0x27, 0xa4], false).catch(() => { });
    return { pad: pad.serial, puck: puck.serial, place: place + 1, slot: padSlot + 1 };
  }

  /* the panel: slot choice, button, status; ui.choose as a list of buttons */
  function mount(el) {
    el.innerHTML = `
      <div class="note">Pairs the controller with a Puck <b>without Steam</b>: the controller on the USB cable and the Puck
      connected to this computer. Close Steam and SC26RE-1kHz Companion's other windows first. Afterwards the controller restarts in
      Puck mode; unplug the cable and it connects. Steam sees this pairing as its own.</div>
      <div style="margin:8px 0">Controller slot:
        <label><input type="radio" name="ppSlot" value="0" checked> 1 (switch on with <b>A + RB</b>)</label>
        <label style="margin-left:12px"><input type="radio" name="ppSlot" value="1"> 2 (switch on with <b>A + LB</b>)</label>
      </div>
      <button class="ppGo">Pair with the Puck</button>
      <div class="ppChoose" style="margin-top:8px"></div>
      <pre class="ppLog" style="white-space:pre-wrap;margin-top:8px"></pre>`;
    const logEl = el.querySelector(".ppLog"), chooseEl = el.querySelector(".ppChoose"), go = el.querySelector(".ppGo");
    const ui = {
      log: (t, cls) => { const s = document.createElement("div"); s.textContent = t; if (cls === "ok") s.style.color = "#5c5"; if (cls === "err") s.style.color = "#f66"; logEl.appendChild(s); },
      choose: (q, opts) => new Promise(res => {
        chooseEl.innerHTML = ""; const p = document.createElement("div"); p.textContent = q; chooseEl.appendChild(p);
        opts.forEach((o, i) => { const b = document.createElement("button"); b.textContent = o; b.style.margin = "4px 6px 0 0"; b.onclick = () => { chooseEl.innerHTML = ""; res(i); }; chooseEl.appendChild(b); });
        const c = document.createElement("button"); c.textContent = "Cancel"; c.style.margin = "4px 0 0 0"; c.onclick = () => { chooseEl.innerHTML = ""; res(-1); }; chooseEl.appendChild(c);
      })
    };
    go.onclick = async () => {
      go.disabled = true; logEl.textContent = "";
      const slot = +el.querySelector('input[name="ppSlot"]:checked').value;
      try { await pair(slot, ui); } catch (e) { ui.log("Not paired: " + e.message, "err"); }
      go.disabled = false;
    };
  }

  window.PuckPair = { pair, mount, findPucks, findPad };
})();
