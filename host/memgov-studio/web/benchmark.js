// The Studio recording view uses the same shell and styles as live control.
// Its local evidence adapter exposes GET only; opening it cannot run a workload.
(() => {
  if (document.documentElement.dataset.view !== "benchmark") return;
  const root = document.getElementById("root");
  root.innerHTML = `
    <header><h1>memgov studio · Benchmarks</h1><span class="pill" id="bm-link">Connecting</span>
      <span class="sub" id="bm-run"></span><span class="spacer"></span>
      <a href="/report.html">Full report</a><button id="bm-theme">Theme</button></header>
    <p class="sub">Read-only experiment recording. API validation, confirmed application and measured benefit are reported separately.</p>
    <div class="tiles" id="bm-totals"></div>
    <div class="card" id="bm-notices" hidden role="status"></div>
    <div class="controls"><label for="bm-job">Recorded run</label><select id="bm-job"></select>
      <button id="bm-follow">Follow active run</button><span class="sub" id="bm-phase"></span></div>
    <div class="grid2 even" style="margin-top:12px">
      <section class="card"><div class="card-head"><h2>Application private RAM</h2><span id="bm-private" class="sub"></span></div>
        <div id="bm-chart" class="chart"></div><div class="sub" id="bm-guest"></div></section>
      <section class="card"><h2>Work and control</h2><p id="bm-work"></p><p id="bm-control"></p>
        <div class="scroll"><table><thead><tr><th>Application</th><th>Completed</th><th>Service p99</th><th>Throughput</th></tr></thead><tbody id="bm-apps"></tbody></table></div>
        <p class="sub" id="bm-reason"></p></section>
    </div>
    <section class="card"><h2>Matched policy comparisons</h2><p class="sub" id="bm-verdict"></p>
      <div class="scroll"><table><thead><tr><th>Profile / policy</th><th>Private RAM mean</th><th>Range</th><th>Valid runs</th></tr></thead><tbody id="bm-comparison"></tbody></table></div>
      <p class="sub">Only matched, completed work with unchanged inputs and no control recovery is compared. Missing data is not zero.</p></section>
    <section class="card" style="margin-top:12px"><h2>Control events</h2><div class="scroll"><table><thead><tr><th>Time</th><th>Event</th><th>Detail</th></tr></thead><tbody id="bm-events"></tbody></table></div></section>`;
  const $ = id => document.getElementById("bm-" + id);
  const esc = value => String(value ?? "").replace(/[&<>"']/g, c => ({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;"}[c]));
  const finite = n => typeof n === "number" && Number.isFinite(n);
  const fmt = (n, digits = 0) => finite(n) ? n.toLocaleString(undefined, {maximumFractionDigits:digits}) : "—";
  const label = {rules:"Rules", solver:"Solver", hybrid:"Solver + AI advisor"};
  let selected = "", state, busy = false;

  function chart(points) {
    const valid = points.filter(p => finite(p.private_mib));
    if (!valid.length) { $("chart").innerHTML = '<p class="empty">Waiting for memory measurements</p>'; return; }
    const first = points[0].t_ns, span = Math.max(1e9, points.at(-1).t_ns - first);
    const max = Math.max(1, ...valid.map(p => p.private_mib)) * 1.1;
    const x = p => 52 + 620 * (p.t_ns - first) / span, y = p => 208 - 180 * p.private_mib / max;
    let previous, segment = [], segments = [];
    for (const p of points) {
      if (!finite(p.private_mib) || (previous && p.t_ns - previous.t_ns > 2e9)) {
        if (segment.length) segments.push(segment);
        segment = [];
      }
      if (finite(p.private_mib)) segment.push(`${x(p)},${y(p)}`);
      previous = p;
    }
    if (segment.length) segments.push(segment);
    $("chart").innerHTML = `<svg viewBox="0 0 700 240" width="100%" height="100%" role="img" aria-label="Application private memory in MiB over time">
      ${[0,1,2,3].map(i => `<line x1="52" x2="672" y1="${208-i*60}" y2="${208-i*60}" stroke="var(--grid)"/><text x="2" y="${212-i*60}" fill="var(--text-secondary)" font-size="11">${fmt(max*i/3,1)}</text>`).join("")}
      ${segments.map(s => `<polyline points="${s.join(" ")}" fill="none" stroke="var(--series-3)" stroke-width="2.5"/>`).join("")}
      <text x="52" y="232" fill="var(--text-secondary)" font-size="11">0 s</text><text x="620" y="232" fill="var(--text-secondary)" font-size="11">${fmt(span/1e9)} s</text></svg>`;
  }

  function render(s) {
    state = s;
    $("run").textContent = `${s.run} · ${s.apps} application configuration`;
    $("link").textContent = s.running ? (s.stale ? "Telemetry late" : "Live recording") : s.status;
    $("link").className = "pill" + (s.stale ? " fail" : "");
    const tile = (name, value, note) => `<div class="tile"><div class="label">${esc(name)}</div><div class="value">${esc(value)}</div><div class="note">${esc(note)}</div></div>`;
    $("totals").innerHTML = tile("Finished jobs", `${s.finished_jobs} / ${s.jobs.length}`, "Failures remain in the recording") +
      tile("Valid matched groups", `${s.complete_pairs} / ${s.expected_pairs}`, "Failed or recovered runs excluded") +
      tile("AI policies applied", fmt(s.totals.ai_confirmed), "Confirmed applications; benefit evaluated below") +
      tile("API requests", fmt(s.totals.api_requests), `${fmt(s.totals.tokens)} tokens · ${s.totals.unknown_usage} requests with unknown usage`);
    const notices = [...s.notices];
    if (s.stale) notices.push({job:s.selected, message:"New guest measurements are late; showing the last observation."});
    $("notices").hidden = !notices.length;
    $("notices").innerHTML = notices.map(n => `<p class="err">${esc(n.job)}: ${esc(n.message)}</p>`).join("");
    const options = s.jobs.map(j => `<option value="${esc(j.id)}">${esc(j.id)} · ${esc(j.status)}${j.rollbacks ? " · recovery" : ""}</option>`).join("");
    if ($("job").innerHTML !== options) $("job").innerHTML = options;
    $("job").value = s.selected;
    $("phase").textContent = `${s.phase}${s.running ? ` · sample age ${fmt(s.sample_age_s,1)} s` : " · saved measurements"}`;
    const last = s.points.at(-1);
    $("private").textContent = `${fmt(last?.private_mib,2)} MiB${s.apps === "multi" ? " · sum of all three applications" : ""}`;
    $("guest").textContent = `Whole guest: ${fmt(last?.guest_mib,1)} / ${fmt(last?.total_mib,1)} MiB in use`;
    chart(s.points);
    $("work").textContent = `Completed requests: ${fmt(s.completed_requests)} / ${fmt(s.configured_requests)}`;
    const stats = s.stats || {};
    $("control").textContent = `Policy: ${s.control?.mode || "not observed"} · solver confirmed ${stats.solver_confirmed || 0} · API validated ${stats.api_validated || 0} · AI applied ${stats.ai_confirmed || 0} · rollbacks ${stats.rollbacks || 0}`;
    const apps = s.apps === "multi" ? Object.entries(s.application_metrics) : [["memory_workload", {completed:s.completed_requests, latency_p99_us:s.p99_us, throughput_rps:s.throughput_rps}]];
    $("apps").innerHTML = apps.map(([name, m]) => `<tr><td>${esc(name)}</td><td>${fmt(m.completed ?? m.requests)}</td><td>${fmt(m.latency_p99_us ?? m.p99_us,1)} µs</td><td>${fmt(m.throughput_rps ?? (finite(m.rps_milli) ? m.rps_milli/1000 : null),1)} req/s</td></tr>`).join("");
    $("reason").textContent = `${s.reason || ""} · performance scope: ${s.health_scope === "whole_run" ? "whole run" : "recent report window"}`;
    $("verdict").textContent = s.verdict.replaceAll("_", " ");
    const groups = s.apps === "multi" ? s.groups.flatMap(g => g.modes.map(m => ({profile:g.profile, mode:m.mode, memory:m.memory}))) : s.groups.map(g => ({mode:g.mode, memory:g.metrics.private_mean_mib}));
    $("comparison").innerHTML = groups.map(g => `<tr><td>${esc(g.profile ? g.profile + " / " : "")}${esc(label[g.mode])}</td><td>${fmt(g.memory.mean,2)} MiB</td><td>${fmt(g.memory.min,2)}–${fmt(g.memory.max,2)}</td><td>${g.memory.n}</td></tr>`).join("");
    const start = s.events[0]?.host_monotonic_s || 0;
    $("events").innerHTML = [...s.events].reverse().map(e => `<tr><td>${fmt(e.host_monotonic_s-start,1)} s</td><td>${esc(e.event)}</td><td>${esc(e.reason || e.status || e.mode || "")}</td></tr>`).join("");
  }

  async function load() {
    if (busy) return;
    busy = true;
    try {
      const response = await fetch("/api/state" + (selected ? "?job=" + encodeURIComponent(selected) : ""), {cache:"no-store"});
      if (!response.ok) throw Error("recording unavailable");
      render(await response.json());
    } catch (_) { $("link").textContent = "Recording unavailable · retaining last observation"; }
    finally { busy = false; }
  }
  $("job").addEventListener("change", () => { selected = $("job").value; load(); });
  $("follow").addEventListener("click", () => { selected = ""; load(); });
  $("theme").addEventListener("click", () => {
    const current = document.documentElement.dataset.theme || (matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light");
    document.documentElement.dataset.theme = current === "dark" ? "light" : "dark";
  });
  const theme = new URLSearchParams(location.search).get("theme");
  if (theme === "light" || theme === "dark") document.documentElement.dataset.theme = theme;
  load(); setInterval(load, 1000);
})();
