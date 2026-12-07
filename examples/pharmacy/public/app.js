// SPDX-License-Identifier: AGPL-3.0-only
// Corner Pharmacy front end: the app on the left, the database calls it
// caused (server-sent events) and the benchmark on the right.
const $ = (s, el = document) => el.querySelector(s);
const esc = (s) => String(s ?? "").replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
const STORE = { sqlite: { name: "SQLite", cls: "sqlite" }, "immu-sqlite": { name: "immu-sqlite", cls: "immu" } };
const fmtMs = (ms) => (ms >= 100 ? ms.toFixed(0) + " ms" : ms >= 1 ? ms.toFixed(2) + " ms" : (ms * 1000).toFixed(ms * 1000 >= 10 ? 0 : 1) + " µs");
const fmtUs = (us) => fmtMs(us / 1000);
const money = (c) => "€" + (c / 100).toFixed(2);

async function api(path, body) {
  const r = await fetch("/api/" + path, body === undefined ? {} : { method: "POST", body: JSON.stringify(body) });
  const j = await r.json();
  if (!r.ok) throw new Error(j.error || r.statusText);
  return j;
}
let toastT;
function toast(msg, bad) {
  const t = $("#toast");
  t.textContent = msg; t.className = "on" + (bad ? " bad" : "");
  clearTimeout(toastT); toastT = setTimeout(() => (t.className = bad ? "bad" : ""), 3200);
}

// ---- tabs ----
document.querySelectorAll(".tabs").forEach((nav) => {
  const scope = nav.parentElement;
  nav.addEventListener("click", (e) => {
    const b = e.target.closest("button[data-tab]");
    if (!b) return;
    nav.querySelectorAll("button").forEach((x) => x.setAttribute("aria-selected", x === b));
    scope.querySelectorAll(":scope > section[data-panel]").forEach((p) => (p.hidden = p.dataset.panel !== b.dataset.tab));
  });
});

// ---- app state ----
let S = null;
const SHOWN = 5; // prescriptions and dispenses shown in the app
const results = {}; // per item key: {ok, text}
async function refresh() {
  S = await api("state");
  render();
}

function resultHtml(key) {
  const r = results[key];
  return r ? `<div class="result ${r.ok ? "ok" : "bad"}"><b>${esc(r.label)}</b> ${esc(r.text)}</div>` : "";
}

function render() {
  const opts = S.products.filter((p) => p.kind !== "otc")
    .map((p) => `<option value="${p.id}">${esc(p.name)}${p.kind === "cd" ? " (CD)" : ""}</option>`).join("");
  const sel = $("#rxProduct"); const keep = sel.value; sel.innerHTML = opts; if (keep) sel.value = keep;

  const tam = S.tampered?.id;
  // Demo view: the newest SHOWN of each list (the server sends up to 30).
  const more = (all) => (all.length > SHOWN ? `<p class="muted small more">Showing the newest ${SHOWN}.</p>` : "");
  $("#rxList").innerHTML = S.prescriptions.slice(0, SHOWN).map((r) => `
    <div class="item${tam === r.id ? " tampered" : ""}" data-key="rx${r.id}">
      <div>
        <div class="title">#${r.id} ${esc(r.patient)} <span class="tag ${r.kind}">${r.kind === "cd" ? "CD" : "Rx"}</span></div>
        <div class="meta">${esc(r.drug)} × ${r.qty} · ${esc(r.prescriber)} · ${esc(r.issued)}</div>
      </div>
      <div class="actions">
        <span class="fills"><b>${r.fills_left}</b> fill${r.fills_left === 1 ? "" : "s"} left</span>
        <button class="act-immu small" data-act="prove-rx" data-id="${r.id}" title="Current-value proof: immu_verifiable_latest + immu_verify_latest">Prove current</button>
        <button class="small" data-act="dispense" data-id="${r.id}" ${r.fills_left < 1 ? "disabled" : ""}>Dispense</button>
      </div>
      ${tam === r.id ? `<div class="tamper-note">Edited outside the app (fills_left was ${S.tampered.was}). Try <b>Prove current</b> or the audit.</div>` : ""}
      ${resultHtml("rx" + r.id)}
    </div>`).join("") + more(S.prescriptions) || `<p class="muted">No prescriptions.</p>`;

  $("#logList").innerHTML = S.dispenses.slice(0, SHOWN).map((d) => `
    <div class="item" data-key="d${d.id}">
      <div>
        <div class="title">Dispense #${d.id} <span class="tag ${d.kind}">${d.kind === "cd" ? "CD" : "Rx"}</span></div>
        <div class="meta">${esc(d.drug)} × ${d.qty} · prescription #${d.rx_id} · ${esc(d.pharmacist)} · ${esc(d.at)}</div>
      </div>
      <div class="actions">
        <button class="act-immu small" data-act="prove-d" data-id="${d.id}" title="Inclusion proof: immu_verifiable_sql_get + immu_verify_sql_entry">Prove</button>
      </div>
      ${resultHtml("d" + d.id + "p")}
    </div>`).join("") + more(S.dispenses) || `<p class="muted">Nothing dispensed yet. Dispense a prescription first.</p>`;

  $("#shelf").innerHTML = S.products.map((p) => `
    <div class="prod">
      <div class="name">${esc(p.name)}</div>
      <div class="row"><span><span class="tag ${p.kind}">${p.kind === "otc" ? "Counter" : p.kind === "cd" ? "CD" : "Rx"}</span> ${money(p.price_cents)}</span><span>${p.stock} in stock</span></div>
      ${p.kind === "otc" ? `<div class="row"><span></span><button class="small" data-act="sell" data-id="${p.id}" ${p.stock < 1 ? "disabled" : ""}>Sell 1</button></div>` : ""}
    </div>`).join("");
  $("#salesToday").textContent = `Counter sales today: ${S.sales.n} · ${money(S.sales.cents)}`;

  $("#ledgerTx").textContent = "tx " + S.ledger_tx;
  $("#ledgerTrust").textContent = S.trusted.ledger ? `inspector trusts tx ${S.trusted.ledger}` : "inspector has no trusted state yet";
  $("#cdCount").textContent = S.cd_dispenses ?? "–";
}

