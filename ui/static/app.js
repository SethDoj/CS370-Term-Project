// Orchid Sitter status page: polls /api/status and fills in the page.
// No libraries and nothing fetched from outside the device.
"use strict";

const POLL_MS = 10000;
const SENSOR_STALE_S = 180; // samplers report every 30-60 s; 3 min of silence = stale

const TITLES = {
  WATER_NOW: "Water now",
  OK: "No water needed",
  LEARNING: "Learning",
  NO_DATA: "No data yet",
};

const $ = (id) => document.getElementById(id);

function num(v, digits, unit) {
  return (typeof v === "number" && isFinite(v)) ? v.toFixed(digits) + unit : "–";
}

// A tile's number, with its unit set smaller so narrow tiles don't wrap.
function setTile(id, v, digits, unit) {
  const e = $(id);
  const text = num(v, digits, "");
  e.textContent = text;
  if (unit && text !== "–") {
    const u = document.createElement("span");
    u.className = "unit";
    u.textContent = " " + unit;
    e.appendChild(u);
  }
}

function ago(seconds) {
  if (seconds < 90) return Math.round(seconds) + " s ago";
  if (seconds < 90 * 60) return Math.round(seconds / 60) + " min ago";
  if (seconds < 36 * 3600) return Math.round(seconds / 3600) + " h ago";
  return Math.round(seconds / 86400) + " days ago";
}

// Seconds between two of the hub's UTC time strings (same clock, so the
// browser's own clock does not matter). NaN if either is missing.
function secondsBetween(older, newer) {
  return (Date.parse(newer) - Date.parse(older)) / 1000;
}

// One sensor's badge: ok, partial, degraded (bad status), stale or no reading.
// Age is measured on the hub's clock (reading -> snapshot) plus the snapshot's
// own age, so a hub that stopped writing makes its sensors stale, not fresh.
function sensorHealth(s, generatedAt, snapshotAge) {
  if (!s || !s.status) return { cls: "", text: "no reading yet", bad: false };
  const age = secondsBetween(s.at, generatedAt) + (snapshotAge || 0);
  if (["IO_ERR", "CRC_ERR", "OUT_OF_RANGE"].includes(s.status))
    return { cls: "bad", text: "degraded (" + s.status + ")", bad: true, age };
  if (age > SENSOR_STALE_S) return { cls: "stale", text: "stale", bad: false, age };
  return { cls: "ok", text: s.status === "PARTIAL" ? "partial" : "OK", bad: false, age };
}

function setBadge(name, h) {
  const b = $("b-" + name);
  b.className = "badge " + h.cls;
  b.textContent = h.text;
  // "report": for a degraded sensor the newest record is a failed read.
  $("t-" + name).textContent = isFinite(h.age) ? "last report " + ago(h.age) : "";
}

function hubBanner(snap) {
  if (snap.stale_why === "missing") return "The hub hasn't written a status yet. Is it running?";
  if (snap.stale_why === "old") return "The hub is not reporting. Last update " + ago(snap.snapshot_age_s) + ".";
  if (snap.stale_why) return "The hub's status file can't be read (" + snap.stale_why + ").";
  return "";
}

function render(snap) {
  const banner = hubBanner(snap);
  $("banner-hub").textContent = banner;
  $("banner-hub").hidden = !banner;
  document.body.classList.toggle("hub-stale", !!snap.hub_stale);
  $("updated").textContent = (snap.snapshot_age_s == null) ? "No data from the hub"
    : "Updated " + ago(snap.snapshot_age_s);
  if (!snap.analysis) return; // missing or malformed: keep the last good values, dimmed

  const a = snap.analysis;
  const state = TITLES[a.state] ? a.state : "NO_DATA";
  $("state-card").dataset.state = state;
  $("state-title").textContent = TITLES[state];
  $("state-reason").textContent = a.reason || "";
  const wateredAgo = a.last_watered
    ? secondsBetween(a.last_watered, snap.generated_at) + (snap.snapshot_age_s || 0) : NaN;
  $("last-watered").textContent = isFinite(wateredAgo) ? "Last watered " + ago(wateredAgo) : "";

  setTile("v-moisture", a.moisture_pct, 0, "%");
  setTile("v-days", a.days_until_dry, 1, "");
  setTile("v-temp", snap.climate && snap.climate.temp_c, 1, "°C");
  setTile("v-rh", snap.climate && snap.climate.rh_pct, 0, "%");
  setTile("v-vpd", a.vpd_kpa, 2, "kPa");

  const soil = sensorHealth(snap.soil, snap.generated_at, snap.snapshot_age_s);
  const climate = sensorHealth(snap.climate, snap.generated_at, snap.snapshot_age_s);
  setBadge("soil", soil);
  setBadge("climate", climate);
  $("banner-i2c").hidden = !(soil.bad && climate.bad);
}

