#!/usr/bin/env node
// SPDX-License-Identifier: AGPL-3.0-only
// Overnight run for SQLite and immu-sqlite (no immudb): test suites, stress
// scenarios and soakd crash runs, in rounds until the deadline, each job
// watched and recorded by immu-monitor. Jobs run one at a time.
//
//   node bench/overnight/overnight.mjs [--hours 9] [--minutes-per-scenario 8] [--out build/overnight/<stamp>]
//        [--scenarios a,b|none] [--soak oltp,mixed-16|none] [--no-tests]
//        [--ckpt-timeout 250] [--pause-above 256] [--pause-scenarios w1-note]
//
// Stress jobs use the checkpoint policy of the operating notes (§2, §3): every
// scenario gets --ckpt-timeout (RESTART busy timeout, ms), and the scenarios in
// --pause-scenarios (default the single writer, w1-note; --single-writer is an
// older name for it) also get --pause-above (MiB). --ckpt-timeout 10000 --pause-above 0
// restores the setup of the runs before 2026-11-18.
//
// Output, in OUT:
//   results.jsonl          one line per job: what ran, pass/fail, key numbers, findings
//   summary.md             rewritten after every job: the night so far
//   <round>-<job>/         the job's monitor recording, report.md, logs, and the
//                          database when the job failed (deleted when it passed)
// Ports: monitors on 7080 (page) and 7081 (probes); nothing touches 7070/7071.
import { spawn } from "node:child_process";
import fs from "node:fs";
import { join, dirname, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { DatabaseSync } from "node:sqlite";
import { summarize, report } from "../../monitor/recorder.mjs";

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "../..");
const EXT = join(ROOT, "build/dist/immu." + (process.platform === "darwin" ? "dylib" : "so"));
const a = {}; for (let i = 2; i < process.argv.length; i++) if (process.argv[i].startsWith("--")) a[process.argv[i].slice(2)] = process.argv[i + 1] && !process.argv[i + 1].startsWith("--") ? process.argv[++i] : true;
const HOURS = +(a.hours || 9), MIN = +(a["minutes-per-scenario"] || 8);
const stamp = new Date().toISOString().replace(/[:T]/g, "-").slice(0, 16);
const OUT = resolve(a.out || join(ROOT, "build/overnight", stamp));
const DEADLINE = Date.now() + HOURS * 3600e3;
const CKPT_TIMEOUT = +(a["ckpt-timeout"] ?? 250), PAUSE_ABOVE = +(a["pause-above"] ?? 256);
const SINGLE_WRITER = new Set(String(a["pause-scenarios"] || a["single-writer"] || "w1-note").split(","));
const SCENARIOS = a.scenarios === "none" ? [] : (a.scenarios || "w1-note,w4-note,w4-default,w8-note-batch,w16-note,long-reader,crash,schema,noindex,plain,oversize").split(",");
const SOAKS = a.soak === "none" ? [] : (a.soak || "oltp,mixed-16").split(",");
const TESTS = !a["no-tests"];
const PORT = 7080, UDP = 7081;
fs.mkdirSync(OUT, { recursive: true });
const log = (...x) => { const l = `[${new Date().toISOString().slice(11, 19)}] ${x.join(" ")}`; console.log(l); fs.appendFileSync(join(OUT, "overnight.log"), l + "\n"); };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function run(cmd, args, { cwd = ROOT, logFile, env = {}, timeoutMs = 0 } = {}) {
  return new Promise((res) => {
    const out = logFile ? fs.openSync(logFile, "a") : "ignore";
    const p = spawn(cmd, args, { cwd, env: { ...process.env, ...env }, stdio: ["ignore", out, out] });
    let to = null; if (timeoutMs) to = setTimeout(() => p.kill("SIGKILL"), timeoutMs);
    p.on("exit", (code, sig) => { if (to) clearTimeout(to); if (logFile) fs.closeSync(out); res({ code, sig }); });
  });
}
function startMonitor(db, dir, label) {
  const lf = fs.openSync(join(dir, "monitor.log"), "a");
  const p = spawn(process.execPath, [join(ROOT, "monitor/immu-monitor.mjs"), "--db", db, "--port", String(PORT), "--udp", String(UDP), "--record", join(dir, "rec"), "--label", label],
    { cwd: ROOT, stdio: ["ignore", lf, lf] });
  return { stop: () => new Promise((r) => { p.once("exit", () => { fs.closeSync(lf); r(); }); p.kill("SIGTERM"); setTimeout(() => p.kill("SIGKILL"), 10000); }) };
}
const rmdb = (f) => { for (const s of ["", "-wal", "-shm"]) fs.rmSync(f + s, { force: true }); };
const results = [];
function record(r) {
  r.at = new Date().toISOString(); results.push(r);
  fs.appendFileSync(join(OUT, "results.jsonl"), JSON.stringify(r) + "\n");
  writeSummary();
  log(`${r.ok ? "PASS" : "FAIL"} ${r.job} round ${r.round}${r.note ? " · " + r.note : ""}`);
}