async function act(btn) {
  const id = +btn.dataset.id, a = btn.dataset.act;
  btn.disabled = true;
  try {
    if (a === "sell") { await api("sell", { product_id: id, qty: 1 }); toast("Sold 1 · plain SQLite"); }
    if (a === "dispense") {
      const r = await api("dispense", { rx_id: id, pharmacist: $("#pharmacist").value });
      toast(`Dispense #${r.id} recorded`);
    }
    if (a === "prove-d") {
      const r = await api("verify/dispense", { id });
      results["d" + id + "p"] = r.ok ? { label: "Ledger proof:", ok: true, text: `in the ledger; ${r.proof_bytes}-byte proof; trusted state tx ${r.from} → ${r.to}` } : { label: "", ok: false, text: "Not verified: " + r.error };
    }
    if (a === "prove-rx") {
      const r = await api("verify/prescription", { id });
      results["rx" + id] = r.ok ? { label: "Current-value proof:", ok: true, text: `${r.status} and ${r.strength} by the index (entry tx ${r.entry_tx}, ${r.proof_bytes}-byte proof)` } : { label: "", ok: false, text: "Not verified: " + r.error };
    }
  } catch (e) { toast(e.message, true); }
  await refresh();
  const el = document.querySelector(`[data-key="${a === "prove-rx" ? "rx" : "d"}${id}"]`);
  if (el && a !== "sell" && a !== "dispense") el.classList.add("flash");
}
document.addEventListener("click", (e) => { const b = e.target.closest("button[data-act]"); if (b) { window.app.stop(); act(b); } });

$("#newRxToggle").onclick = () => { const f = $("#newRx"); f.hidden = !f.hidden; if (!f.hidden) f.patient.focus(); };
$("#newRx").onsubmit = async (e) => {
  e.preventDefault();
  const f = new FormData(e.target);
  try {
    const r = await api("prescribe", { patient: f.get("patient").trim(), prescriber: f.get("prescriber").trim(),
      product_id: +f.get("product_id"), qty: +f.get("qty"), fills: +f.get("fills") });
    toast(`Prescription #${r.id} saved · ledgered`); e.target.patient.value = ""; e.target.hidden = true;
  } catch (err) { toast(err.message, true); }
  refresh();
};
$("#audit").onclick = runAudit;