async function poll() {
  try {
    const r = await fetch("/api/status", { cache: "no-store" });
    if (!r.ok) throw new Error("HTTP " + r.status);
    render(await r.json());
  } catch (e) {
    $("banner-hub").textContent = "Can't reach the Orchid Sitter (" + e.message + "). Retrying…";
    $("banner-hub").hidden = false;
    document.body.classList.add("hub-stale");
  }
}

// ---------------------------------------------------------------------------
// History: three single-series line charts on a shared time axis (one y-axis
// each; never a dual axis), a synced crosshair + readout, and a table view.

const HISTORY_POLL_MS = 5 * 60 * 1000;
const SVG_NS = "http://www.w3.org/2000/svg"; // XML namespace name, not a fetched URL
const CHART_H = 140;
const PAD = { l: 36, r: 10, t: 8, b: 22 };
const CHARTS = [
  { id: "c-moisture", key: "moisture_pct", name: "soil moisture", unit: " %", digits: 0, fixed: [0, 100], threshold: true },
  { id: "c-temp", key: "temp_c", name: "temperature", unit: " °C", digits: 1 },
  { id: "c-rh", key: "rh_pct", name: "humidity", unit: " %", digits: 0, fixed: [0, 100] },
];

let hist = null; // last /api/history response
let histHours = 24;
let hoverIndex = null;
const drawn = {}; // chart id -> { x, y, cross, dot } from the last render

const isNum = (v) => typeof v === "number" && isFinite(v);

function svgEl(name, attrs, parent) {
  const e = document.createElementNS(SVG_NS, name);
  for (const k in attrs) e.setAttribute(k, attrs[k]);
  if (parent) parent.appendChild(e);
  return e;
}

// Round tick values: at most ~4 intervals over [lo, hi].
function yTicks(lo, hi) {
  const span = hi - lo;
  const step = [1, 2, 5, 10, 20, 25, 50].find((s) => span / s <= 4) || 100;
  const out = [];
  for (let v = Math.ceil(lo / step) * step; v <= hi + 1e-9; v += step) out.push(v);
  return out;
}

function yDomain(c, vals) {
  if (c.fixed) return c.fixed;
  const v = vals.filter(isNum);
  if (!v.length) return [0, 30];
  const lo = Math.floor((Math.min(...v) - 1) / 5) * 5;
  const hi = Math.ceil((Math.max(...v) + 1) / 5) * 5;
  return [lo, hi];
}

