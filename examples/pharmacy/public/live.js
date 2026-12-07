// SPDX-License-Identifier: AGPL-3.0-only
// Live view: every traced database call (from /api/events) animated on a map
// of where it goes, the ledger's transactions as a chain, and the
// inspector's state. Nothing here is simulated: each pulse is one real call,
// labelled with the time the server measured for it.
(() => {
  const NS = "http://www.w3.org/2000/svg";
  const svg = document.getElementById("map");
  const $ = (id) => document.getElementById(id);
  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
  const esc = (s) => String(s ?? "").replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
  const C = { sqlite: "#ff7a45", immu: "#4c9dff", insp: "#3ddc97", bad: "#ff4d5e", app: "#e7eaef" };
  const KEY = { sqlite: "sqlite", "immu-sqlite": "immu", outside: "outside" };
  const reduced = matchMedia("(prefers-reduced-motion: reduce)").matches;
  const fmt = (ms) => (ms >= 100 ? ms.toFixed(0) + " ms" : ms >= 1 ? ms.toFixed(1) + " ms" : Math.max(1, Math.round(ms * 1000)) + " µs");

  // ---- map ----
  const P = {
    app: [90, 160, "app", "node:sqlite"], sqlite: [320, 80, "SQLite", "plain tables"], immu: [320, 238, "immu-sqlite", "ledgered tables"],
    insp: [560, 238, "inspector", "no trusted state"], outside: [90, 330, "sqlite3", "outside the app"],
  };
  const el = (t, a, p = svg) => { const e = document.createElementNS(NS, t); for (const k in a) e.setAttribute(k, a[k]); p.appendChild(e); return e; };
  el("rect", { class: "file", x: 232, y: 22, width: 176, height: 286, rx: 14 });
  el("text", { class: "filelbl", x: 320, y: 322, "text-anchor": "middle" }).textContent = "app.db: one file";
  const edges = {}, elbl = {}, use = {};
  const E = [["app", "sqlite"], ["app", "immu"], ["immu", "insp"], ["outside", "immu", "outside"]];
  for (const [a, b, kind] of E) {
    const [x0, y0] = P[a], [x1, y1] = P[b];
    const d = `M${x0},${y0} L${x1},${y1}`;
    edges[a + b] = el("path", { class: "edge" + (kind === "outside" ? " outside" : ""), d, "stroke-width": 1.2 });
    use[a + b] = 0;
    const mid = edges[a + b].getPointAtLength(edges[a + b].getTotalLength() / 2);
    elbl[a + b] = el("text", { class: "elbl", x: mid.x, y: mid.y - 7, opacity: 0 });
  }
  const pulses = el("g", {});
  const st = {};
  for (const k in P) {
    const [x, y, n, s] = P[k];
    const small = k === "outside";
    const g = el("g", { class: "st" + (small ? " dim" : ""), transform: `translate(${x},${y})` });
    el("circle", { class: "ring", r: 28, stroke: k === "outside" ? C.bad : C[k] }, g);
    el("circle", { class: "body", r: small ? 16 : 26, stroke: k === "outside" ? C.bad : C[k] }, g);
    const cnt = el("text", { y: 5, "font-size": small ? 11 : 13, "font-weight": 600 }, g);
    cnt.textContent = k === "app" ? "▸" : k === "outside" ? "$" : "0";
    el("text", { class: "nm", y: small ? 30 : 44 }, g).textContent = n;
    const sub = el("text", { class: "sub", y: small ? 42 : 58 }, g);
    sub.textContent = s;
    st[k] = { g, cnt, sub, n: 0 };
  }
  const bump = (k) => { if (k !== "app" && k !== "outside") st[k].cnt.textContent = ++st[k].n; };

  function fly(a, b, color, { hollow = false, dur = 420, r = 5, ms = null, tag = "" } = {}) {
    const fwd = !!edges[a + b], key = fwd ? a + b : b + a, path = edges[key];
    if (!path) return Promise.resolve();
    path.setAttribute("stroke-width", 1.2 + Math.min(++use[key], 30) * 0.13);
    path.setAttribute("stroke", "#3b4a5c");
    const len = path.getTotalLength();
    const lb = ms != null ? el("text", { class: "plbl", fill: color }, pulses) : null;
    if (lb) lb.textContent = (tag ? tag + " · " : "") + fmt(ms);
    const c = el("circle", { class: "pulse", r, fill: hollow ? "none" : color, stroke: color, "stroke-width": 2, style: `color:${color}` }, pulses);
    const done = () => {
      c.remove();
      if (lb) {
        lb.remove();
        const e = elbl[key];
        e.textContent = (tag ? tag + " · " : "") + fmt(ms); e.setAttribute("fill", color); e.setAttribute("opacity", 1);
        clearTimeout(e.t); e.t = setTimeout(() => e.setAttribute("opacity", 0.4), 1400);
      }
    };
    if (reduced || document.hidden || behind) { done(); return Promise.resolve(); }
    return new Promise((res) => {
      const t0 = performance.now();
      (function f(t) {
        let p = Math.min(1, (t - t0) / dur);
        p = p < 0.5 ? 2 * p * p : 1 - Math.pow(-2 * p + 2, 2) / 2;
        const pt = path.getPointAtLength((fwd ? p : 1 - p) * len);
        c.setAttribute("cx", pt.x); c.setAttribute("cy", pt.y);
        if (lb) { lb.setAttribute("x", pt.x); lb.setAttribute("y", pt.y - 11); }
        if (p < 1) requestAnimationFrame(f); else { done(); res(); }
      })(t0);
    });
  }
  async function call(target, color, ms, opts = {}) {
    st[target].g.classList.add("busy");
    await fly("app", target, color, opts);
    if (!behind) await sleep(opts.fast ? 40 : 110);
    st[target].g.classList.remove("busy");
    bump(target);
    await fly(target, "app", color, { r: 3, dur: opts.fast ? 260 : 480, hollow: true, ms, tag: opts.tag });
  }

  // ---- chain, chips, stats, feed ----
  const blocks = new Map();
  function addBlock(b, fresh) {
    if (!b || blocks.has(b.id)) return;
    const ch = $("chain");
    ch.querySelector(".cempty")?.remove();
    if (blocks.size) { const l = document.createElement("div"); l.className = "lnk"; ch.appendChild(l); }
    const d = document.createElement("div");
    d.className = "blk" + (fresh ? " new" : "");
    d.innerHTML = `<b>tx ${b.id}</b><span title="Alh ${esc(b.alh)}">${esc((b.alh || "").slice(0, 10))}</span><span>${esc(b.label || "")}</span>`;
    ch.appendChild(d);
    blocks.set(b.id, { ...b, el: d });
    while (blocks.size > 80) { // keep the newest 80 in the page
      const [k, v] = blocks.entries().next().value;
      if (v.el.nextElementSibling?.classList.contains("lnk")) v.el.nextElementSibling.remove();
      v.el.remove(); blocks.delete(k);
    }
    ch.scrollLeft = 1e6;
    $("cTx").textContent = "tx " + b.id;
    $("cAlh").textContent = "· " + (b.alh || "").slice(0, 6) + "…";
  }
  function inspector(ok, msg) {
    const c = $("cState");
    c.className = "chip " + (ok === true ? "ok" : ok === false ? "bad" : "");
    c.innerHTML = `inspector <b>${esc(msg)}</b>`;
  }
  // Per engine: calls, median time, and commits per second over the last
  // 5 s (write calls that committed; counted when the server reports them).
  const calls = { sqlite: [], immu: [] }, commits = { sqlite: [], immu: [] }, WIN = 5000;
  const med = (a) => { if (!a.length) return "–"; const s = [...a].sort((x, y) => x - y); return fmt(s[s.length >> 1]); };
  const rate = (k) => { const t = Date.now() - WIN; const a = commits[k]; while (a.length && a[0] < t) a.shift(); return a.length / (WIN / 1000); };
  let statT = 0;
  function stats() {
    if (statT) return;
    statT = setTimeout(() => {
      statT = 0;
      const r = { sqlite: rate("sqlite"), immu: rate("immu") }, max = Math.max(1, ...Object.values(r));
      $("cstats").innerHTML = [["sqlite", "SQLite"], ["immu", "immu-sqlite"]].map(([k, n]) =>
        `<div class="cstat" style="--c:${C[k]}"><div class="l">${n}</div><div class="v">${r[k] ? r[k].toFixed(r[k] < 10 ? 1 : 0) : 0}<small> commits/s</small></div>` +
        `<div class="tp"><i style="width:${(r[k] / max) * 100}%"></i></div><div class="m">${calls[k].length} calls · median ${med(calls[k])}</div></div>`).join("");
    }, 120);
  }
  setInterval(() => { if (Object.values(commits).some((a) => a.length)) stats(); }, 1000);

  // Counters: the pharmacy has two, each its own writer (its own SQLite
  // connection to app.db). State from the server.
  let ctrs = [], lastRush = null;
  function renderCounters() {
    const rr = lastRush, ms = rr ? (rr.ms ?? rr.elapsed) : 0, rate = rr ? rr.served / ((ms || 1) / 1000) : 0;
    const cells = [1, 2].map((k) => {
      const c = ctrs.find((x) => x.counter === k) || { served: 0, ms: 0, busy: false };
      return `<div class="ctr${c.busy ? " busy" : ""}" title="Counter ${k}: its own SQLite connection"><i class="lamp"></i><b>${k}</b>` +
        `<span>${c.served} served</span><span>${c.served ? fmt(c.ms / c.served) + " avg" : "–"}</span></div>`;
    }).join("");
    const tp = rr ? `<div class="rush"><span><b>${rate.toFixed(0)}</b> customers/s</span>` +
      `<span class="m">${rr.ms != null ? `rush: ${rr.served} in ${(rr.ms / 1000).toFixed(2)} s, ${rr.batch} per transaction` : `rush: ${rr.served}/${rr.n}…`}</span></div>`
      : `<div class="rush m">press <b>rush</b> to measure throughput</div>`;
    $("ccount").innerHTML = `<div class="cshop" style="--c:${C.immu}"><div class="cn"><i class="dot sqlite"></i><i class="dot immu"></i><b>Counters</b><span>SQLite + immu-sqlite</span></div>${cells}${tp}</div>`;
  }
  let ctrT = 0;
  function counters(m) {
    if (m.counters) ctrs = m.counters;
    if (m.rush) lastRush = m.rush;
    if (m.rush) $("cRush").textContent = m.rush.done ? "rush: 200 customers" : "rush running…";
    if (!ctrT) ctrT = setTimeout(() => { ctrT = 0; renderCounters(); }, 80);
  }
  function hl(code) {
    return esc(code).replace(/(&quot;(?:[^&]|&(?!quot;))*?&quot;)/g, '<span class="str">$1</span>');
  }
  function log(op, color, cls) {
    const f = $("cfeed");
    f.querySelector(".cempty")?.remove();
    const d = document.createElement("div");
    d.className = "ev " + (cls || "");
    d.style.setProperty("--c", color);
    const shown = op.lines.slice(0, 4).map((l) => l.code).join("\n") + (op.lines.length > 4 ? `\n… ${op.lines.length - 4} more` : "");
    d.innerHTML = `<div class="h"><b>${esc(op.title)}</b><span class="k">${esc((op.store === "outside" ? "outside the app" : op.store) + " · " + op.kind)}</span>` +
      `<span class="us">${op.store === "outside" ? "" : fmt(op.ms)}</span></div><code>${hl(shown)}</code>${op.note ? `<div class="n">${esc(op.note)}</div>` : ""}`;
    f.prepend(d);
    while (f.children.length > 40) f.lastChild.remove();
  }

  // ---- one op → one animation ----
  async function show(op, fast) {
    const m = op.meta || {};
    const color = { sqlite: C.sqlite, "immu-sqlite": C.immu, outside: C.bad }[op.store];
    const ok = m.ok === false || (m.findings && m.findings.length) ? "bad" : m.ok === true || (m.findings && !m.findings.length) ? "good" : "";
    log(op, color, ok);
    if (op.store !== "outside") { calls[KEY[op.store]].push(op.ms); if (op.kind === "write" && m.ok !== false) commits[KEY[op.store]].push(Date.now()); }
    stats();
    const o = { fast, dur: fast ? 260 : 420, hollow: op.kind !== "write", tag: op.counter ? "counter " + op.counter : "" };
    if (op.store === "sqlite") await call("sqlite", C.sqlite, op.ms, o);
    else if (op.store === "immu-sqlite" && op.kind !== "proof") {
      await Promise.all([call("immu", C.immu, op.ms, o), m.plain ? call("sqlite", C.sqlite, null, { ...o, r: 4 }) : null]);
      if (m.tx) addBlock(m.tx, true);
    } else if (op.store === "immu-sqlite") {
      await call("immu", C.immu, op.ms, o);
      if (m.findings) await auditSweep(m.findings);
      else {
        await fly("immu", "insp", m.ok === false ? C.bad : C.insp, { hollow: true, dur: 480 });
        verdict(m, "ledger");
      }
    } else if (op.store === "outside") {
      st.outside.g.classList.remove("dim");
      await fly("outside", "immu", C.bad, { dur: 700 });
      if (m.restored) { st.immu.g.classList.remove("err"); document.querySelectorAll(".blk.bad").forEach((d) => d.classList.remove("bad")); inspector(null, "file restored; prove or audit again"); st.outside.g.classList.add("dim"); }
      $("cTamper").textContent = m.restored ? "tamper with the file" : "restore the file";
    }
  }
  function verdict(m, which) {
    if (m.ok === false) { inspector(false, "NOT verified"); st.insp.g.classList.add("err"); return; }
    st.insp.g.classList.remove("err");
    bump("insp");
    st.insp.sub.textContent = `trusts app.db tx ${m.trusted}`;
    inspector(true, "verified ✓");
    const b = blocks.get(m.entry_tx || m.trusted);
    if (b) { b.el.classList.add("hl"); setTimeout(() => b.el.classList.remove("hl"), 900); }
  }
  async function auditSweep(findings) {
    const bad = new Set(findings.map((f) => f.tx));
    const list = [...blocks.values()];
    for (const b of list) {
      b.el.scrollIntoView({ inline: "center", block: "nearest" });
      await sleep(reduced || behind ? 0 : Math.max(30, 220 - list.length * 8));
      b.el.classList.add(bad.has(b.id) ? "bad" : "ok");
    }
    if (findings.length) {
      st.immu.g.classList.add("err");
      const f = findings[0];
      inspector(false, `TAMPER DETECTED · ${f.table} #${f.pk}, tx ${f.tx}`);
    } else {
      st.immu.g.classList.remove("err");
      inspector(true, `audit ok · ${blocks.size ? "tx 1–" + [...blocks.keys()].pop() : "empty"}`);
      await fly("immu", "insp", C.insp, { dur: 480 });
    }
    setTimeout(() => document.querySelectorAll(".blk.ok").forEach((d) => d.classList.remove("ok")), 1600);
  }

  // Queue: animate in order; when calls arrive faster than the animations,
  // skip ahead (state still updates).
  const queue = [];
  let running = false, behind = false;
  async function pump() {
    if (running) return;
    running = true;
    while (queue.length) {
      const op = queue.shift();
      const fast = queue.length > 0 || op.kind === "read";
      behind = queue.length > 4; // too far behind: apply the state, skip the animation
      try { await show(op, fast); } catch (e) { console.error(e); }
    }
    running = false;
  }

  // ---- startup and controls ----
  async function loadChain() {
    const r = await fetch("/api/chain").then((x) => x.json());
    if (!r.txs.length) $("chain").innerHTML = `<div class="cempty">no ledger transactions yet</div>`;
    for (const b of r.txs) addBlock(b, false);
    if (r.tampered) { $("cTamper").textContent = "restore the file"; st.outside.g.classList.remove("dim"); }
  }
  stats();
  renderCounters();
  inspector(null, "no proof yet");
  $("cfeed").innerHTML = `<div class="cempty">Use the app on the left, or press ▶ play demo.</div>`;
  loadChain();

  window.live = { add(op) { if (op.bulk && queue.length > 40) { bulk(op); return; } queue.push(op); pump(); }, counters };
  // During a rush the calls arrive far faster than they can be animated:
  // count them and keep the chain current, skip the animation.
  function bulk(op) {
    const m = op.meta || {};
    if (op.store !== "outside") { calls[KEY[op.store]].push(op.ms); if (op.kind === "write") commits[KEY[op.store]].push(Date.now()); }
    stats();
    if (m.tx) addBlock(m.tx, false);
  }

  $("cAudit").onclick = () => window.app.audit();
  $("cTamper").onclick = () => window.app.toggleTamper();
  $("cPlay").onclick = () => window.app.togglePlay();
  $("cRush").onclick = () => window.app.rush();
})();