// ---- live commands ----
const stats = {}; // store -> kind -> [ms]
const KINDS = [["read", "Reads"], ["write", "Writes"], ["proof", "Proofs"]];
function median(a) { const s = [...a].sort((x, y) => x - y); return s[s.length >> 1]; }
function renderStats() {
  $("#liveStats").innerHTML = Object.entries(STORE).map(([k, s]) => {
    const rows = KINDS.map(([kind, label]) => {
      const a = stats[k]?.[kind] || [];
      return `<tr><td>${label}</td><td>${a.length}</td><td>${a.length ? fmtMs(median(a)) : "–"}</td></tr>`;
    }).join("");
    return `<div class="lv"><div class="h"><i class="dot ${s.cls}"></i>${s.name}</div>
      <table><tr><th></th><th>calls</th><th>median</th></tr>${rows}</table></div>`;
  }).join("");
}
function hl(code) {
  // light highlighting: strings, then a few keywords
  return esc(code).replace(/(&quot;(?:[^&]|&(?!quot;))*?&quot;)/g, '<span class="str">$1</span>')
    .replace(/\b(await|db)\b(?![^<]*<\/span>)/g, '<span class="kw">$1</span>');
}
function addOp(op) {
  ((stats[op.store] ||= {})[op.kind] ||= []).push(op.ms);
  renderStats();
  const feed = $("#feed");
  $(".empty", feed)?.remove();
  const slowest = Math.max(...op.lines.map((l) => l.ms));
  const el = document.createElement("div");
  el.className = `op ${op.store} new`;
  el.innerHTML = `<header><i class="dot ${STORE[op.store].cls}"></i><span class="t">${esc(op.title)}</span>${op.counter ? `<span class="k">counter ${op.counter}</span>` : ""}
      <span class="k">${STORE[op.store].name} · ${op.kind}</span><span class="ms">${fmtMs(op.ms)}</span></header>
    <div class="lines">${op.lines.map((l) => `<div class="line${op.lines.length > 1 && l.ms === slowest ? " slow" : ""}"><code>${hl(l.code)}</code><span>${fmtMs(l.ms)}</span></div>`).join("")}</div>
    ${op.note ? `<div class="note">${esc(op.note)}</div>` : ""}`;
  feed.prepend(el);
  while (feed.children.length > 60) feed.lastChild.remove();
}
$("#clearFeed").onclick = () => { $("#feed").innerHTML = `<p class="muted empty">Cleared.</p>`; for (const k in stats) delete stats[k]; renderStats(); };
renderStats();
new EventSource("/api/events").onmessage = (e) => {
  const m = JSON.parse(e.data);
  if (m.counters || m.rush) { window.live?.counters(m); if (m.rush) window.day?.rush({ ...m.rush, counters: m.counters }); return; }
  window.live?.add(m);
  if (m.store !== "outside") addOp(m);
};

// ---- Live / List switch ----
document.querySelectorAll(".seg button").forEach((b) => b.onclick = () => {
  document.querySelectorAll(".seg button").forEach((x) => x.setAttribute("aria-pressed", x === b));
  const live = b.dataset.view === "live";
  $("#liveView").hidden = !live; $("#listView").hidden = live;
  $("#viewHint").textContent = live ? "Each call animated as it happens, with its measured time" : "Every call with its exact Node.js code and per-statement time";
});

// ---- audit, tamper, demo (used by the live view) ----
async function runAudit() {
  const o = $("#auditOut");
  try { const r = await api("audit", {}); o.className = "result " + (r.findings.length ? "bad" : "ok");
    o.textContent = r.findings.length ? r.findings.map((f) => `${f.check}: ${f.table_name} #${f.pk}, tx ${f.tx_id}: ${f.detail}`).join("; ") : "0 findings: tables match the ledger"; }
  catch (e) { o.className = "result bad"; o.textContent = e.message; }
}
async function toggleTamper() {
  try {
    if (S?.tampered) { await api("restore", {}); toast("File restored"); }
    else { const r = await api("tamper", {}); toast(`Prescription #${r.id} edited outside the app`, true); }
  } catch (e) { toast(e.message, true); }
  await refresh();
}
async function rush() {
  try { const r = await api("rush", { n: 200, batch: 10 });
    toast(`Rush: ${r.n} customers in ${(r.ms / 1000).toFixed(2)} s (${(r.served / (r.ms / 1000)).toFixed(0)}/s), ${r.batch} per transaction`); }
  catch (e) { toast(e.message, true); }
  refresh();
}
window.app = { audit: runAudit, toggleTamper, togglePlay: () => window.day.toggle(), rush, stop() {} };

// ---- benchmark ----
const tip = $("#tip");
function showTip(e, html) { tip.innerHTML = html; tip.style.opacity = 1;
  tip.style.left = Math.min(e.clientX + 12, innerWidth - tip.offsetWidth - 8) + "px"; tip.style.top = e.clientY + 12 + "px"; }
document.addEventListener("mousemove", (e) => {
  const r = e.target.closest?.(".brow");
  if (r) showTip(e, r.dataset.tip); else tip.style.opacity = 0;
});

$("#runBench").onclick = async () => {
  const b = $("#runBench"), st = $("#benchStatus");
  b.disabled = true; st.textContent = "Running… durable writes take a few seconds per store.";
  const t0 = performance.now();
  try {
    const r = await api("bench", { n: +$("#benchN").value });
    st.textContent = `Done in ${((performance.now() - t0) / 1000).toFixed(1)} s · Node ${r.node} · SQLite ${r.sqlite} · immu-sqlite ${r.immu} · ${r.platform}`;
    renderBench(r);
  } catch (e) { st.textContent = ""; toast(e.message, true); }
  b.disabled = false;
};