// ---------------------------------------------------------------- jobs

async function testJob(round, target) {
  const dir = join(OUT, `${round}-make-${target}`); fs.mkdirSync(dir, { recursive: true });
  const t = Date.now(); const { code } = await run("make", [target], { logFile: join(dir, "make.log"), timeoutMs: 3600e3 });
  const tail = fs.readFileSync(join(dir, "make.log"), "utf8").trim().split("\n").slice(-3).join(" | ");
  record({ job: `make ${target}`, round, ok: code === 0, seconds: Math.round((Date.now() - t) / 1000), note: code === 0 ? "" : tail.slice(0, 300) });
}

async function stressJob(round, sc) {
  const dir = join(OUT, `${round}-stress-${sc}`); fs.mkdirSync(dir, { recursive: true });
  const db = join(dir, "stress.db"); rmdb(db);
  const mon = startMonitor(db, dir, `stress ${sc}`);
  await sleep(500);
  const ckpt = ["--ckpt-timeout", String(CKPT_TIMEOUT)];
  if (SINGLE_WRITER.has(sc) && PAUSE_ABOVE > 0) ckpt.push("--pause-above", String(PAUSE_ABOVE));
  const { code } = await run(process.execPath, ["--no-warnings", join(ROOT, "monitor/stress.mjs"), "--db", db, "--overwrite", "--scenario", sc, "--seconds", String(MIN * 60), "--out", join(dir, "result.json"), ...ckpt],
    { logFile: join(dir, "stress.log"), env: { IMMU_MONITOR_PORT: String(UDP) }, timeoutMs: (MIN * 60 + 900) * 1000 });
  await sleep(1500); await mon.stop();
  let res = {}; try { res = JSON.parse(fs.readFileSync(join(dir, "result.json"), "utf8")); } catch {}
  const s = summarize(join(dir, "rec"));
  const ok = code === 0 && res.ok === true;
  if (ok) rmdb(db);
  record({ job: `stress ${sc}`, round, ok, ckpt: ckpt.join(" "), note: ok ? "" : `exit ${code}; failed: ${(res.failed || ["no result"]).join(",")}`,
    commits: res.commits, tx_per_s: res.tx_per_s, proofs: res.verified, kills: res.kills, errors: res.errors, checks: res.checks && { contract: res.checks.contract, audit: res.checks.audit?.length, immu_check: res.checks.immu_check?.length, integrity: res.checks.integrity, oversize: res.checks.oversize?.ok },
    check_seconds: res.check_seconds, db_bytes: res.db_bytes, monitor: brief(s) });
}