// Local-time x ticks: every 6 h for a day, each midnight for a week. Labels
// are thinned (every 2nd, 3rd, ...) until they are at least minGap px apart.
function xTicks(t0, t1, hours, plotW, minGap) {
  const out = [];
  const d = new Date(t0 * 1000);
  if (hours <= 48) {
    d.setMinutes(0, 0, 0);
    if (d.getTime() < t0 * 1000) d.setHours(d.getHours() + 1);
    while (d.getHours() % 6 !== 0) d.setHours(d.getHours() + 1);
    for (; d.getTime() <= t1 * 1000; d.setHours(d.getHours() + 6))
      out.push({ t: d.getTime() / 1000, label: d.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" }) });
  } else {
    d.setHours(24, 0, 0, 0);
    for (; d.getTime() <= t1 * 1000; d.setDate(d.getDate() + 1))
      out.push({ t: d.getTime() / 1000, label: d.toLocaleDateString([], { weekday: "short", day: "numeric" }) });
  }
  const gap = out.length ? (plotW * (out.length > 1 ? out[1].t - out[0].t : t1 - t0)) / (t1 - t0) : plotW;
  const every = Math.max(1, Math.ceil(minGap / gap));
  return out.filter((_, i) => i % every === 0);
}

function bucketLabel(i) {
  const d = new Date(hist.t[i] * 1000);
  const time = d.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" });
  return hist.bucket_s >= 3600 ? d.toLocaleDateString([], { weekday: "short", day: "numeric" }) + " " + time : time;
}

function drawChart(c) {
  const box = $(c.id);
  const W = Math.max(280, box.clientWidth || 600);
  const vals = hist[c.key] || [];
  const n = hist.t.length;
  const t0 = hist.t[0], t1 = hist.t[n - 1] + hist.bucket_s;
  const [lo, hi] = yDomain(c, vals);
  const x = (t) => PAD.l + ((t - t0) / (t1 - t0)) * (W - PAD.l - PAD.r);
  const xi = (i) => x(hist.t[i] + hist.bucket_s / 2); // a bucket sits at its middle
  const y = (v) => PAD.t + (1 - (v - lo) / (hi - lo)) * (CHART_H - PAD.t - PAD.b);

  const svg = svgEl("svg", { viewBox: `0 0 ${W} ${CHART_H}`, tabindex: "0", role: "group",
    "aria-label": c.name + " chart; use the left and right arrow keys to read values" });

  for (const v of yTicks(lo, hi)) {
    svgEl("line", { class: v === lo ? "baseline" : "grid", x1: PAD.l, x2: W - PAD.r, y1: y(v), y2: y(v) }, svg);
    svgEl("text", { class: "tick", x: PAD.l - 6, y: y(v) + 4, "text-anchor": "end" }, svg).textContent = v;
  }
  for (const tk of xTicks(t0, t1, hist.hours, W - PAD.l - PAD.r, 56)) {
    const tx = x(tk.t);
    if (tx < PAD.l + 18 || tx > W - PAD.r - 18) continue; // would hit the y labels or the edge
    svgEl("text", { class: "tick", x: tx, y: CHART_H - 6, "text-anchor": "middle" }, svg).textContent = tk.label;
  }

  if (c.threshold && isNum(hist.water_at_pct)) {
    const ty = y(hist.water_at_pct);
    svgEl("line", { class: "threshold", x1: PAD.l, x2: W - PAD.r, y1: ty, y2: ty }, svg);
    svgEl("text", { class: "threshold-label", x: W - PAD.r, y: ty - 5, "text-anchor": "end" }, svg)
      .textContent = "water at " + hist.water_at_pct + " %";
  }

  // The line breaks at empty buckets; an isolated bucket is drawn as a dot.
  let seg = [];
  const flush = () => {
    if (seg.length === 1) svgEl("circle", { class: "point", cx: xi(seg[0]), cy: y(vals[seg[0]]), r: 4 }, svg);
    else if (seg.length > 1)
      svgEl("path", { class: "line", d: seg.map((i, k) => (k ? "L" : "M") + xi(i).toFixed(1) + "," + y(vals[i]).toFixed(1)).join("") }, svg);
    seg = [];
  };
  for (let i = 0; i < n; i++) {
    if (isNum(vals[i])) seg.push(i);
    else flush();
  }
  flush();

  if (!vals.some(isNum)) {
    const msg = c.key === "moisture_pct" && !hist.soil_v.some(isNum) ? "No soil readings in this period"
      : c.key === "moisture_pct" ? "No calibration from the hub yet" : "No readings in this period";
    svgEl("text", { class: "empty", x: (PAD.l + W - PAD.r) / 2, y: CHART_H / 2, "text-anchor": "middle" }, svg).textContent = msg;
  }

  const cross = svgEl("line", { class: "cross", y1: PAD.t, y2: CHART_H - PAD.b, visibility: "hidden" }, svg);
  const dot = svgEl("circle", { class: "point", r: 4, visibility: "hidden" }, svg);
  // Hit area: the whole plot, so the reader aims at a time, not at a 2 px line.
  const hit = svgEl("rect", { class: "hit", x: PAD.l, y: 0, width: W - PAD.l - PAD.r, height: CHART_H }, svg);
  const indexAt = (clientX) => {
    const r = svg.getBoundingClientRect();
    const px = ((clientX - r.left) / r.width) * W;
    const i = Math.round(((px - PAD.l) / (W - PAD.l - PAD.r)) * n - 0.5);
    return Math.max(0, Math.min(n - 1, i));
  };
  hit.addEventListener("pointermove", (e) => setHover(indexAt(e.clientX)));
  hit.addEventListener("pointerdown", (e) => setHover(indexAt(e.clientX)));
  // A finger lifting fires pointerleave; keep a tapped reading on screen.
  svg.addEventListener("pointerleave", (e) => { if (e.pointerType !== "touch") setHover(null); });
  svg.addEventListener("blur", () => setHover(null));
  svg.addEventListener("focus", () => setHover(hoverIndex == null ? lastIndex() : hoverIndex));
  svg.addEventListener("keydown", (e) => {
    if (e.key !== "ArrowLeft" && e.key !== "ArrowRight") return;
    e.preventDefault();
    const i = hoverIndex == null ? lastIndex() : hoverIndex + (e.key === "ArrowLeft" ? -1 : 1);
    setHover(Math.max(0, Math.min(n - 1, i)));
  });

  box.replaceChildren(svg);
  drawn[c.id] = { xi, y, cross, dot, vals };
}

// Newest bucket with any reading (where keyboard reading starts).
function lastIndex() {
  for (let i = hist.t.length - 1; i >= 0; i--)
    if (CHARTS.some((c) => isNum(hist[c.key][i]))) return i;
  return hist.t.length - 1;
}

function setHover(i) {
  hoverIndex = i;
  for (const c of CHARTS) {
    const d = drawn[c.id];
    if (!d) continue;
    const show = i != null;
    d.cross.setAttribute("visibility", show ? "visible" : "hidden");
    d.dot.setAttribute("visibility", show && isNum(d.vals[i]) ? "visible" : "hidden");
    if (!show) continue;
    d.cross.setAttribute("x1", d.xi(i));
    d.cross.setAttribute("x2", d.xi(i));
    if (isNum(d.vals[i])) {
      d.dot.setAttribute("cx", d.xi(i));
      d.dot.setAttribute("cy", d.y(d.vals[i]));
    }
  }
  renderReadout(i);
}

// One readout for every series at the hovered time; values lead, names follow.
function renderReadout(i) {
  const out = $("readout");
  if (i == null || !hist) {
    out.textContent = "Hover, tap or use the arrow keys on a chart to read values.";
    return;
  }
  out.replaceChildren();
  const add = (text, tag) => {
    const e = document.createElement(tag || "span");
    e.textContent = text;
    out.appendChild(e);
    return e;
  };
  add(bucketLabel(i), "strong");
  for (const c of CHARTS) {
    add("·").className = "sep";
    add(num(hist[c.key][i], c.digits, c.unit), "strong");
    add(" " + c.name);
  }
}

function renderTable() {
  const body = $("h-table");
  body.replaceChildren();
  for (let i = hist.t.length - 1; i >= 0; i--) {
    const cells = [hist.moisture_pct[i], hist.temp_c[i], hist.rh_pct[i], hist.vpd_kpa[i]];
    if (!cells.some(isNum)) continue;
    const tr = document.createElement("tr");
    const th = document.createElement("th");
    th.scope = "row";
    th.textContent = bucketLabel(i);
    tr.appendChild(th);
    [[cells[0], 0], [cells[1], 1], [cells[2], 0], [cells[3], 2]].forEach(([v, dg]) => {
      const td = document.createElement("td");
      td.textContent = num(v, dg, "");
      tr.appendChild(td);
    });
    body.appendChild(tr);
  }
  if (!body.children.length) {
    const tr = document.createElement("tr");
    const td = document.createElement("td");
    td.colSpan = 5;
    td.textContent = "No readings in this period.";
    tr.appendChild(td);
    body.appendChild(tr);
  }
}

function renderHistory() {
  if (!hist) return;
  for (const c of CHARTS) drawChart(c);
  if (hoverIndex != null && hoverIndex >= hist.t.length) hoverIndex = null;
  setHover(hoverIndex);
  renderTable();
}

async function pollHistory() {
  const want = histHours;
  $("history").classList.add("loading"); // keep the old frame, dimmed, while loading
  try {
    const r = await fetch("/api/history?hours=" + want, { cache: "no-store" });
    if (!r.ok) throw new Error("HTTP " + r.status);
    const h = await r.json();
    if (want !== histHours) return; // the range changed while this was in flight
    if (!hist || hist.hours !== h.hours) hoverIndex = null;
    hist = h;
    renderHistory();
  } catch (e) {
    $("readout").textContent = "History unavailable (" + e.message + "). Retrying in 5 min.";
  } finally {
    if (want === histHours) $("history").classList.remove("loading");
  }
}

for (const b of document.querySelectorAll(".range button")) {
  b.addEventListener("click", () => {
    histHours = Number(b.dataset.hours);
    for (const o of document.querySelectorAll(".range button"))
      o.setAttribute("aria-pressed", String(o === b));
    pollHistory();
  });
}

let resizeQueued = false;
window.addEventListener("resize", () => {
  if (resizeQueued) return;
  resizeQueued = true;
  requestAnimationFrame(() => {
    resizeQueued = false;
    renderHistory();
  });
});

poll();
setInterval(poll, POLL_MS);
pollHistory();
setInterval(pollHistory, HISTORY_POLL_MS);