function renderBench(r) {
  const groups = [...new Set(r.results.map((x) => x.workload))];
  const desc = { write: "one durable single-row commit", read: "point read by key", "prove + verify tx": "fetch a transaction with its proof and verify it",
    "prove + verify row": "row inclusion proof, verified against the expected row" };
  let html = "";
  for (const g of groups) {
    const rows = r.results.filter((x) => x.workload === g);
    const max = Math.max(...rows.map((x) => x.median_us));
    html += `<div class="wl"><h3>${esc(g)} <small>${esc(desc[g] || "")} · median per call, lower is better</small></h3>`;
    for (const x of rows) {
      const s = STORE[x.store];
      html += `<div class="brow" data-tip="${esc(`<b>${s.name} · ${g}</b>median ${fmtUs(x.median_us)} · p95 ${fmtUs(x.p95_us)}<br>${x.ops_s.toLocaleString()} ops/s · n = ${x.n}`)}">
        <span class="lab"><i class="dot ${s.cls}"></i>${s.name}</span>
        <span class="track"><span class="fill" style="width:${Math.max(0.5, (x.median_us / max) * 100)}%;background:var(--${s.cls})"></span></span>
        <span class="v">${fmtUs(x.median_us)}</span></div>
        <div class="cmd"><code>${hl(x.code)}</code></div>`;
    }
    html += `</div>`;
  }
  const by = (w, s) => r.results.find((x) => x.workload === w && x.store === s);
  const ratio = (a, b) => (a && b ? (b.median_us / a.median_us) : NaN);
  const w = ratio(by("write", "sqlite"), by("write", "immu-sqlite"));
  const take = [
    `Ledgered write vs plain write: ${isFinite(w) ? (w >= 1 ? `${((w - 1) * 100).toFixed(0)}% slower` : `${((1 - w) * 100).toFixed(0)}% faster`) : "–"}. The commit's fsync dominates both.`,
    `Reads: ledgered tables read like plain tables (${fmtUs(by("read", "immu-sqlite").median_us)} vs ${fmtUs(by("read", "sqlite").median_us)}): the ledger is not on the read path.`,
    `Proofs: a transaction proof is ${fmtUs(by("prove + verify tx", "immu-sqlite").median_us)} and a row proof ${fmtUs(by("prove + verify row", "immu-sqlite").median_us)}, made and verified in the same process.`,
  ];
  html += `<ul class="takeaways">${take.map((t) => `<li>${esc(t)}</li>`).join("")}</ul>`;
  html += `<div class="btable"><table><thead><tr><th>Workload</th><th>Store</th><th>median</th><th>p95</th><th>ops/s</th></tr></thead><tbody>
    ${r.results.map((x) => `<tr><td>${esc(x.workload)}</td><td><i class="dot ${STORE[x.store].cls}"></i>${STORE[x.store].name}</td><td>${fmtUs(x.median_us)}</td><td>${fmtUs(x.p95_us)}</td><td>${x.ops_s.toLocaleString()}</td></tr>`).join("")}
  </tbody></table></div>`;
  $("#benchOut").innerHTML = html;
}

refresh();

// ---- resizable split: drag the divider, or focus it and use the arrow keys ----
(() => {
  const split = $(".split"), g = $("#gutter");
  const MIN = 25, MAX = 80, DEF = 53.5; // left pane, % of the width (default as 1.15fr : 1fr)
  const set = (p, save) => {
    p = Math.max(MIN, Math.min(MAX, p));
    split.style.gridTemplateColumns = `minmax(0, ${p}%) 8px minmax(0, 1fr)`;
    g.setAttribute("aria-valuenow", Math.round(p));
    if (save) try { localStorage.setItem("split", p); } catch {}
    return p;
  };
  let cur = DEF;
  try { const v = +localStorage.getItem("split"); if (v) cur = set(v); } catch {}
  g.addEventListener("pointerdown", (e) => {
    e.preventDefault();
    g.setPointerCapture(e.pointerId);
    document.body.classList.add("resizing");
    const r = split.getBoundingClientRect();
    const move = (ev) => { cur = set(((ev.clientX - r.left) / r.width) * 100); };
    const up = () => { g.removeEventListener("pointermove", move); g.removeEventListener("pointerup", up); document.body.classList.remove("resizing"); set(cur, true); };
    g.addEventListener("pointermove", move);
    g.addEventListener("pointerup", up);
  });
  g.addEventListener("keydown", (e) => {
    const d = { ArrowLeft: -2, ArrowRight: 2 }[e.key];
    if (d) { e.preventDefault(); cur = set(cur + d, true); }
    if (e.key === "Home") { e.preventDefault(); cur = set(DEF, true); }
  });
  g.addEventListener("dblclick", () => { cur = set(DEF, true); });
})();

// ---- "How it works" modal ----
const how = $("#how");
$("#howBtn").onclick = () => { how.showModal(); window.day?.running() && window.day.toggle(); };
$("#howClose").onclick = () => how.close();
how.addEventListener("click", (e) => { if (e.target === how) how.close(); });