// soakd (C driver) with kill -9 and resume, the C verifier alongside.
async function soakJob(round, profile) {
  const dir = join(OUT, `${round}-soakd-${profile}`); fs.mkdirSync(dir, { recursive: true });
  const db = join(dir, "immu.db");
  const mon = startMonitor(db, dir, `soakd ${profile}`);
  const secs = MIN * 60, t0 = Date.now(), until = t0 + secs * 1000;
  const flags = ["-profile", profile, "-autockpt", "0", "-checkpointer", "1000", "-rate", "8", "-seed", String(round)];
  // The verifier starts once soakd has created the database (it exits at
  // once without one); its exit is tracked from the start.
  let verifier = null, verifierExit = null;
  const startVerifier = async () => {
    for (let i = 0; i < 60 && !fs.existsSync(db); i++) await sleep(500);
    verifier = spawn(join(ROOT, "build/soak/verifier"), ["-dir", dir, "-interval", "10", "-duration", "0"], { stdio: ["ignore", fs.openSync(join(dir, "verifier.log"), "a"), fs.openSync(join(dir, "verifier.log"), "a")] });
    verifierExit = new Promise((r) => verifier.once("exit", r));
  };
  let kills = 0, first = true, soakExit = [];
  while (Date.now() < until - 15000) {
    const left = Math.max(10, Math.round((until - Date.now()) / 1000));
    const p = spawn(join(ROOT, "build/soak/soakd"), ["-dir", dir, ...flags, "-duration", String(left), ...(first ? [] : ["-resume"])],
      { stdio: ["ignore", fs.openSync(join(dir, "soakd.log"), "a"), fs.openSync(join(dir, "soakd.log"), "a")] });
    if (first) startVerifier();
    first = false;
    // No timer after the third kill: setTimeout treats Infinity (or anything
    // above 2^31-1 ms) as 1 ms, which killed every resumed run at once.
    // A kill lands at least 30 s before the end, so the resume that follows
    // has time to start (the loop needs 15 s) and the job ends on a clean
    // run. With under 90 s left no kill is armed (2026-11-20: a kill 13 s
    // before the end left the job ending on SIGKILL).
    const room = until - Date.now() - 90e3;
    const killAt = kills < 3 && room > 0 ? 60e3 + Math.random() * Math.min(150e3, room) : null;
    const r = await new Promise((res) => { const to = killAt == null ? null : setTimeout(() => { p.kill("SIGKILL"); kills++; }, killAt); p.on("exit", (code, sig) => { if (to) clearTimeout(to); res({ code, sig }); }); });
    soakExit.push(r.sig || r.code);
    if (!r.sig) break; // finished its duration
    await sleep(1000);
  }
  await sleep(12000);
  if (verifier) { verifier.kill("SIGTERM"); await Promise.race([verifierExit, sleep(20000)]); verifier.kill("SIGKILL"); }
  await mon.stop();
  const vlog = fs.readFileSync(join(dir, "verifier.log"), "utf8");
  const m = vlog.match(/verifier: (\d+) cycles, checked (\d+), rejected (\d+), violations (\d+), backwards (\d+)/);
  let audit = null, integrity = null, check = null;
  try {
    const d = new DatabaseSync(db, { allowExtension: true }); d.loadExtension(EXT);
    integrity = d.prepare("PRAGMA integrity_check").get().integrity_check;
    audit = d.prepare("SELECT count(*) AS n FROM immu_audit").get().n;
    check = d.prepare("SELECT count(*) AS n FROM immu_check").get().n;
    d.close();
  } catch (e) { integrity = "error: " + e.message; }
  const ok = !!m && +m[3] === 0 && +m[4] === 0 && +m[5] === 0 && integrity === "ok" && audit === 0 && check === 0 && soakExit[soakExit.length - 1] === 0;
  const s = summarize(join(dir, "rec"));
  if (ok) for (const f of fs.readdirSync(dir)) if (/^immu\.db/.test(f) || /^plain\.db/.test(f) || /^oracle-.*\.jsonl$/.test(f)) fs.rmSync(join(dir, f), { force: true });
  record({ job: `soakd ${profile}`, round, ok, note: ok ? "" : `verifier ${m ? m.slice(1).join("/") : "no summary"}, integrity ${integrity}, audit ${audit}, check ${check}, exits ${soakExit.join(",")}`,
    kills, verifier: m && { cycles: +m[1], checked: +m[2], rejected: +m[3], violations: +m[4], backwards: +m[5] }, integrity, audit, check, monitor: brief(s) });
}

