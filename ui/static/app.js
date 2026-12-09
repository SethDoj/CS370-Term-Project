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
function sensorHealth(s, generatedAt) {
  if (!s || !s.status) return { cls: "", text: "no reading yet", bad: false };
  const age = secondsBetween(s.at, generatedAt);
  if (["IO_ERR", "CRC_ERR", "OUT_OF_RANGE"].includes(s.status))
    return { cls: "bad", text: "degraded (" + s.status + ")", bad: true, age };
  if (age > SENSOR_STALE_S) return { cls: "stale", text: "stale", bad: false, age };
  return { cls: "ok", text: s.status === "PARTIAL" ? "partial" : "OK", bad: false, age };
}

function setBadge(name, h) {
  const b = $("b-" + name);
  b.className = "badge " + h.cls;
  b.textContent = h.text;
  $("t-" + name).textContent = isFinite(h.age) ? "last reading " + ago(h.age) : "";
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
  const wateredAgo = a.last_watered ? secondsBetween(a.last_watered, snap.generated_at) : NaN;
  $("last-watered").textContent = isFinite(wateredAgo) ? "Last watered " + ago(wateredAgo) : "";

  $("v-moisture").textContent = num(a.moisture_pct, 0, " %");
  $("v-days").textContent = num(a.days_until_dry, 1, "");
  $("v-temp").textContent = num(snap.climate && snap.climate.temp_c, 1, " °C");
  $("v-rh").textContent = num(snap.climate && snap.climate.rh_pct, 0, " %");
  $("v-vpd").textContent = num(a.vpd_kpa, 2, " kPa");

  const soil = sensorHealth(snap.soil, snap.generated_at);
  const climate = sensorHealth(snap.climate, snap.generated_at);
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

poll();
setInterval(poll, POLL_MS);
