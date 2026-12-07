// SPDX-License-Identifier: AGPL-3.0-only
// immu-monitor dashboard: polls /api/flow once a second and draws the flow
// map, the mascot and the troubleshooting cards. No framework, no build step.
(() => {
  const qs = new URLSearchParams(location.search);
  const theme = qs.get("theme") || "dark"; // dark by default; ?theme=light or ?theme=auto
  const root = document.documentElement;
  if (theme === "auto") root.dataset.theme = matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light";
  else root.dataset.theme = theme === "light" ? "light" : "dark";
  const API = qs.get("api") || "api/flow";
  const $ = (id) => document.getElementById(id);
  const NS = "http://www.w3.org/2000/svg";
  const reduced = matchMedia("(prefers-reduced-motion: reduce)").matches;

  // ---------------------------------------------------------------- formatting
  const dash = "–";
  const isNum = (x) => typeof x === "number" && isFinite(x);
  const num = (x, d = 0) => (isNum(x) ? x.toLocaleString(undefined, { maximumFractionDigits: d, minimumFractionDigits: d }) : dash);
  const rate = (x) => (isNum(x) ? (x >= 100 ? num(x) : x >= 10 ? num(x, 1) : num(x, 2)) : dash);
  const short = (x) => (!isNum(x) ? dash : x >= 1e6 ? num(x / 1e6, 1) + "M" : x >= 1e4 ? num(x / 1e3, 1) + "k" : x >= 100 ? num(x) : num(x, 1));
  const ms = (x) => (!isNum(x) ? dash : x >= 60000 ? Math.floor(x / 60000) + "m " + Math.round((x % 60000) / 1000) + "s" : x >= 1000 ? num(x / 1000, 1) + " s" : x >= 10 ? num(x) + " ms" : num(x, 1) + " ms");
  const bytes = (x) => {
    if (!isNum(x)) return dash;
    const u = ["B", "KiB", "MiB", "GiB", "TiB"]; let i = 0;
    while (Math.abs(x) >= 1024 && i < u.length - 1) { x /= 1024; i++; }
    return num(x, i === 0 || Math.abs(x) >= 100 ? 0 : 1) + " " + u[i];
  };
  const ago = (t) => { const s = Math.max(0, (Date.now() - t) / 1000); return s < 90 ? Math.round(s) + "s" : s < 5400 ? Math.round(s / 60) + "m" : s < 172800 ? Math.floor(s / 3600) + "h " + Math.round((s % 3600) / 60) + "m" : Math.floor(s / 86400) + "d " + Math.floor((s % 86400) / 3600) + "h"; };
  const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" })[c]);
  const SYNC = ["OFF", "NORMAL", "FULL", "EXTRA"], TEMP = ["DEFAULT", "FILE", "MEMORY"];
  const LVN = { info: 0, ok: 0, warn: 1, crit: 2 }, LVS = ["", "warn", "crit"];

  // ---------------------------------------------------------------- mascot
  const MOOD = {
    ok: { word: "chill", c1: "#7ef0a6", c2: "#22b45a" },
    warn: { word: "uneasy", c1: "#e8f07a", c2: "#9fb326" },
    crit: { word: "on fire", c1: "#ffa3b4", c2: "#e2385d" },
    sleep: { word: "asleep", c1: "#b9c2e6", c2: "#6a74a0" },
  };
  let moodNow = null;
  function mascot(mood) {
    if (mood === moodNow) return;
    moodNow = mood;
    const m = MOOD[mood], svg = $("mascot");
    svg.setAttribute("class", "mx-mascot mood-" + mood);
    const eyes = mood === "sleep"
      ? `<path class="m-closed" d="M19 30 q4 3 8 0"/><path class="m-closed" d="M37 30 q4 3 8 0"/>`
      : `<g class="m-eyes"><ellipse cx="23" cy="29" rx="3.4" ry="${mood === "crit" ? 4.8 : 4.2}"/><ellipse cx="41" cy="29" rx="3.4" ry="${mood === "crit" ? 4.8 : 4.2}"/></g>`;
    const mouth = { ok: `<path class="m-mouth" d="M24 39 Q32 46 40 39"/>`, warn: `<path class="m-mouth" d="M24 43 Q28 39.5 32 43 Q36 46.5 40 43"/>`,
      crit: `<ellipse class="m-mouth open" cx="32" cy="43" rx="4.8" ry="5.8"/>`, sleep: `<path class="m-mouth" d="M28 42 Q32 44 36 42"/>` }[mood];
    const extra = mood === "ok" ? `<ellipse class="m-blush" cx="15" cy="38" rx="4" ry="2.5"/><ellipse class="m-blush" cx="49" cy="38" rx="4" ry="2.5"/>`
      : mood === "sleep" ? `<text class="m-z" x="52" y="10">z</text><text class="m-z z2" x="58" y="4">z</text>`
      : `<path class="m-sweat" d="M53 12 Q57 19 53 21 Q49 19 53 12 Z"/>`;
    svg.innerHTML = `<defs><radialGradient id="mg" cx="35%" cy="28%" r="80%"><stop offset="0" stop-color="${m.c1}"/><stop offset="1" stop-color="${m.c2}"/></radialGradient></defs>
      <g class="m-body"><path fill="url(#mg)" d="M32 5 C47 5 58 15 59 31 C60 47 50 59 32 59 C14 59 4 47 5 31 C6 15 17 5 32 5 Z"/>
      <ellipse class="m-shine" cx="22" cy="15" rx="7" ry="4" transform="rotate(-20 22 15)"/>${eyes}${mouth}${extra}</g>`;
  }

  // ---------------------------------------------------------------- KPIs
  const KPIS = [
    { key: "commits", label: "Commits", tone: "query", fmt: (v) => [rate(v), "/s"] },
    { key: "lock_p99", label: "Lock wait p99", tone: "read", fmt: (v) => [ms(v), ""], level: (v) => (v > 1000 ? 2 : v > 100 ? 1 : 0) },
    { key: "wal_used", label: "WAL in use", tone: "wal", fmt: (v, s) => [bytes(v), "/ " + bytes(s.wal_bound_bytes)], level: (v, s) => (v > 4 * s.wal_bound_bytes ? 2 : v > 1.25 * s.wal_bound_bytes ? 1 : 0) },
    { key: "ledger_tx", label: "Ledger tx", tone: "ledger", fmt: (v) => [rate(v), "/s"] },
  ];
  $("kpis").innerHTML = KPIS.map((k) => `<div class="mx-kpi t-${k.tone}" id="kpi-${k.key}"><div class="l">${k.label}</div><div class="v">${dash}</div>
    <svg viewBox="0 0 120 30" preserveAspectRatio="none"><path class="area"/><path class="line"/></svg></div>`).join("");
  function spark(box, data) {
    const [area, line] = box.querySelectorAll("path"), xs = data.filter(isNum);
    if (xs.length < 2) { area.setAttribute("d", ""); line.setAttribute("d", ""); return; }
    const lo = Math.min(0, ...xs), span = Math.max(...xs) - lo || 1;
    const d = data.map((v, i) => [(i / (data.length - 1)) * 120, 27 - ((isNum(v) ? v : lo) - lo) / span * 22]).map(([x, y], i) => (i ? "L" : "M") + x.toFixed(1) + "," + y.toFixed(1)).join(" ");
    line.setAttribute("d", d); area.setAttribute("d", d + " L120,30 L0,30 Z");
  }

  // ---------------------------------------------------------------- map scaffolding
  const map = $("map");
  const el = (tag, attrs = {}, parent = map) => { const e = document.createElementNS(NS, tag); for (const k in attrs) e.setAttribute(k, attrs[k]); parent.appendChild(e); return e; };
  const text = (x, y, cls, s = "", parent = map) => { const t = el("text", { x, y, class: cls }, parent); t.textContent = s; return t; };
  const Y0 = 50, H = 470;
  const BOX = {
    app: { x: 10, w: 192, title: "APPLICATION", tone: "query", areas: ["app", "settings"] },
    tx: { x: 280, w: 205, title: "TRANSACTIONS", tone: "query", areas: ["locks", "tx"] },
    wal: { x: 562, w: 226, title: "WAL", tone: "wal", areas: ["wal"] },
    file: { x: 866, w: 186, title: "DATABASE FILE", tone: "buffer", areas: ["file"] },
    ledger: { x: 1130, w: 180, title: "LEDGER (EXTENSION)", tone: "ledger", areas: ["ledger", "extension"] },
  };
  const pipeLayer = el("g");
  for (const b of Object.values(BOX)) {
    b.g = el("g", { class: "t-" + b.tone });
    b.rect = el("rect", { class: "box", x: b.x, y: Y0, width: b.w, height: H, rx: 12 }, b.g);
    el("rect", { class: "tick", x: b.x + 14, y: Y0 + 15, width: 3, height: 13, rx: 1.5 }, b.g);
    text(b.x + 23, Y0 + 26, "ttl", b.title, b.g);
    b.aside = text(b.x + b.w - 14, Y0 + 26, "aside", "", b.g);
  }
  // A key/value row in a box; returns a setter.
  function kv(boxId, y, key) {
    const b = BOX[boxId], k = text(b.x + 14, y, "k", key, b.g), v = text(b.x + b.w - 14, y, "v", "", b.g);
    return (val, lvl = 0) => { v.textContent = val; v.setAttribute("class", "v " + LVS[lvl]); };
  }
  const sec = (boxId, y, label, tone) => text(BOX[boxId].x + 14, y, "sec" + (tone ? " t-" + tone : ""), label, BOX[boxId].g);
  const sep = (boxId, y) => el("line", { class: "sep", x1: BOX[boxId].x + 14, x2: BOX[boxId].x + BOX[boxId].w - 14, y1: y, y2: y }, BOX[boxId].g);
  function crew(boxId, y, tone, title) {
    const b = BOX[boxId], g = el("g", { class: "t-" + tone }, b.g);
    el("rect", { class: "crew", x: b.x + 12, y, width: b.w - 24, height: 44, rx: 9 }, g);
    el("circle", { class: "spin-bg", cx: b.x + 31, cy: y + 22, r: 9 }, g);
    const spin = el("circle", { class: "spin", cx: b.x + 31, cy: y + 22, r: 9 }, g);
    text(b.x + 48, y + 19, "crew-t", title, g);
    const sub = text(b.x + 48, y + 34, "crew-s", "", g);
    const led = el("circle", { class: "led", cx: b.x + b.w - 22, cy: y + 15, r: 3.5 }, g);
    return (on, subtitle, lvl = 0) => {
      spin.setAttribute("class", "spin" + (on && !reduced ? " on" : ""));
      sub.textContent = subtitle;
      led.setAttribute("class", "led " + ["ok", "warn", "crit"][lvl]);
    };
  }

  // ---- Application
  const A = BOX.app;
  sec("app", Y0 + 52, "CONNECTIONS");
  const slots = [];
  for (let i = 0; i < 18; i++) slots.push(el("circle", { class: "slot", cx: A.x + 24 + (i % 6) * 30, cy: Y0 + 74 + Math.floor(i / 6) * 26, r: 8 }, A.g));
  const appLegend = [["write", "writing"], ["read", "reading"], ["intx", "in transaction"], ["wait", "waiting on the lock"], ["ckpt", "checkpointer"], ["idle", "idle"]].map(([cls, label], i) => {
    const y = Y0 + 162 + i * 19;
    el("circle", { class: "slot " + (cls === "idle" ? "" : cls), cx: A.x + 19, cy: y - 4, r: 4.5, style: "animation:none" }, A.g);
    const b = BOX.app, k = text(b.x + 30, y, "k", label, b.g), v = text(b.x + b.w - 14, y, "v", "", b.g);
    return { cls, set: (val, lvl = 0) => { v.textContent = val; v.setAttribute("class", "v " + LVS[lvl]); } };
  });
  sep("app", Y0 + 282);
  const appRows = ["reads / s", "writes / s", "rows written / s", "proofs, states / s", "read p99", "write p99", "synchronous"].map((k, i) => kv("app", Y0 + 304 + i * 22, k));

  // ---- Transactions
  const T = BOX.tx;
  const txBig = text(T.x + 14, Y0 + 66, "big", dash, T.g);
  text(T.x + 14, Y0 + 84, "k", "commits per second", T.g);
  const txBars = ["commits", "autocommit", "rollbacks"].map((k, i) => {
    const y = Y0 + 112 + i * 22;
    text(T.x + 14, y, "k", k, T.g);
    el("rect", { class: "bar-bg", x: T.x + 92, y: y - 8, width: 62, height: 6, rx: 3 }, T.g);
    const bar = el("rect", { class: "bar", x: T.x + 92, y: y - 8, width: 0, height: 6, rx: 3 }, T.g);
    const v = text(T.x + T.w - 14, y, "v", "", T.g);
    return (val, max) => { bar.setAttribute("width", Math.max(0, Math.min(1, (val || 0) / (max || 1))) * 62); v.textContent = rate(val); };
  });
  sec("tx", Y0 + 192, "LOCK WAIT (BEGIN)");
  const lw50 = kv("tx", Y0 + 214, "p50"), lw99 = kv("tx", Y0 + 236, "p99"), busy = kv("tx", Y0 + 258, "SQLITE_BUSY / s");
  sec("tx", Y0 + 292, "COMMIT");
  const c50 = kv("tx", Y0 + 314, "p50"), c99 = kv("tx", Y0 + 336, "p99"), tdur = kv("tx", Y0 + 358, "transaction p99");
  sec("tx", Y0 + 392, "LONGEST OPEN");
  const longTx = kv("tx", Y0 + 414, "transaction");

  // ---- WAL
  const W = BOX.wal;
  const walW = kv("wal", Y0 + 56, "written / s"), walC = kv("wal", Y0 + 78, "checkpointed / s"), walWait = kv("wal", Y0 + 100, "waiting");
  sec("wal", Y0 + 134, "WAL IN USE", "wal");
  const walUseT = text(W.x + W.w - 14, Y0 + 134, "aside", "", W.g);
  const SEGS = 20, segW = (W.w - 28 - (SEGS - 1) * 2) / SEGS;
  const segs = Array.from({ length: SEGS }, (_, i) => el("rect", { class: "seg", x: W.x + 14 + i * (segW + 2), y: Y0 + 146, width: segW, height: 16, rx: 2 }, W.g));
  const bx = W.x + 14 + 16 * (segW + 2) - 1;
  el("line", { class: "boundline", x1: bx, x2: bx, y1: Y0 + 141, y2: Y0 + 167 }, W.g);
  const walSegT = text(W.x + 14, Y0 + 184, "crew-s", "", W.g);
  sec("wal", Y0 + 216, "WAL CREW", "wal");
  const ckCrew = crew("wal", Y0 + 228, "buffer", "Checkpointer");
  const rsCrew = crew("wal", Y0 + 280, "wal", "WAL restarts");
  sep("wal", Y0 + 340);
  const walFile = kv("wal", Y0 + 362, "WAL file on disk"), walAuto = kv("wal", Y0 + 384, "auto-checkpoint"), walCk = kv("wal", Y0 + 406, "app checkpoints / s"), walPpc = kv("wal", Y0 + 428, "pages written / commit");

  // ---- Database file
  const F = BOX.file;
  const fBig = text(F.x + 14, Y0 + 66, "big", dash, F.g);
  text(F.x + 14, Y0 + 84, "k", "on disk", F.g);
  const fRows = ["growth / s", "pages", "page size", "checkpointed / s"].map((k, i) => kv("file", Y0 + 114 + i * 22, k));
  sec("file", Y0 + 222, "MONITOR");
  const fColl = kv("file", Y0 + 244, "collector"), fUp = kv("file", Y0 + 266, "watching for");

  // ---- Ledger
  const L = BOX.ledger;
  const lBig = text(L.x + 14, Y0 + 66, "big", dash, L.g);
  text(L.x + 14, Y0 + 84, "k", "head transaction", L.g);
  const lRows = ["transactions / s", "entries / s", "entries / tx", "ledger bytes / s", "tables", "last signed state"].map((k, i) => kv("ledger", Y0 + 114 + i * 22, k));
  sec("ledger", Y0 + 262, "EXTENSION CREW", "ledger");
  const ixCrew = crew("ledger", Y0 + 274, "ledger", "Index");
  const ckxCrew = crew("ledger", Y0 + 326, "buffer", "immu_check");
  const frCrew = crew("ledger", Y0 + 378, "crit", "Freeze guard");

  // ---- pipes with particles
  const PIPES = [
    { id: "q", tone: "query", d: `M${A.x + A.w},${Y0 + 120} C${A.x + A.w + 24},${Y0 + 120} ${T.x - 24},${Y0 + 110} ${T.x},${Y0 + 110}` },
    { id: "r", tone: "read", d: `M${T.x},${Y0 + 172} C${T.x - 24},${Y0 + 172} ${A.x + A.w + 24},${Y0 + 236} ${A.x + A.w},${Y0 + 236}` },
    { id: "w", tone: "wal", d: `M${T.x + T.w},${Y0 + 110} C${T.x + T.w + 25},${Y0 + 110} ${W.x - 25},${Y0 + 154} ${W.x},${Y0 + 154}` },
    { id: "c", tone: "buffer", d: `M${W.x + W.w},${Y0 + 250} C${W.x + W.w + 25},${Y0 + 250} ${F.x - 25},${Y0 + 120} ${F.x},${Y0 + 120}` },
    { id: "l", tone: "ledger", d: `M${T.x + T.w - 40},${Y0} C${T.x + T.w - 40},${Y0 - 34} ${T.x + T.w},${Y0 - 34} ${T.x + T.w + 40},${Y0 - 34} L${L.x},${Y0 - 34} C${L.x + 60},${Y0 - 34} ${L.x + 90},${Y0 - 30} ${L.x + 90},${Y0}` },
  ];
  const pipes = {};
  for (const p of PIPES) {
    const g = el("g", { class: "pipe t-" + p.tone }, pipeLayer);
    el("path", { class: "pipe-bed", d: p.d }, g);
    const core = el("path", { class: "pipe-core", d: p.d }, g);
    const len = core.getTotalLength(), end = core.getPointAtLength(len), pre = core.getPointAtLength(len - 6);
    const a = Math.atan2(end.y - pre.y, end.x - pre.x), hx = (dx, dy) => [end.x + dx * Math.cos(a) - dy * Math.sin(a), end.y + dx * Math.sin(a) + dy * Math.cos(a)].join(",");
    el("path", { class: "pipe-head", d: `M${hx(0, 0)} L${hx(-9, -5)} L${hx(-9, 5)} Z` }, g);
    const dots = Array.from({ length: 9 }, () => el("circle", { class: "pipe-dot", r: 3, style: "opacity:0" }, g));
    const mid = core.getPointAtLength(len / 2);
    const pill = el("rect", { class: "pill", y: mid.y - 10, height: 20, rx: 10 }, g);
    const pt = text(mid.x, mid.y + 4, "pill-t", "", g);
    pipes[p.id] = { g, tone: p.tone, core, len, dots, level: 0, phase: Math.random() * len, pill, pt, mid };
  }
  map.appendChild(pipeLayer); // pipes and their labels on top of the boxes
  function setPipe(id, value, label) {
    const p = pipes[id], on = isNum(value) && value > 0;
    p.level = on ? Math.min(1, Math.log10(1 + value) / 3) : 0;
    p.g.setAttribute("class", `pipe t-${p.tone}` + (on ? " on" : ""));
    p.pt.textContent = label;
    const w = label.length * 6.3 + 18;
    p.pill.setAttribute("x", p.mid.x - w / 2); p.pill.setAttribute("width", w);
  }
  let lastT = performance.now();
  function animate(t) {
    const dt = Math.min(0.1, (t - lastT) / 1000); lastT = t;
    for (const p of Object.values(pipes)) {
      const n = p.level > 0 && !reduced ? Math.max(1, Math.min(9, Math.round((p.len / 110) * (1 + p.level * 3)))) : 0;
      p.phase = (p.phase + dt * (35 + 150 * p.level)) % p.len;
      p.dots.forEach((d, i) => {
        if (i >= n) { d.style.opacity = 0; return; }
        const at = (p.phase + (i * p.len) / n) % p.len, pt = p.core.getPointAtLength(at);
        d.setAttribute("cx", pt.x); d.setAttribute("cy", pt.y);
        d.style.opacity = Math.max(0, Math.min(1, Math.min(at, p.len - at) / 14));
      });
    }
    requestAnimationFrame(animate);
  }
  requestAnimationFrame(animate);

  // ---------------------------------------------------------------- render
  let lastSay = "";
  const connState = (c) => (/checkpoint/i.test(c.name) ? "ckpt" : c.begin_p99 > 100 || c.busy > 0 ? "wait" : c.open_tx_ms > 0 ? "intx" : c.tx > 0 ? "write" : "idle");

  function render(s) {
    const { app, file, ledger, health } = s;
    const P = app.probes > 0, r = app.rate, lat = app.lat;
    const mood = health.mood || health.level;
    mascot(mood);
    const chips = [s.sqlite_version ? "SQLite " + s.sqlite_version : null, ledger.enabled ? `ledger "${ledger.name}"` : "plain SQLite",
      ledger.enabled ? (ledger.index ? "index on" : "index off") : null, file.wal_mode ? "WAL" : "no WAL", "up " + ago(s.started), s.demo ? "demo data" : null].filter(Boolean);
    $("chips").innerHTML = chips.map((c) => `<span class="mx-chip">${esc(c)}</span>`).join("") +
      `<span class="mx-chip mood ${mood === "sleep" ? "info" : health.level}">feeling ${MOOD[mood].word}</span>`;
    if (health.say !== lastSay) { // re-pop the bubble only when it says something new
      const say = $("say"), clone = say.cloneNode(false);
      clone.textContent = health.say; say.replaceWith(clone); lastSay = health.say;
    }

    const last = s.hist[s.hist.length - 1] || {};
    for (const k of KPIS) {
      const box = $("kpi-" + k.key), v = last[k.key], lvl = k.level && isNum(v) ? k.level(v, s) : 0;
      const [a, b] = k.key === "lock_p99" && !P ? ["no probe", ""] : k.fmt(v, s);
      box.querySelector(".v").innerHTML = esc(a) + (b ? `<small>${esc(b)}</small>` : "");
      box.className = `mx-kpi t-${k.tone} ${LVS[lvl]}`;
      spark(box, s.hist.map((h) => h[k.key]));
    }

    const areaLv = {};
    for (const h of health.items) areaLv[h.area] = Math.max(areaLv[h.area] || 0, LVN[h.level]);
    for (const b of Object.values(BOX)) b.rect.setAttribute("class", "box " + LVS[Math.max(0, ...b.areas.map((a) => areaLv[a] || 0))]);

    // Application
    A.aside.textContent = P ? `${app.probes} conn` : "no probe";
    const states = app.connections.map(connState);
    if (P && r.reads > 0) { const i = states.indexOf("idle"); if (i >= 0) states[i] = "read"; }
    slots.forEach((d, i) => { d.setAttribute("class", "slot " + (i < states.length && states[i] !== "idle" ? states[i] : "")); d.style.opacity = i < states.length ? 1 : 0.3; });
    for (const l of appLegend) l.set(P ? num(states.filter((x) => x === l.cls).length) : dash, l.cls === "wait" && states.includes("wait") ? 2 : 0);
    const syncs = [...new Set(app.connections.map((c) => SYNC[c.settings?.synchronous] ?? "?"))].join(", ");
    [rate(r.reads), rate(r.writes), rate(r.rows_written), rate(r.publish), ms(lat.read.p99), ms(lat.write.p99), syncs || dash].forEach((v, i) =>
      appRows[i](P ? v : dash, i === 6 && app.connections.some((c) => c.settings?.synchronous < 2) ? 2 : 0));

    // Transactions
    T.aside.textContent = P ? rate(r.tx) + " tx/s" : "";
    txBig.textContent = P ? rate(r.commits) : isNum(ledger.delta?.tx) ? rate(ledger.delta.tx) : dash;
    const mx = Math.max(r.commits || 0, 1);
    txBars[0](r.commits, mx); txBars[1](r.autocommit_writes, mx); txBars[2](r.rollbacks, mx);
    const l99 = lat.begin.p99;
    lw50(P ? ms(lat.begin.p50) : dash); lw99(P ? ms(l99) : dash, l99 > 1000 ? 2 : l99 > 100 ? 1 : 0);
    busy(P ? rate(r.busy) : dash, r.busy > 0 ? 2 : 0);
    c50(P ? ms(lat.commit.p50) : dash); c99(P ? ms(lat.commit.p99) : dash, lat.commit.p99 > 100 ? 1 : 0); tdur(P ? ms(lat.tx.p99) : dash);
    longTx(app.open_tx_ms ? ms(app.open_tx_ms) : dash, app.open_tx_ms > 30000 ? 2 : app.open_tx_ms > 5000 ? 1 : 0);

    // WAL
    const bound = s.wal_bound_bytes, used = file.wal_used_bytes || 0;
    W.aside.textContent = file.wal_mode ? "WAL mode" : "not WAL";
    walW(bytes(file.wal_written_bytes) + "/s"); walC(bytes(file.ckpt_bytes) + "/s"); walWait(bytes(file.wal_pending_bytes));
    walUseT.textContent = `${bytes(used)} / ${bytes(bound)}`;
    const per = bound / 16;
    segs.forEach((g, i) => g.setAttribute("class", "seg" + (used > i * per ? (i >= 16 ? " hot" : " on") : "")));
    walSegT.textContent = `${num(Math.min(used / bound, 99) * 100)}% of the bound · ${num(file.wal_frames)} frames`;
    const ckApp = app.connections.some((c) => /checkpoint/i.test(c.name));
    const autoOn = app.connections.some((c) => c.tx > 0 && c.settings?.wal_autocheckpoint > 0);
    ckCrew(file.ckpt_bytes > 0, file.ckpt_bytes > 0 ? `${bytes(file.ckpt_bytes)}/s` + (autoOn ? " · in commits" : ckApp ? " · own connection" : "")
      : file.wal_pending_frames > 0 ? "idle while frames wait" : "idle", areaLv.wal || (autoOn && app.writers > 1 ? 1 : 0));
    rsCrew(file.wal_restarts > 0, `${num(file.wal_restarts_total)} since start` + (file.wal_restarts ? " · just now" : ""), used > 1.25 * bound ? 1 : 0);
    walFile(bytes(file.wal_file_bytes));
    walAuto(P ? [...new Set(app.connections.map((c) => c.settings?.wal_autocheckpoint ?? "?"))].join(", ") : dash, autoOn && app.writers > 1 ? 1 : 0);
    walCk(P ? rate(r.checkpoints) : dash);
    // Write amplification: WAL pages per commit (the index adds about 5 per row change).
    const commitsNow = P ? r.commits : ledger.delta?.tx;
    walPpc(commitsNow > 0 && file.page_size ? num(file.wal_written_bytes / (file.page_size + 24) / commitsNow, 1) : dash);

    // File
    F.aside.textContent = "";
    fBig.textContent = bytes(file.db_bytes);
    [bytes(file.db_growth) + "/s", isNum(file.db_bytes) && file.page_size ? num(file.db_bytes / file.page_size) : dash, file.page_size ? bytes(file.page_size) : dash, bytes(file.ckpt_bytes) + "/s"].forEach((v, i) => fRows[i](v));
    fColl(ms(s.collect_ms)); fUp(ago(s.started));

    // Ledger
    const d = ledger.delta || {};
    L.aside.textContent = "";
    lBig.textContent = ledger.enabled ? "tx " + short(ledger.head) : ledger.error ? "read error" : "no ledger";
    [rate(d.tx), rate(d.entries), d.tx ? num(d.entries / d.tx, 1) : dash, "≈ " + bytes(d.bytes) + "/s", num(ledger.tables), isNum(ledger.last_state) ? "tx " + short(ledger.last_state) : "none"].forEach((v, i) => lRows[i](ledger.enabled ? v : dash));
    ixCrew(ledger.index && d.tx > 0, ledger.enabled ? (ledger.index ? (d.tx > 0 ? "tree updating" : "tree idle") : "off") : "–");
    const ck = ledger.check || {}, nck = ck.rows ? ck.rows.length : null;
    const ckErr = (ck.rows || []).some((x) => x.status === "error");
    ckxCrew(false, !ledger.enabled ? "–" : ck.unavailable ? "not loaded" : ck.error ? "failed" : nck === null ? "waiting" : nck ? `${nck} finding${nck > 1 ? "s" : ""}` : "ready", ckErr || ck.error ? 2 : nck ? 1 : 0);
    frCrew(!!ledger.frozen, ledger.frozen ? "FROZEN" : ledger.enabled ? "not frozen" : "–", ledger.frozen ? 2 : 0);

    // Pipes
    const txr = P ? r.tx : d.tx;
    setPipe("q", txr, `${rate(txr)} tx/s`);
    setPipe("r", P ? r.reads : 0, P ? `${short(r.reads)} reads/s` : "reads: no probe");
    setPipe("w", file.wal_written_bytes, `${bytes(file.wal_written_bytes)}/s`);
    setPipe("c", file.ckpt_bytes, `ckpt ${bytes(file.ckpt_bytes)}/s`);
    setPipe("l", d.tx, ledger.enabled ? `${rate(d.tx)} ledger tx/s · ${short(d.entries)} entries/s` : "no ledger");

    // Troubleshooting
    const items = health.items.length ? health.items : [{ level: "ok", area: "all", title: "All clear", why: "Nothing in the operating notes is being broken right now.", fix: null }];
    $("trouble").innerHTML = items.map((h) => `<div class="mx-card ${h.level}"><div class="h"><span class="lv">${h.level === "info" ? "tip" : h.level} · ${esc(h.area)}</span><span class="t">${esc(h.title || h.text)}</span></div>` +
      (h.why ? `<div class="why">${esc(h.why)}</div>` : "") + (h.fix ? `<div class="fix">${esc(h.fix)}</div>` : "") + `</div>`).join("");

    // Connections
    $("conn-note").textContent = P ? "" : "(none: add the probe to the app)";
    $("conns").querySelector("tbody").innerHTML = app.connections.map((c, i) => {
      const t = c.settings || {};
      return `<tr><td><span class="dot ${states[i]}"></span></td><td>${esc(c.name)}</td><td>${esc(c.pid)}</td><td>${esc(t.journal_mode ?? "?")}</td>` +
        `<td class="${t.synchronous < 2 ? "bad" : ""}">${SYNC[t.synchronous] ?? "?"}</td>` +
        `<td class="${t.wal_autocheckpoint > 0 && c.tx > 0 && app.writers > 1 ? "meh" : ""}">${esc(t.wal_autocheckpoint ?? "?")}</td>` +
        `<td>${TEMP[t.temp_store] ?? "?"}</td><td>${rate(c.tx)}</td>` +
        `<td class="${c.begin_p99 > 1000 ? "bad" : c.begin_p99 > 100 ? "meh" : ""}">${ms(c.begin_p99)}</td><td>${c.open_tx_ms ? ms(c.open_tx_ms) : dash}</td></tr>`;
    }).join("");

    // Demo buttons, snapshot time, file
    const poke = $("poke");
    if (s.demo) {
      poke.hidden = false;
      if (!poke.dataset.built) {
        poke.dataset.built = "1";
        poke.innerHTML = `<span>Demo data — poke it:</span>` + Object.entries(s.demo.scenarios).map(([k, v]) => `<button type="button" data-k="${k}">${esc(v)}</button>`).join("");
        poke.addEventListener("click", (e) => {
          const k = e.target.dataset?.k;
          if (k) fetch("api/poke", { method: "POST", headers: { "content-type": "application/json" }, body: JSON.stringify({ scenario: k }) });
        });
      }
      poke.querySelectorAll("button").forEach((b) => b.classList.toggle("active", s.demo.active.includes(b.dataset.k)));
    }
    $("snap").textContent = "snapshot " + new Date(s.at).toLocaleTimeString();
    $("db").textContent = s.db;
  }

  async function poll() {
    try {
      render(await (await fetch(API, { cache: "no-store" })).json());
    } catch (e) {
      console.error(e);
      mascot("crit");
      $("say").textContent = "I can't reach the monitor. Is it still running?";
      lastSay = "";
    }
    setTimeout(poll, 1000);
  }
  poll();
})();