function brief(s) {
  return { tx_p50: s.tx.p50, tx_max: s.tx.max, lock_p99_median: s.lock_wait.p99_median, lock_max: s.lock_wait.max, commit_max: s.commit.max,
    wal_used_max: s.wal.used_max, checkpoint_p99_max: s.checkpoint_p99_max, ppc: s.pages_per_commit_median, busy: s.busy_total,
    crit_s: s.levels.crit || 0, warn_s: s.levels.warn || 0,
    findings: s.findings.map((g) => ({ level: g.level, area: g.area, worst: g.worst, seconds: g.seconds, episodes: g.episodes })) };
}

// ---------------------------------------------------------------- summary

const ms = (x) => (x == null ? "–" : x >= 1000 ? (x / 1000).toFixed(1) + " s" : Math.round(x) + " ms");
const mib = (x) => (x == null ? "–" : Math.round(x / 1048576) + " MiB");
function writeSummary() {
  const L = [`# Overnight run`, "", `- Output: \`${OUT}\``, `- Started ${results[0]?.at || "–"}, deadline ${new Date(DEADLINE).toISOString()}, ${MIN} min per scenario`,
    `- Checkpoint policy: \`--ckpt-timeout ${CKPT_TIMEOUT}\` for every stress scenario, \`--pause-above ${PAUSE_ABOVE}\` for ${[...SINGLE_WRITER].join(", ")}`,
    `- Jobs: ${results.length}, passed ${results.filter((r) => r.ok).length}, **failed ${results.filter((r) => !r.ok).length}**`, ""];
  const fails = results.filter((r) => !r.ok);
  if (fails.length) { L.push("## Failures", ""); for (const r of fails) L.push(`- round ${r.round} **${r.job}**: ${r.note}`); L.push(""); }
  L.push("## Jobs", "", "| Round | Job | Result | tx/s | Lock p99 (median s) | Lock max | Commit max | WAL max | Ckpt p99 max | Pages/commit | Crit s | Top finding |", "| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |");
  for (const r of results) {
    const m = r.monitor || {};
    L.push(`| ${r.round} | ${r.job} | ${r.ok ? "pass" : "**FAIL**"} | ${r.tx_per_s ?? m.tx_p50 ?? "–"} | ${ms(m.lock_p99_median)} | ${ms(m.lock_max)} | ${ms(m.commit_max)} | ${mib(m.wal_used_max)} | ${ms(m.checkpoint_p99_max)} | ${m.ppc ?? "–"} | ${m.crit_s ?? "–"} | ${(m.findings?.[0]?.worst || "").replace(/\|/g, "/").slice(0, 70)} |`);
  }
  L.push("");
  fs.writeFileSync(join(OUT, "summary.md"), L.join("\n"));
}

// ---------------------------------------------------------------- main

async function main() {
  log(`overnight: ${OUT}, ${HOURS} h, ${MIN} min per scenario, scenarios ${SCENARIOS.join(",")}, --ckpt-timeout ${CKPT_TIMEOUT}, --pause-above ${PAUSE_ABOVE} for ${[...SINGLE_WRITER].join(",")}`);
  await run("make", ["sqlite", "loadable", "build/soak/soakd", "build/soak/verifier"], { logFile: join(OUT, "build.log") });
  for (let round = 1; Date.now() < DEADLINE; round++) {
    log(`round ${round}`);
    if (TESTS) await testJob(round, "test-core");
    if (TESTS && round === 1 && Date.now() < DEADLINE) await testJob(round, "sanitize");
    for (const sc of SCENARIOS) { if (Date.now() >= DEADLINE) break; await stressJob(round, sc); }
    for (const p of SOAKS) { if (Date.now() >= DEADLINE) break; await soakJob(round, p); }
  }
  log("overnight: done");
}
process.on("SIGINT", () => { log("overnight: interrupted"); writeSummary(); process.exit(130); });
main().catch((e) => { log("overnight: harness error " + e.stack); process.exit(2); });
