// SPDX-License-Identifier: AGPL-3.0-only
// "Simulate a day" at the Corner Pharmacy: comic customers arrive from
// 08:00 to 20:00 on a simulated clock. The pharmacy keeps its data in one
// SQLite file: plain tables for stock and sales, immu-sqlite for
// prescriptions and dispenses. It has two counters, and each counter is its
// own writer on the server (its own SQLite connection). Counter 1 is always
// open; counter 2 opens when OPEN_AT customers are waiting and closes when
// nobody is waiting. The server plans each visit (POST /api/visit); when a
// counter takes the customer, it serves the visit on that counter
// (POST /api/serve) and the server reports the database time it took. The
// customer stands at the counter for that time x SCALE, so the database
// time is visible; talking and walking take fixed times.
// At 12:30 a lunch rush arrives: n customers at once, served by the two
// counters in real time (POST /api/rush), not scaled.
(() => {
  const scene = document.getElementById("scene");
  const btn = document.getElementById("dayBtn");
  const esc = (s) => String(s ?? "").replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
  const rnd = (a, b) => a + Math.floor(Math.random() * (b - a + 1));
  const pick = (a) => a[Math.floor(Math.random() * a.length)];
  const money = (c) => "€" + (c / 100).toFixed(2);
  const fmtMs = (ms) => (ms >= 1000 ? (ms / 1000).toFixed(2) + " s" : ms >= 1 ? ms.toFixed(1) + " ms" : Math.round(ms * 1000) + " µs");
  const SCALE = 60;            // 1 ms of database time = 60 ms at the counter (at 1x)
  const RUSH = 200;            // customers in the lunch rush
  const RUSH_BATCH = 10;       // customers per transaction in the rush (group commit)
  const MIN_PER_S = 6;         // simulated minutes per real second (at 1x): 12 h in 2 min

  // ---- sim clock: advances only while running and not paused ----
  let simT = 0, speed = 1, state = "idle"; // idle | running | paused | closed
  const waits = new Set(), tweens = new Set();
  let last = 0;
  function frame(ts) {
    const dt = last ? Math.min(100, ts - last) : 0;
    last = ts;
    if (state === "running" && !rushOn) {
      simT += dt * speed;
      for (const w of waits) if (simT >= w.at) { waits.delete(w); w.res(); }
      for (const tw of tweens) tw.step();
      if (dayOpen) clock(minute());
    }
    if (state !== "idle") requestAnimationFrame(frame);
  }
  const simWait = (ms) => new Promise((res) => waits.add({ at: simT + ms, res }));
  const minute = () => 480 + Math.floor((simT / 1000) * MIN_PER_S);
  const hhmm = (m) => `${String(Math.floor(m / 60) % 24).padStart(2, "0")}:${String(m % 60).padStart(2, "0")}`;
  // Move a person to x% over ms of sim time; a new move replaces (and settles) the old one.
  function tween(c, to, ms) {
    if (c.tw) { tweens.delete(c.tw); c.tw.res(); }
    const from = c.x, t0 = simT;
    c.el.classList.add("walking");
    c.el.classList.toggle("leaving", to < from);
    return new Promise((res) => {
      const tw = { res, step() {
        const p = Math.min(1, (simT - t0) / ms);
        c.x = from + (to - from) * p;
        c.el.style.left = c.x + "%";
        if (p >= 1) { tweens.delete(tw); c.tw = null; c.el.classList.remove("walking"); res(); }
      } };
      c.tw = tw;
      tweens.add(tw);
    });
  }

  // ---- comic people (SVG) ----
  const SKIN = ["#f6d3b3", "#eab38f", "#c98e64", "#9b6644", "#6e4630", "#f1c7a0"];
  const HAIR = ["#2b1d14", "#5a3a22", "#b8860b", "#d9c27a", "#8f2f1c", "#cfcfcf", "#1c1c1c", "#6b4e9b"];
  const SHIRT = ["#e85d75", "#4c9dff", "#3ddc97", "#f2b632", "#9b6bdf", "#ff7a45", "#2bb3c0", "#7a8b99", "#c94f9c"];
  const PANTS = ["#2f3b52", "#3d3d3d", "#5b4636", "#24445c", "#4a5a3a"];
  function hair(kind, c) {
    switch (kind) {
      case 0: return `<path d="M13 30 Q14 10 30 10 Q46 10 47 30 Q42 18 30 19 Q18 18 13 30Z" fill="${c}"/>`;
      case 1: return `<path d="M12 46 Q8 12 30 10 Q52 12 48 46 L44 46 Q46 22 30 20 Q14 22 16 46Z" fill="${c}"/>`;
      case 2: return `<circle cx="30" cy="8" r="7" fill="${c}"/><path d="M13 30 Q14 12 30 12 Q46 12 47 30 Q40 20 30 20 Q20 20 13 30Z" fill="${c}"/>`;
      case 3: return [14, 21, 30, 39, 46, 18, 42].map((x, i) => `<circle cx="${x}" cy="${i < 5 ? 17 + Math.abs(30 - x) / 3 : 25}" r="7" fill="${c}"/>`).join("");
      case 4: return `<path d="M13 24 Q14 10 30 10 Q46 10 47 24Z" fill="${c}"/><rect x="28" y="20" width="24" height="4" rx="2" fill="${c}"/>`;
      default: return `<path d="M13 28 L16 12 L21 20 L25 9 L30 18 L35 8 L39 19 L44 11 L47 28 Q30 18 13 28Z" fill="${c}"/>`;
    }
  }
  function personSvg({ skin, hairKind, hairC, shirt, pants, glasses, extra, coat }) {
    return `<svg viewBox="0 0 60 124" aria-hidden="true">
      <g class="legs"><rect class="leg l" x="19" y="86" width="9" height="30" rx="4" fill="${pants}"/><rect class="leg r" x="32" y="86" width="9" height="30" rx="4" fill="${pants}"/>
        <ellipse cx="23" cy="117" rx="7" ry="4" fill="#222"/><ellipse cx="37" cy="117" rx="7" ry="4" fill="#222"/></g>
      <g class="torso">
        <rect x="7" y="52" width="9" height="30" rx="4.5" fill="${coat || shirt}"/><rect x="44" y="52" width="9" height="30" rx="4.5" fill="${coat || shirt}"/>
        <rect x="13" y="47" width="34" height="44" rx="13" fill="${coat || shirt}"/>
        ${coat ? `<rect x="27" y="50" width="6" height="40" fill="${shirt}"/><rect x="34" y="58" width="9" height="9" rx="1.5" fill="#fff" stroke="#ccc"/><path d="M38.5 59.5v6M35.5 62.5h6" stroke="#138a4b" stroke-width="2"/>` : ""}
        <circle cx="11.5" cy="83" r="4.5" fill="${skin}"/><circle cx="48.5" cy="83" r="4.5" fill="${skin}"/>
        ${extra || ""}
        <rect x="26" y="40" width="8" height="9" fill="${skin}"/>
        <circle cx="30" cy="30" r="16" fill="${skin}"/>
        ${hair(hairKind, hairC)}
        <circle cx="24" cy="31" r="2" fill="#1a1a1a"/><circle cx="36" cy="31" r="2" fill="#1a1a1a"/>
        <circle cx="20" cy="37" r="2.6" fill="#ff8a8a" opacity=".45"/><circle cx="40" cy="37" r="2.6" fill="#ff8a8a" opacity=".45"/>
        ${glasses ? `<circle cx="24" cy="31" r="5" fill="none" stroke="#222" stroke-width="1.5"/><circle cx="36" cy="31" r="5" fill="none" stroke="#222" stroke-width="1.5"/><path d="M29 31h2" stroke="#222" stroke-width="1.5"/>` : ""}
        <path d="M25 38 Q30 42 35 38" stroke="#5a2a1a" stroke-width="1.8" fill="none" stroke-linecap="round"/>
      </g></svg>`;
  }
  const look = (o = {}) => ({ skin: pick(SKIN), hairKind: rnd(0, 5), hairC: pick(HAIR), shirt: pick(SHIRT), pants: pick(PANTS), glasses: Math.random() < 0.3, ...o });
  const EXTRA = {
    inspector: `<rect x="40" y="62" width="16" height="20" rx="2" fill="#d8c08a" stroke="#8a7140"/><rect x="43" y="66" width="10" height="2" fill="#8a7140"/><rect x="43" y="71" width="10" height="2" fill="#8a7140"/><circle cx="22" cy="58" r="3.5" fill="#f2b632"/>`,
    courier: `<rect x="6" y="56" width="48" height="30" rx="3" fill="#c8955b" stroke="#8a6436"/><path d="M6 66h48" stroke="#8a6436"/><path d="M27 56v10" stroke="#e0b07a" stroke-width="5"/>`,
  };

  // ---- the shop ----
  const SHOPS = [
    { key: "local", name: "Corner Pharmacy", sub: "SQLite + immu-sqlite · 2 counters", dots: '<i class="dot sqlite"></i><i class="dot immu"></i>' },
  ];
  const OPEN_AT = 3;            // customers waiting before counter 2 opens
  const DESK = [50, 76], STAFF_X = [63, 89], HEAD = 37, SPACING = 8, QUEUE_MIN = 3; // x positions in % of the room
  let dayOpen = false, stats, rushOn = false;

  function build() {
    waits.clear(); tweens.clear();
    scene.hidden = false;
    scene.innerHTML = `
      <div class="sc-top">
        <span class="sc-clock" id="scClock">08:00</span>
        <div class="sc-prog"><i id="scProg"></i></div>
        <div class="sc-speed" role="group" aria-label="Speed">${[1, 2, 4].map((v) => `<button data-speed="${v}" aria-pressed="${v === speed}">${v}×</button>`).join("")}</div>
      </div>
      <div class="sc-shops">${SHOPS.map((s) => `
        <div class="sc-shop" id="shop-${s.key}">
          <div class="sc-head">${s.dots}<b>${s.name}</b><span>${s.sub}</span></div>
          <div class="sc-room">
            <div class="sc-sign">✚ ${s.name}</div>
            <div class="sc-shelf s1"></div><div class="sc-shelf s2"></div>
            <div class="sc-door"></div>
            ${[0, 1].map((k) => `<div class="sc-staff${k ? " off" : ""}" style="left:${STAFF_X[k]}%">${personSvg(look({ coat: "#ffffff", shirt: ["#4c9dff", "#3ddc97"][k],
              hairKind: [2, 4][k], hairC: ["#2b1d14", "#8f2f1c"][k], skin: ["#c98e64", "#f6d3b3"][k], glasses: k === 0 }))}
              <div class="sc-bubble staff" hidden></div></div>`).join("")}
            <div class="sc-counter">${[0, 1].map((k) => `<div class="sc-win${k ? " off" : ""}"><b>${k + 1}</b><div class="sc-tx" hidden><span></span><i></i></div></div>`).join("")}</div>
            <div class="sc-people"></div>
            <div class="sc-rush" hidden></div>
          </div>
          <div class="sc-stats"></div>
        </div>`).join("")}
        <div class="sc-summary" id="scSummary" hidden></div>
      </div>
      <p class="sc-note">Counter 2 opens when ${OPEN_AT} are waiting and closes when nobody is; every counter is its own database writer on app.db. Time at the counter = that counter's measured database time × ${SCALE} (1 ms → ${SCALE} ms at 1×); talking and walking take fixed times. The lunch rush at 12:30 runs in real time.</p>`;
    scene.querySelectorAll("[data-speed]").forEach((b) => b.onclick = () => {
      speed = +b.dataset.speed;
      scene.querySelectorAll("[data-speed]").forEach((x) => x.setAttribute("aria-pressed", x === b));
    });
    for (const s of SHOPS) {
      const root = document.getElementById("shop-" + s.key);
      Object.assign(s, { root, people: root.querySelector(".sc-people"), rushEl: root.querySelector(".sc-rush"), statsEl: root.querySelector(".sc-stats"),
        desks: [0, 1].map((k) => ({ k, say: root.querySelectorAll(".sc-bubble.staff")[k], tx: root.querySelectorAll(".sc-tx")[k], c: null, served: 0, db: 0,
          staff: root.querySelectorAll(".sc-staff")[k], win: root.querySelectorAll(".sc-win")[k], open: k === 0, since: 0, openMin: 0, opened: 0 })),
        queue: [], served: 0, db: 0, closedAt: null, rush: null });
    }
    renderStats();
  }
  function renderStats() {
    for (const s of SHOPS) {
      if (!s.statsEl) continue;
      s.statsEl.innerHTML = `<span><b>${s.served}</b> served</span><span><b>${s.queue.length}</b> waiting</span>` +
        `<span><b>${fmtMs(s.db)}</b> database time</span>` +
        s.desks.map((d) => `<span class="ctr${d.c ? " busy" : ""}${d.open ? "" : " off"}">counter ${d.k + 1} <b>${d.served}</b> · ${fmtMs(d.db)}` +
          (d.k ? ` · open <b>${hm(openMinutes(d))}</b>` : "") + `</span>`).join("") +
        (s.rush ? `<span>rush <b>${(RUSH / (s.rush / 1000)).toFixed(0)}/s</b></span>` : "") +
        (s.closedAt ? `<span>closed <b>${hhmm(s.closedAt)}</b></span>` : "");
    }
  }
  function clock(m) {
    const el = document.getElementById("scClock");
    if (!el) return;
    el.textContent = hhmm(m) + (m > 1200 ? " after closing" : "");
    document.getElementById("scProg").style.width = `${Math.min(100, ((m - 480) / 720) * 100)}%`;
  }
  async function say(el, text, ms, kind = "") {
    el.innerHTML = esc(text);
    el.classList.remove("ok", "bad");
    if (kind) el.classList.add(kind);
    el.hidden = false;
    await simWait(ms);
    el.hidden = true;
  }

  // One queue and two counters; a free counter calls the next customer.
  function arrive(shop, lk, visit) {
    const el = document.createElement("div");
    el.className = "sc-person walking";
    el.innerHTML = personSvg(lk) + `<div class="sc-bubble" hidden></div>`;
    el.style.left = "-14%";
    shop.people.appendChild(el);
    const c = { el, x: -14, visit, bubble: el.querySelector(".sc-bubble") };
    shop.queue.push(c);
    c.arrived = tween(c, spot(shop.queue.length - 1), 900);
    renderStats();
    next(shop);
  }
  const spot = (i) => Math.max(QUEUE_MIN, HEAD - SPACING * i);
  function relayout(shop) { shop.queue.forEach((c, i) => tween(c, spot(i), 450)); }
  const hm = (m) => `${Math.floor(m / 60)} h ${String(Math.round(m % 60)).padStart(2, "0")}`;
  const openMinutes = (d) => d.openMin + (d.open && d.k ? minute() - d.since : 0);
  function setOpen(shop, d, open) {
    if (d.open === open) return;
    d.open = open;
    if (open) { d.since = minute(); d.opened++; } else d.openMin += minute() - d.since;
    d.staff.classList.toggle("off", !open);
    d.win.classList.toggle("off", !open);
    renderStats();
  }
  function next(shop) {
    const extra = shop.desks[1];
    if (!extra.open && shop.queue.length >= OPEN_AT) setOpen(shop, extra, true);
    for (const d of shop.desks) if (d.open && !d.c && shop.queue.length) { d.c = shop.queue.shift(); relayout(shop); serveAt(shop, d); }
    if (extra.open && !extra.c && !shop.queue.length) setOpen(shop, extra, false);
  }
  async function serveAt(shop, d) {
    const c = d.c;
    await c.arrived;
    await tween(c, DESK[d.k], 600);
    // The counter's own writer serves this visit now; the request runs while the customer talks.
    const req = c.visit.vid ? api("serve", { counter: d.k + 1, vid: c.visit.vid }).catch((e) => ({ ok: false, ms: 0, error: e.message })) : Promise.resolve(null);
    await say(c.bubble, c.visit.ask, 750);
    const r = await req;
    const dbms = r ? r.ms : 0;
    const hold = Math.max(120, dbms * SCALE);
    d.tx.hidden = false;
    d.tx.querySelector("span").textContent = `⏱ ${fmtMs(dbms)}`;
    const bar = d.tx.querySelector("i");
    bar.style.transition = "none"; bar.style.width = "0";
    void bar.offsetWidth;
    const t0 = simT;
    const tick = { step() { bar.style.width = Math.min(100, ((simT - t0) / hold) * 100) + "%"; } };
    tweens.add(tick);
    await simWait(hold);
    tweens.delete(tick);
    d.tx.hidden = true;
    const rep = !r ? c.visit.fail : r.error ? { text: `Sorry: ${r.error}`, kind: "bad" } : c.visit.reply(r);
    await say(d.say, rep.text, 750, rep.kind);
    shop.served++; shop.db += dbms; d.served++; d.db += dbms;
    d.c = null;
    renderStats();
    leave(c);
    next(shop);
    if (!dayOpen && !shop.closedAt && !shop.queue.length && shop.desks.every((x) => !x.c)) { shop.closedAt = minute(); setOpen(shop, shop.desks[1], false); renderStats(); maybeClose(); }
  }
  async function leave(c) {
    await tween(c, -16, 1100);
    c.el.remove();
  }

  // ---- visits: planned on the server, served by one of the counters ----
  const short = (name) => (name || "").split(" ").slice(0, 2).join(" ");
  const pharmacist = () => document.getElementById("pharmacist").value;
  const ok = (text) => ({ text, kind: "ok" });
  const ASK = {
    courier: () => "Delivery! 📦",
    otc: (v) => `${short(v.say.product)}, please.`,
    refill: (v) => v.say.patient ? `Refill for ${v.say.patient}.` : `New prescription, ${short(v.say.product).toLowerCase()}.`,
    newrx: (v) => `New prescription, ${short(v.say.product).toLowerCase()}.`,
    cd: () => "Prescription for my pain medication.",
    inspector: (v) => v.dispense_id ? `Inspector. Prove dispense #${v.dispense_id}.` : "Inspection!",
    audit: () => "Auditor. Full check, please.",
  };
  const REPLY = {
    courier: (v) => () => ok(`${v.say.n} restocked ✓`),
    otc: (v) => () => ok(`${money(v.say.cents)}, thanks ✓`),
    refill: (v) => () => ok(v.cd ? "Done; recorded in the CD register ✓" : v.say.patient ? `Done, ${v.say.fills_after} left ✓` : "Saved and dispensed ✓"),
    newrx: () => () => ok("Saved and dispensed ✓"),
    cd: () => () => ok("Dispensed; recorded in the CD register ✓"),
    inspector: () => (r) => ({ text: r.text, kind: r.ok ? "ok" : "bad" }),
    audit: () => (r) => ({ text: r.text, kind: r.ok ? "ok" : "bad" }),
  };
  const LOOK = {
    courier: () => look({ extra: EXTRA.courier, shirt: "#8a6436" }),
    inspector: () => look({ extra: EXTRA.inspector, shirt: "#24445c", pants: "#1f2a38", hairKind: 4, hairC: "#24445c", glasses: true }),
    audit: () => look({ extra: EXTRA.inspector, shirt: "#5b2a6e", pants: "#1f2a38", hairKind: 1, hairC: "#b8860b", glasses: true }),
  };
  async function planVisit(kind) {
    const v = await api("visit", { kind: kind === "courier" ? "restock" : kind, pharmacist: pharmacist() });
    const k = kind === "courier" ? "courier" : kind;
    if (v.kind === "refill" || v.kind === "newrx" || v.kind === "cd") { stats.dispenses++; if (v.cd) stats.cd++; }
    if (k === "inspector" || k === "audit") stats.proofs++;
    if (v.kind === "otc") stats.cents += v.say.cents;
    return { vid: v.vid, look: LOOK[k]?.(), ask: ASK[k](v), reply: REPLY[k](v) };
  }

  // ---- lunch rush: real time, from the server's progress events ----
  async function rush() {
    rushOn = true;
    for (const s of SHOPS) setOpen(s, s.desks[1], true); // a crowd: every counter opens (the clock is stopped, so no open time is added)
    for (const s of SHOPS) { s.rushEl.hidden = false; s.rushEl.innerHTML = `<b>Lunch rush: ${RUSH} customers at once</b><span>${RUSH_BATCH} per transaction · real time, not scaled</span>`; }
    try {
      const r = await api("rush", { n: RUSH, batch: RUSH_BATCH });
      for (const s of SHOPS) { s.rush = r.ms; s.rushServed = r.served; }
      stats.rush = r;
      renderStats();
      await new Promise((res) => setTimeout(res, 3500));
    } catch (e) { for (const s of SHOPS) s.rushEl.innerHTML = `<b>Rush failed</b><span>${esc(e.message)}</span>`; await new Promise((res) => setTimeout(res, 2500)); }
    for (const s of SHOPS) s.rushEl.hidden = true;
    rushOn = false;
    for (const s of SHOPS) next(s);
  }
  function onRush(p) {
    if (!rushOn) return;
    const all = p.counters || [];
    for (const s of SHOPS) {
      const done = p.ms != null;
      const rate = p.served / ((done ? p.ms : p.elapsed) / 1000);
      s.rushEl.innerHTML = `<b>Lunch rush: ${p.n} customers at once</b> <span class="small">${RUSH_BATCH} per transaction</span>
        <span>${done ? `all served in <b>${(p.ms / 1000).toFixed(2)} s</b>` : `${(p.elapsed / 1000).toFixed(1)} s…`} · <b>${rate.toFixed(0)}</b> customers/s</span>
        ${done ? `<span class="small">${p.tx["immu-sqlite"] || 0} durable commits, each one ledger transaction${p.errors ? ` · ${p.errors} failed` : ""}</span>` : ""}
        <div class="rbar"><i style="width:${(p.served / p.n) * 100}%"></i><em>${p.served} / ${p.n}</em></div>
        <span class="small">${all.map((c) => `counter ${c.counter} ${c.busy ? "●" : "○"}`).join(" · ")}</span>`;
    }
  }

  async function runDay() {
    stats = { cents: 0, dispenses: 0, cd: 0, proofs: 0, txFrom: null, rush: null };
    simT = 0;
    build();
    try { await api("day", {}); } catch (e) { toast(e.message, true); setState("idle"); return; }
    await refresh();
    stats.txFrom = S.ledger_tx;
    dayOpen = true;
    const done = { courier: false, insp: false, audit: false, rush: false };
    while (dayOpen && minute() < 1200) {
      let v;
      const m = minute();
      if (!done.courier) { v = "courier"; done.courier = true; }
      else if (!done.insp && m >= 690) { v = "inspector"; done.insp = true; }
      else if (!done.rush && m >= 750) { done.rush = true; await rush(); continue; }
      else if (!done.audit && m >= 990) { v = "audit"; done.audit = true; }
      else { const x = Math.random(); v = x < 0.42 ? "otc" : x < 0.68 ? "refill" : x < 0.88 ? "newrx" : "cd"; }
      let plan;
      try { plan = await planVisit(v); }
      catch (e) { plan = { ask: "Hello!", fail: { text: `Sorry: ${e.message}`, kind: "bad" } }; }
      if (state === "idle") return;
      const lk = plan.look || look();
      for (const s of SHOPS) arrive(s, lk, plan);
      refresh();
      // Next customer. Quiet hours, and two peaks (11:00-13:30,
      // 16:30-18:30) when one counter is not enough.
      const peak = (m >= 660 && m < 810) || (m >= 990 && m < 1110);
      await simWait(peak ? rnd(1200, 1900) : rnd(2600, 3800));
    }
    dayOpen = false;
    clock(1200);
    for (const s of SHOPS) if (!s.queue.length && s.desks.every((d) => !d.c) && !s.closedAt) { s.closedAt = Math.max(1200, minute()); setOpen(s, s.desks[1], false); }
    renderStats();
    maybeClose();
  }
  function maybeClose() {
    if (dayOpen || SHOPS.some((s) => !s.closedAt)) return;
    const [a] = SHOPS;
    const sum = document.getElementById("scSummary");
    sum.hidden = false;
    sum.innerHTML = `<b>Day over</b>
      <span>${a.served} customers · ${money(stats.cents)} counter sales · ${stats.dispenses} dispenses (${stats.cd} controlled) · ${stats.proofs} proof visits</span>
      <span><i class="dot sqlite"></i><i class="dot immu"></i> closed <b>${hhmm(a.closedAt)}</b> · ${fmtMs(a.db)} database time (${a.served ? fmtMs(a.db / a.served) : "–"} per customer) · counter 2 open ${hm(openMinutes(a.desks[1]))}${a.rush ? ` · rush: ${RUSH} in ${(a.rush / 1000).toFixed(2)} s` : ""}</span>
      <span class="small">Ledger: tx ${stats.txFrom} → ${S.ledger_tx} in app.db; every transaction provable, every row auditable</span>
      <button id="scAgain">Run another day</button>`;
    document.getElementById("scAgain").onclick = () => { setState("idle"); start(); };
    setState("closed");
  }

  // ---- controls: start, pause, resume ----
  function setState(s) {
    state = s;
    scene.classList.toggle("paused", s === "paused");
    const label = s === "running" ? "❚❚ Pause the day" : s === "paused" ? "▶ Resume the day" : "☀ Simulate a day";
    btn.textContent = label;
    btn.classList.toggle("on", s === "running" || s === "paused");
    const c = document.getElementById("cPlay");
    if (c) { c.textContent = label.toLowerCase(); c.classList.toggle("on", s === "running"); }
  }
  function start() {
    if (state === "running") return;
    if (state === "paused") { setState("running"); return; }
    setState("running");
    last = 0;
    requestAnimationFrame(frame);
    runDay();
  }
  function toggle() {
    if (state === "running") setState("paused");
    else start();
  }
  btn.onclick = toggle;
  window.day = { toggle, running: () => state === "running", rush: onRush };
  setState("idle");
})();
