import React, { useEffect, useMemo, useState } from "react";
import { api, request } from "./api.js";
import { Icon, Badge, Stat, Empty, download } from "./ui.jsx";
import { MideaBrand } from "./MideaBrand.jsx";
import { PowerMeters } from "./PowerMeters.jsx";
import { PairingWizard } from "./PairingWizard.jsx";
import { AccessForm } from "./AccessForm.jsx";
import { WebsitePanel, websiteWords } from "./Website.jsx";

// Adaptive-LoRa wire v7 Gateway console (heltec_v3_adaptive builds).
// Every value comes from /api/status or /api/records of this gateway. Capture
// times are the Client's own UTC timestamps shown in WIB. Reception times are
// gateway uptime ages; the browser clock only estimates a wall time for them.

const words = {
  en: {
    overview: "Overview",
    clients: "Connected clients",
    data: "Received data",
    flow: "Flow meters",
    power: "Power meters",
    energyLive: "Cumulative energy (live)",
    lastCheckpoint: "Last checkpoint",
    sinceCheckpoint: "Since last checkpoint",
    noPower: "No power-meter record has been received yet.",
    checkpoints: "Checkpoints received",
    airtimeFirstBoot: "First boot wait",
    airtimeFallback: "Airtime history unavailable. Waiting for the regional duty window to clear",
    airtimeRestored: "Saved airtime wait resumed from flash",
    waiveConfirm: (min) =>
      `I confirm that this gateway radio has not transmitted during the last ${min} minutes (for example, it was switched off or not yet provisioned).`,
    waiveButton: "Skip wait",
    waiveSent: "Waiver sent; the radio worker applies it within one second.",
    waiveNote: "Operator attestation. The duty limit still applies to every frame after this point.",
    resetWarn: "The gateway restarted",
    resets: "Reset reason / boots since power-on",
    outboxOffline: "Durable outbox offline: durable records are refused and stay on the Client. First save a copy of the Gateway flash, then restart the Gateway. An erase deletes the stored records. Erase only a new board or as the last step in the manual",
    provisioning: "Provisioning",
    website: "Website",
    freePosition: "Free (not paired)",
    advancedProvisioning: "Advanced · paste Gateway CSV",
    diagnostics: "Diagnostics",
    eyebrow: "ADAPTIVE-LORA GATEWAY",
    subtitle:
      "Authenticated wire-v7 Gateway for Energy Station Clients. A Client is listed as connected only after this gateway authenticated one of its packets. Capture times come from the Client clock; reception times are gateway ages.",
    registered: "Registered clients",
    connected: "Connected now",
    durable: "Durable records",
    pending: "Not yet exported",
    scheduler: "Scheduler",
    state: "Radio state",
    position: "Position",
    client: "Client",
    status: "Status",
    lastContact: "Last authenticated contact",
    signal: "RSSI / SNR",
    sf: "DATA SF",
    lastData: "Last application data",
    heartbeat: "Heartbeat",
    hbNoSource: "no meter configured",
    hbMeterOnline: "meter online, no reading sent yet",
    hbMeterOffline: "meter not answering",
    hbNoClock: "clock not set",
    latest: "Latest value",
    counts: "Accepted / refused / duplicates",
    online: "Connected",
    stale: "Stale",
    never: "Never heard",
    ago: "ago",
    approx: "≈ browser clock",
    captured: "Captured",
    received: "Received",
    kind: "Record",
    value: "Value",
    seq: "Seq",
    checkpoint: "Power checkpoint",
    telemetry: "Live power",
    gas: "Gas hourly",
    energy: "Energy",
    current: "Current",
    noCurrent: "current not reported",
    standardFlow: "Standard flow",
    totalizer: "Totalizer",
    actualFlow: "Actual flow",
    pressure: "Pressure",
    temperature: "Temperature",
    hourly: "Hourly capture",
    overScale: "Above gauge scale",
    standardConditions: "Standard conditions · from the hourly LoRa record",
    gaugeMax: "Gauge maximum (Nm³/h)",
    noGas: "No gas hourly record has been received yet.",
    noData: "No durable record has been received yet.",
    loadMore: "Load newer records",
    exportCsv: "Download CSV",
    release: "Mark downloaded records as exported",
    unread: "The Gateway could not read these records. They stay stored and are not in the CSV. Load again:",
    releaseHelp:
      "Download the CSV first. Only records in the last downloaded CSV are released, up to the first record that could not be read. Exported records may be overwritten when the outbox is full. Records that were never exported are kept and new durable records are refused (the Client keeps them) until you export.",
    provisionTitle: "Install Gateway credentials",
    provisionHelp:
      "Paste the gateway-<id>.csv produced by upstream tools/secure_provision.py with the same profile as the Clients (schema 3 role record, AL08 profile-bound credential, 32-byte payload ceiling). The file is verified by SecureLink before it is written to the alora_nvs partition with readback. The key is not shown again.",
    install: "Verify and save",
    reboot: "Reboot gateway",
    rebootRequired: "New credentials are saved. Reboot to activate them.",
    noCredentials: "No valid Gateway credentials: the radio stays off.",
    rxSilent: "No packet completions or RX integrity errors since startup. Check the Client's Serial log for Beacon reception.",
    rxCorrupt: "The radio reports CRC, header, or length errors. No packet completed successfully.",
    rxRejected: "Packets reached the radio, but none passed authentication. See Diagnostics for envelope and pre-authentication drops.",
    rxNoData: "The Gateway authenticated traffic, but no Client DATA has reached the application.",
    sessionMissing: "No previous Gateway session counter was found at startup. If reusing credentials after erasing flash, restore the previous Gateway session floor. Check the Client's Serial log for stale or off-lattice Beacons.",
    link: "Link pipeline",
    storage: "Durable outbox",
    resources: "Resources",
    logs: "Download event log",
    lock: "Lock",
    radioConfig: "RF profile",
  },
  id: {
    overview: "Ringkasan",
    clients: "Client terhubung",
    data: "Data diterima",
    flow: "Flow meter",
    power: "Power meter",
    energyLive: "Energi kumulatif (live)",
    lastCheckpoint: "Checkpoint terakhir",
    sinceCheckpoint: "Sejak checkpoint terakhir",
    noPower: "Belum ada record power meter yang diterima.",
    checkpoints: "Checkpoint diterima",
    airtimeFirstBoot: "Waktu tunggu boot pertama",
    airtimeFallback: "Riwayat airtime tidak tersedia. Menunggu periode batas duty regional berakhir",
    airtimeRestored: "Sisa waktu tunggu airtime dilanjutkan dari flash",
    waiveConfirm: (min) =>
      `Saya menyatakan radio gateway ini tidak memancar selama ${min} menit terakhir (misalnya perangkat mati atau belum diprovisioning).`,
    waiveButton: "Lewati tunggu",
    waiveSent: "Waiver terkirim; radio worker menerapkannya dalam satu detik.",
    waiveNote: "Pernyataan operator. Batas duty tetap berlaku untuk setiap frame setelah ini.",
    resetWarn: "Gateway mengalami restart",
    resets: "Penyebab reset / jumlah boot sejak dinyalakan",
    outboxOffline: "Outbox durable offline: record durable ditolak dan tetap tersimpan di Client. Simpan dahulu salinan flash Gateway, lalu mulai ulang Gateway. Erase flash menghapus record yang tersimpan. Lakukan erase hanya pada board baru atau sebagai langkah terakhir dalam manual",
    provisioning: "Provisioning",
    website: "Situs web",
    freePosition: "Kosong (belum dipasangkan)",
    advancedProvisioning: "Lanjutan · tempel CSV Gateway",
    diagnostics: "Diagnostik",
    eyebrow: "GATEWAY ADAPTIVE-LORA",
    subtitle:
      "Gateway wire-v7 terautentikasi untuk Client Energy Station. Client dianggap terhubung hanya setelah gateway ini mengautentikasi salah satu paketnya. Waktu capture berasal dari jam Client; waktu terima adalah umur menurut gateway.",
    registered: "Client terdaftar",
    connected: "Terhubung sekarang",
    durable: "Record durable",
    pending: "Belum diekspor",
    scheduler: "Scheduler",
    state: "Status radio",
    position: "Posisi",
    client: "Client",
    status: "Status",
    lastContact: "Kontak terautentikasi terakhir",
    signal: "RSSI / SNR",
    sf: "SF DATA",
    lastData: "Data aplikasi terakhir",
    heartbeat: "Heartbeat",
    hbNoSource: "meter belum dikonfigurasi",
    hbMeterOnline: "meter online, belum ada pembacaan terkirim",
    hbMeterOffline: "meter tidak merespons",
    hbNoClock: "jam belum diset",
    latest: "Nilai terakhir",
    counts: "Diterima / ditolak / duplikat",
    online: "Terhubung",
    stale: "Kedaluwarsa",
    never: "Belum pernah terdengar",
    ago: "lalu",
    approx: "≈ jam browser",
    captured: "Capture",
    received: "Diterima",
    kind: "Record",
    value: "Nilai",
    seq: "Seq",
    checkpoint: "Checkpoint daya",
    telemetry: "Daya live",
    gas: "Gas per jam",
    energy: "Energi",
    current: "Arus",
    noCurrent: "arus tidak dilaporkan",
    standardFlow: "Aliran standar",
    totalizer: "Totalizer",
    actualFlow: "Aliran aktual",
    pressure: "Tekanan",
    temperature: "Suhu",
    hourly: "Capture per jam",
    overScale: "Di atas skala gauge",
    standardConditions: "Kondisi standar · dari record LoRa per jam",
    gaugeMax: "Batas atas gauge (Nm³/h)",
    noGas: "Belum ada record gas per jam yang diterima.",
    noData: "Belum ada record durable yang diterima.",
    loadMore: "Muat record terbaru",
    exportCsv: "Unduh CSV",
    release: "Tandai record yang diunduh sebagai terekspor",
    unread: "Gateway gagal membaca record berikut. Record tetap tersimpan dan tidak ada dalam CSV. Muat ulang:",
    releaseHelp:
      "Unduh CSV dahulu. Hanya record dalam CSV terakhir yang diunduh yang dilepas, sampai sebelum record pertama yang gagal dibaca. Record yang sudah diekspor boleh ditimpa ketika outbox penuh. Record yang belum diekspor tetap disimpan dan record durable baru ditolak (Client tetap menyimpannya) sampai Anda mengekspor.",
    provisionTitle: "Pasang kredensial Gateway",
    provisionHelp:
      "Tempel gateway-<id>.csv hasil tools/secure_provision.py upstream dengan profil yang sama dengan Client (role record schema 3, kredensial AL08 terikat profil, payload ceiling 32 byte). File diverifikasi oleh SecureLink sebelum ditulis ke partisi alora_nvs dengan readback. Kunci tidak ditampilkan lagi.",
    install: "Verifikasi dan simpan",
    reboot: "Reboot gateway",
    rebootRequired: "Kredensial baru tersimpan. Reboot untuk mengaktifkan.",
    noCredentials: "Kredensial Gateway tidak valid: radio tetap mati.",
    rxSilent: "Sejak menyala, radio belum menerima paket lengkap atau melaporkan paket rusak. Periksa penerimaan Beacon di log Serial Client.",
    rxCorrupt: "Radio melaporkan galat CRC, header, atau panjang paket. Belum ada paket yang diterima lengkap.",
    rxRejected: "Radio menerima paket, tetapi belum ada yang lolos autentikasi. Lihat jumlah paket yang ditolak di Diagnostik.",
    rxNoData: "Gateway sudah mengautentikasi paket, tetapi belum ada DATA Client yang sampai ke aplikasi.",
    sessionMissing: "Penghitung sesi Gateway sebelumnya tidak ditemukan saat startup. Jika memakai ulang kredensial setelah menghapus flash, pulihkan batas bawah sesi terakhir. Periksa log Serial Client untuk Beacon yang ditolak karena sesi lama atau di luar jadwal.",
    link: "Alur link",
    storage: "Outbox durable",
    resources: "Sumber daya",
    logs: "Unduh log kejadian",
    lock: "Kunci",
    radioConfig: "Profil RF",
  },
};

const WIB = 7 * 3600;
export function wib(seconds) {
  if (!Number.isFinite(seconds) || seconds <= 0) return "—";
  return new Date((seconds + WIB) * 1000).toISOString().slice(0, 19).replace("T", " ") + " WIB";
}
export function ageText(ms, w) {
  if (ms == null || !Number.isFinite(ms)) return "—";
  const s = Math.floor(ms / 1000);
  const text = s < 60 ? `${s}s` : s < 3600 ? `${Math.floor(s / 60)}m ${s % 60}s` : `${Math.floor(s / 3600)}h ${Math.floor((s % 3600) / 60)}m`;
  return `${text} ${w.ago}`;
}
function browserTime(ms) {
  if (ms == null) return "";
  return new Date(Date.now() - ms).toLocaleTimeString();
}
// Remaining duty wait, plus the operator attestation that skips it. Offered
// only before the first frame of this boot; the radio worker re-checks that.
function AirtimeWait({ airtime, w, busy, command }) {
  const [sure, setSure] = useState(false);
  const title =
    airtime.ledgerReason === "missing" ? w.airtimeFirstBoot
    : airtime.ledgerReason === "restored" ? w.airtimeRestored
    : w.airtimeFallback;
  const canWaive = !airtime.waived && (airtime.transmissions ?? 0) === 0;
  return (
    <div className="alert airtime-wait" role="status">
      <b>{title}</b> <span className="mono">{clock(airtime.bootChargeClearsInMs)}</span>
      {canWaive && (
        <div className="airtime-waive">
          <label>
            <input type="checkbox" checked={sure} onChange={(e) => setSure(e.target.checked)} />{" "}
            {w.waiveConfirm(Math.round((airtime.windowS || 3600) / 60))}
          </label>
          <button
            disabled={!sure || busy}
            onClick={async () => {
              if (await command({ type: "waive_airtime", attestation: "SILENT_ONE_WINDOW" }, w.waiveSent)) setSure(false);
            }}
          >
            {w.waiveButton}
          </button>
          <small>{w.waiveNote}</small>
        </div>
      )}
    </div>
  );
}

export function clock(ms) {
  if (!Number.isFinite(ms) || ms <= 0) return "0:00";
  const s = Math.ceil(ms / 1000);
  const h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60), r = s % 60;
  return (h ? `${h}:${String(m).padStart(2, "0")}` : `${m}`) + `:${String(r).padStart(2, "0")}`;
}
const fmt = (v, digits = 3) =>
  v == null || !Number.isFinite(v) ? "—" : Math.abs(v) >= 1e7 ? v.toExponential(2) : v.toLocaleString(undefined, { minimumFractionDigits: digits, maximumFractionDigits: digits });

// Connected = authenticated contact within three scheduling cycles of the
// registry (15 s lattice, at most eight positions per group). An idle Client
// sends a status heartbeat every 2 min, so the window is never under 5 min.
export function connection(client, population) {
  if (!client.contact) return "never";
  const cycleMs = 15000 * Math.max(1, Math.ceil((population || 1) / 8));
  return client.contactAgeMs <= Math.max(300000, 3 * cycleMs) ? "online" : "stale";
}

function latestText(c, w) {
  if (c.gas && (!c.checkpoint || c.gas.ageMs <= c.checkpoint.ageMs))
    return `${w.gas}: ${fmt(c.gas.standardNm3h, 2)} Nm³/h · ${fmt(c.gas.totalNm3, 2)} Nm³`;
  if (c.telemetry && (!c.checkpoint || c.telemetry.ageMs <= c.checkpoint.ageMs))
    return `${w.telemetry}: ${fmt(c.telemetry.energyKwh)} kWh`;
  if (c.checkpoint) return `${w.checkpoint}: ${fmt(c.checkpoint.energyKwh)} kWh`;
  if (c.status) return heartbeatText(c.status, w);
  return "—";
}

// A heartbeat says the station is synchronised; it never carries a reading.
function heartbeatText(s, w) {
  const parts = [
    s.source === "none" ? w.hbNoSource : s.meterOnline ? w.hbMeterOnline : w.hbMeterOffline,
    s.clockValid ? null : w.hbNoClock,
  ].filter(Boolean);
  return `${w.heartbeat}: ${parts.join(" · ")}`;
}

// Same geometry as the Energy Station Client FlowOverview gauge.
const sweep = 240;
const point = (index, radius) => {
  const angle = ((index * sweep - sweep / 2) * Math.PI) / 180;
  return [180 + radius * Math.sin(angle), 148 - radius * Math.cos(angle)];
};
const arc = `M ${point(0, 122).join(" ")} A 122 122 0 1 1 ${point(1, 122).join(" ")}`;

export function FlowGauge({ client, w, defaultMax }) {
  const storageKey = `gauge-max-${client.id}`;
  const [scale, setScale] = useState(() => {
    try {
      const saved = Number(localStorage.getItem(storageKey));
      return saved > 0 ? saved : defaultMax;
    } catch {
      return defaultMax;
    }
  });
  const gas = client.gas;
  const flow = gas?.standardNm3h;
  const valid = Number.isFinite(flow);
  const fraction = valid ? Math.max(0, Math.min(1, flow / scale)) : 0;
  const update = (value) => {
    const next = Number(value);
    if (!(next > 0)) return;
    setScale(next);
    try {
      localStorage.setItem(storageKey, String(next));
    } catch {
      /* per-viewer convenience only */
    }
  };
  return (
    <div className="flow-dashboard">
      <section className="flow-gauge" aria-label={`${w.standardFlow} · ${w.client} ${client.id}`}>
        <header>
          <h2>
            {w.standardFlow} · {w.client} {client.id}
          </h2>
          <span className="mono">Nm³/h</span>
        </header>
        <svg viewBox="0 0 360 218" aria-hidden="true">
          <path d={arc} className="meter-dial-track" pathLength="100" />
          <path d={arc} className="flow-level" pathLength="100" strokeDasharray={`${fraction * 100} 100`} />
          {Array.from({ length: 13 }, (_, i) => {
            const [x1, y1] = point(i / 12, i % 3 ? 101 : 96);
            const [x2, y2] = point(i / 12, 109);
            return <line key={i} x1={x1} y1={y1} x2={x2} y2={y2} className={i % 3 ? "" : "major"} />;
          })}
          <text x="61" y="214" textAnchor="middle">0</text>
          <text x="299" y="214" textAnchor="middle">{fmt(scale, 0)}</text>
          <g className="flow-needle" visibility={valid ? "visible" : "hidden"} style={{ transform: `rotate(${fraction * sweep - sweep / 2}deg)` }}>
            <path d="M 176 155 L 180 46 L 184 155 Z" />
          </g>
          <circle cx="180" cy="148" r="8" />
        </svg>
        <div className="flow-readout">
          <output>{fmt(flow, 2)}</output>
          <span>Nm³/h</span>
        </div>
        <p className="flow-caption">{valid && flow > scale ? w.overScale : w.standardConditions}</p>
      </section>
      <section className="panel flow-process">
        <h2>
          {w.hourly} {gas ? wib(gas.hourStart).slice(0, 16) : "—"}
        </h2>
        <dl>
          {[
            [w.totalizer, gas?.totalNm3, "Nm³"],
            [w.actualFlow, gas?.actualM3h, "m³/h"],
            [w.pressure, gas?.pressureKpa, "kPa"],
            [w.temperature, gas?.temperatureC, "°C"],
          ].map(([label, value, unit]) => (
            <div key={label}>
              <dt>{label}</dt>
              <dd>
                {fmt(value, 2)} <small>{unit}</small>
              </dd>
            </div>
          ))}
        </dl>
        <p className="muted small">
          {w.captured}: {gas ? wib(gas.captured) : "—"} · {w.received}: {gas ? ageText(gas.ageMs, w) : "—"}
        </p>
        <label className="field">
          <span>{w.gaugeMax}</span>
          <input type="number" min="1" step="1" value={scale} onChange={(e) => update(e.target.value)} />
        </label>
      </section>
    </div>
  );
}

function recordValue(r, w) {
  if (r.kind === "gas_hourly") return `${fmt(r.standardNm3h, 2)} Nm³/h · ${fmt(r.totalNm3, 2)} Nm³ · ${fmt(r.pressureKpa, 2)} kPa · ${fmt(r.temperatureC, 2)} °C`;
  if (r.kind === "power_checkpoint") return `${fmt(r.energyKwh)} kWh · ${r.profileName || "profile " + r.profile}`;
  return r.kind;
}
function recordsCsv(records) {
  const head = "sequence,client,kind,day,index,captured_utc,started_utc,value,unit,total_nm3,actual_m3h,pressure_kpa,temperature_c,standard_nm3h,profile,gateway_session,gateway_uptime_s,bytes_hex";
  const iso = (s) => (s ? new Date(s * 1000).toISOString() : "");
  const n = (v) => (v == null ? "" : v);
  const rows = records.map((r) =>
    [r.sequence, r.client, r.kind, r.day, r.index, iso(r.captured), iso(r.started),
      r.kind === "gas_hourly" ? n(r.standardNm3h) : n(r.energyKwh), r.kind === "gas_hourly" ? "Nm3/h" : "kWh",
      n(r.totalNm3), n(r.actualM3h), n(r.pressureKpa), n(r.temperatureC), n(r.standardNm3h), n(r.profileKey),
      r.session, r.uptimeS, r.bytes].join(","),
  );
  return [head, ...rows].join("\n") + "\n";
}

// The last sequence of a CSV that may be released. It ends before the first
// record that could not be read, because the CSV does not contain it.
function releasable(records, unread) {
  const end = unread.length ? unread[0] : Infinity;
  return records.reduce((last, r) => (r.sequence < end ? Math.max(last, r.sequence) : last), 0);
}

export function AdaptiveConsole({ view, token, lang, setLang, onLock, onError }) {
  const w = words[lang] || words.en;
  const siteWords = websiteWords(lang);
  const [page, setPage] = useState("overview");
  const [records, setRecords] = useState([]);
  const [unread, setUnread] = useState([]);
  const [exported, setExported] = useState(0);
  const [recordInfo, setRecordInfo] = useState(null);
  const [csv, setCsv] = useState("");
  const [notice, setNotice] = useState("");
  const [busy, setBusy] = useState(false);
  const [inventory, setInventory] = useState(null);
  const clients = view.clients || [];
  const population = view.config?.population || 0;
  const connected = clients.filter((c) => connection(c, population) === "online");
  const gasClients = clients.filter((c) => c.gas);
  const generation = inventory?.generation?.toString(16).padStart(8, "0");
  const positions = generation === view.config?.generation ? inventory?.positions : undefined;

  async function loadPairing() {
    try {
      const data = await api(token, "/api/pairing");
      if (Array.isArray(data.profiles)) setInventory(data);
    } catch (e) {
      if (page === "provisioning") onError(e.message);
    }
  }

  useEffect(() => {
    if (["provisioning", "clients", "overview"].includes(page)) loadPairing();
  }, [page, token, view.config?.generation, view.rebootRequired]);

  async function loadRecords(reset = false, retryUnread = false) {
    try {
      // Continue behind the last loaded record, or read again from the first gap.
      const gap = !reset && retryUnread && unread.length ? unread[0] : 0;
      let all = reset ? [] : gap ? records.filter((r) => r.sequence < gap) : records;
      const missing = reset || gap ? [] : [...unread];
      let after = gap ? gap - 1 : Math.max(0, all.length ? all[all.length - 1].sequence : 0, ...missing);
      for (let i = 0; i < (gap ? 128 : 64); i++) {
        const page = await api(token, `/api/records?after=${after}`);
        setRecordInfo(page);
        if (!page.records.length) break;
        all = all.concat(page.records.filter((r) => !r.unread));
        missing.push(...page.records.filter((r) => r.unread).map((r) => r.sequence));
        after = page.records[page.records.length - 1].sequence;
        if (page.records.length < 16) break;
      }
      setRecords(all.slice(-2048));
      setUnread(missing);
    } catch (e) {
      onError(e.message);
    }
  }
  useEffect(() => {
    if (page === "data" || page === "power") loadRecords(true);
  }, [page]);
  useEffect(() => {
    if ((page === "data" || page === "power") && recordInfo && view.storage?.lastSequence > recordInfo.lastSequence) loadRecords(false);
  }, [view.storage?.lastSequence]);

  function exportCsv() {
    download(recordsCsv(records), "gateway-records.csv", "text/csv");
    setExported(releasable(records, unread));
  }

  async function command(body, message) {
    setBusy(true);
    try {
      await api(token, "/api/command", body);
      setNotice(message);
      return true;
    } catch (e) {
      onError(e.message);
      return false;
    } finally {
      setBusy(false);
    }
  }
  const tabs = [
    ["overview", "grid"],
    ["clients", "node"],
    ["data", "archive"],
    ["power", "diag"],
    ["flow", "signal"],
    ["website", "signal"],
    ["provisioning", "radio"],
    ["diagnostics", "diag"],
  ];
  const good = view.state === "ONLINE";
  const stats = useMemo(
    () => [
      [w.registered, String(population).padStart(2, "0"), "/ 128", `${w.scheduler}: ${view.scheduler}`],
      [w.connected, String(connected.length).padStart(2, "0"), `/ ${population}`, view.state],
      [w.durable, view.storage?.stored ?? 0, `/ ${view.storage?.capacity ?? 0}`, `${w.pending}: ${view.storage?.unconsumed ?? 0}`],
      [w.radioConfig, ((view.config?.frequencyKhz || 0) / 1000).toFixed(3), "MHz", `${view.config?.txPowerDbm ?? "—"} dBm · ${view.config?.region || "—"}`],
    ],
    [view, lang],
  );
  return (
    <div className="shell adaptive">
      <aside>
        <div className="brand">
          <MideaBrand compact />
        </div>
        <div className="side-label">ADAPTIVE-LORA</div>
        <nav aria-label="Main navigation">
          {tabs.map(([key, icon]) => (
            <button key={key} className={page === key ? "active" : ""} onClick={() => setPage(key)}>
              <Icon name={icon} />
              {w[key]}
              {page === key && <b>•</b>}
            </button>
          ))}
        </nav>
        <div className="side-bottom">
          <div className="device-dot" />
          <b>Heltec V3.4</b>
          <small>
            ESP32-S3 · SX1262 863–928 MHz
            <br />
            Wire v{view.wire} · schedule {view.schedule} · {view.scheduler}
            <br />
            Local AP · 192.168.4.1
          </small>
          <button onClick={onLock}>{w.lock} ↗</button>
        </div>
      </aside>
      <div className="workspace">
        <header className="topbar">
          <span>
            <span className="muted">Midea Engineering</span> / {w[page]}
          </span>
          <div>
            <span className="local-chip">
              <i />
              Gateway AP
            </span>
            <button onClick={() => setLang(lang === "en" ? "id" : "en")}>{lang === "en" ? "EN / ID" : "ID / EN"}</button>
          </div>
        </header>
        <main className="content">
          <div className="page-heading">
            <div>
              <span className="eyebrow">
                {w.eyebrow} / NETWORK {view.config?.network || "—"} / GATEWAY {view.config?.gateway || "—"}
              </span>
              <h1>{w[page]}</h1>
              <p>{w.subtitle}</p>
            </div>
            <Badge good={good}>{view.state}</Badge>
          </div>
          {view.airtime?.limited && view.airtime.bootChargeClearsInMs > 0 && (
            <AirtimeWait airtime={view.airtime} w={w} busy={busy} command={command} />
          )}
          {view.resources?.bootCount > 1 &&
            ["PANIC", "TASK_WDT", "INTERRUPT_WDT", "OTHER_WDT", "BROWNOUT", "UNKNOWN"].includes(view.resources.resetReason) && (
            <div className="alert error" role="alert">
              {w.resetWarn}: {view.resources.resetReason} ({view.resources.bootCount}×)
            </div>
          )}
          {view.storage && view.storage.error && !view.storage.online && (
            <div className="alert error" role="alert">
              {w.outboxOffline} ({view.storage.error})
            </div>
          )}
          {view.state === "NO_VALID_CREDENTIALS" && (
            <div className="alert error" role="alert">
              {w.noCredentials} ({view.error})
            </div>
          )}
          {view.accessConfigured === false && (
            <div className="alert error" role="alert">
              {lang === "id"
                ? "Gateway BELUM DILINDUNGI: dashboard tanpa kode, dan password Wi-Fi berubah setiap kali dinyalakan. Atur keduanya di Provisioning → Akses gateway, lalu reboot."
                : "The Gateway is NOT PROTECTED: the dashboard needs no code, and the Wi-Fi password changes at every start. Set both under Provisioning → Gateway access, then reboot."}
            </div>
          )}
          {view.rebootRequired && (
            <div className="alert" role="status">
              {w.rebootRequired}
            </div>
          )}
          {view.result?.done && view.result.message && (
            <div className={"alert " + (view.result.ok ? "" : "error")} role="status">
              #{view.result.id}: {view.result.message}
            </div>
          )}
          {notice && (
            <div className="alert" role="status">
              {notice}
            </div>
          )}

          {page === "overview" && (
            <>
              {view.state === "BEACONING_NO_CLIENT_YET" && view.link?.rxFiltered !== undefined && (
                <div className="alert" role="status">
                  {view.link.authenticated ? w.rxNoData : view.link.rxPackets ? w.rxRejected :
                    (view.link.rxCrcErrors || view.link.rxLengthErrors) ? w.rxCorrupt : w.rxSilent}
                </div>
              )}
              {view.link?.sessionFloorMissing && !view.link.data && (
                <div className="alert" role="status">{w.sessionMissing}</div>
              )}
              <div className="stats">
                {stats.map(([label, value, suffix, detail]) => (
                  <Stat key={label} label={label} value={value} suffix={suffix} detail={detail} />
                ))}
              </div>
              <ClientTable clients={clients} population={population} positions={positions} w={w} siteWords={siteWords} compact />
            </>
          )}
          {page === "clients" && <ClientTable clients={clients} population={population} positions={positions} w={w} siteWords={siteWords} />}
          {page === "data" && (
            <section className="panel">
              <div className="actions">
                <button className="secondary" onClick={() => loadRecords(false, true)}>
                  {w.loadMore}
                </button>
                <button className="secondary" disabled={!records.length} onClick={exportCsv}>
                  {w.exportCsv}
                </button>
                {!view.website?.credentialsConfigured && <button
                  className="secondary"
                  disabled={busy || exported <= (view.storage?.consumed ?? 0)}
                  onClick={() => command({ type: "consume", upTo: exported }, w.release)}
                >
                  {w.release}
                </button>}
              </div>
              <p className="muted small">{view.website?.credentialsConfigured ? siteWords.websiteRelease : w.releaseHelp}</p>
              {unread.length > 0 && <div className="alert error" role="alert">{w.unread} {unread.join(", ")}</div>}
              {!records.length ? (
                <Empty text={w.noData} detail={`${w.storage}: ${view.storage?.online ? "online" : view.storage?.error || "offline"}`} />
              ) : (
                <div className="table-scroll">
                  <table>
                    <thead>
                      <tr>
                        <th>{w.seq}</th>
                        <th>{w.client}</th>
                        <th>{w.kind}</th>
                        <th>{w.captured}</th>
                        <th>{w.value}</th>
                        <th>{w.received}</th>
                      </tr>
                    </thead>
                    <tbody>
                      {records
                        .slice()
                        .reverse()
                        .map((r) => (
                          <tr key={r.sequence}>
                            <td className="mono">{r.sequence}</td>
                            <td>#{r.client}
                              {r.quarantined && <div className="mono small">{siteWords.quarantine} · {r.identityTag}{r.quarantineReason ? " / " + r.quarantineReason : ""}</div>}
                            </td>
                            <td>{r.kind === "gas_hourly" ? `${w.gas} ${String(r.index).padStart(2, "0")}:00` : r.kind === "power_checkpoint" ? `${w.checkpoint} #${r.index}` : r.kind}</td>
                            <td className="mono">{wib(r.captured)}</td>
                            <td>{recordValue(r, w)}</td>
                            <td className="mono small">
                              session {r.session} · uptime {r.uptimeS}s
                            </td>
                          </tr>
                        ))}
                    </tbody>
                  </table>
                </div>
              )}
              <LiveTable clients={clients} w={w} />
            </section>
          )}
          {page === "power" && <PowerMeters clients={clients} records={records} w={w} fmt={fmt} wib={wib} ageText={ageText} />}
          {page === "flow" &&
            (gasClients.length ? (
              gasClients.map((c) => <FlowGauge key={c.id} client={c} w={w} defaultMax={view.gaugeMaxDefault || 50} />)
            ) : (
              <Empty text={w.noGas} detail="" />
            ))}
          {page === "website" && <WebsitePanel website={view.website} token={token} lang={lang} onError={onError} />}
          {page === "provisioning" && (
            <>
            <PairingWizard token={token} lang={lang} view={view} inventory={inventory}
              reload={loadPairing} onError={onError}
              connectionLabel={(pos) => clients[pos] ? w[connection(clients[pos], population)] : "—"} />
            <AccessForm lang={lang} command={command} busy={busy} />
            <section className="panel">
              {view.rebootRequired && (
                <button className="secondary" disabled={busy} onClick={() => command({ type: "reboot" }, "Rebooting…")}>
                  {w.reboot}
                </button>
              )}
              <details>
              <summary>{w.advancedProvisioning}</summary>
              <p>{w.provisionHelp}</p>
              <textarea
                className="mono"
                rows={10}
                value={csv}
                spellCheck={false}
                autoComplete="off"
                onChange={(e) => setCsv(e.target.value)}
                placeholder="key,type,encoding,value"
              />
              <div className="actions">
                <button
                  className="primary"
                  disabled={busy || !csv.trim()}
                  onClick={async () => {
                    await command({ type: "provision", csv: csv.trim() + "\n" }, "Verifying credentials…");
                    setCsv("");
                  }}
                >
                  {w.install}
                </button>
              </div>
              </details>
              <dl className="facts">
                <dt>Adaptive-LoRa</dt>
                <dd className="mono">
                  {view.adaptiveLoRa} · {String(view.upstreamCommit).slice(0, 7)}
                </dd>
                <dt>Client contract</dt>
                <dd className="mono">LoraExperimental v0.2.0 · {String(view.clientCommit).slice(0, 7)}</dd>
                <dt>Credential generation</dt>
                <dd className="mono">{view.config?.generation || "—"}</dd>
                <dt>PHY</dt>
                <dd className="mono">
                  BW {view.config?.bandwidthKhz} kHz · control SF{view.config?.controlSf} · DATA SF{view.config?.dataSfMin}–{view.config?.dataSfMax} · CR 4/
                  {view.config?.codingRate} · sync 0x{Number(view.config?.syncWord || 0).toString(16)} · preamble {view.config?.preamble}
                </dd>
                <dt>Payload ceiling</dt>
                <dd className="mono">{view.config?.payloadCeiling || "—"} B</dd>
              </dl>
            </section>
            </>
          )}
          {page === "diagnostics" && <Diagnostics view={view} w={w} token={token} onError={onError} />}
          <footer>
            <span>MIDEA ENGINEERING / ADAPTIVE-LORA GATEWAY {view.firmware}</span>
            <span>
              {view.board} · uptime {ageText(view.uptimeMs, { ago: "" })}
            </span>
          </footer>
        </main>
      </div>
    </div>
  );
}

function ClientTable({ clients, population, positions, w, siteWords, compact = false }) {
  if (!clients.length) return <Empty text={w.noCredentials} detail="" />;
  return (
    <section className="panel">
      <div className="table-scroll">
        <table className="clients-table">
          <thead>
            <tr>
              <th>{w.client}</th>
              <th>{w.status}</th>
              {!compact && <th>{siteWords.fingerprint}</th>}
              {!compact && <th>{siteWords.forwarding}</th>}
              <th>{w.lastContact}</th>
              <th>{w.signal}</th>
              {!compact && <th>{w.sf}</th>}
              <th>{w.latest}</th>
              {!compact && <th>{w.counts}</th>}
            </tr>
          </thead>
          <tbody>
            {clients.map((c) => {
              const state = positions?.[c.position]?.assigned === false ? "freePosition" : connection(c, population);
              return (
                <tr key={c.id} className={"client-" + state}>
                  <td>
                    <b>#{c.id}</b> <small className="muted">pos {c.position}</small>
                    {(c.website?.displayName || positions?.[c.position]?.label) &&
                      <div>{c.website?.displayName || positions[c.position].label}</div>}
                    {c.website?.location && <div className="muted small">{c.website.location}</div>}
                    {c.website?.deviceId && <div className="mono small">{c.website.deviceId}</div>}
                  </td>
                  <td>
                    <span className={"pill " + state}>{w[state]}</span>
                  </td>
                  {!compact && <td>
                    {siteWords[c.website?.fingerprint] || "—"}
                    {c.website?.reportedFingerprint && <div className="mono small">{c.website.reportedFingerprint}</div>}
                  </td>}
                  {!compact && <td>{siteWords[c.website?.forwarding] || "—"}</td>}
                  <td className="mono small">
                    {c.contact ? (
                      <>
                        {ageText(c.contactAgeMs, w)}
                        <br />
                        <span className="muted">
                          {browserTime(c.contactAgeMs)} {w.approx}
                        </span>
                      </>
                    ) : (
                      "—"
                    )}
                  </td>
                  <td className="mono small">{c.rssi == null ? "—" : `${c.rssi.toFixed(1)} dBm / ${c.snr.toFixed(1)} dB`}</td>
                  {!compact && <td className="mono">{c.dataSf ? `SF${c.dataSf}` : "—"}</td>}
                  <td className="small">
                    {latestText(c, w)}
                    {c.dataAgeMs != null && (
                      <>
                        <br />
                        <span className="muted">
                          {w.lastData}: {ageText(c.dataAgeMs, w)} · {c.lastReason}
                        </span>
                      </>
                    )}
                  </td>
                  {!compact && (
                    <td className="mono small">
                      {c.counts.acknowledged} / {c.counts.refused} / {c.counts.duplicates}
                      {c.counts.conflicts ? ` · conflicts ${c.counts.conflicts}` : ""}
                      {c.counts.invalid ? ` · invalid ${c.counts.invalid}` : ""}
                    </td>
                  )}
                </tr>
              );
            })}
          </tbody>
        </table>
      </div>
    </section>
  );
}

function LiveTable({ clients, w }) {
  const live = clients.filter((c) => c.telemetry || c.checkpoint);
  if (!live.length) return null;
  return (
    <div className="table-scroll">
      <table>
        <thead>
          <tr>
            <th>{w.client}</th>
            <th>{w.telemetry}</th>
            <th>{w.captured}</th>
            <th>{w.checkpoint}</th>
            <th>{w.captured}</th>
          </tr>
        </thead>
        <tbody>
          {live.map((c) => (
            <tr key={c.id}>
              <td>#{c.id}</td>
              <td>
                {c.telemetry ? (
                  <>
                    {fmt(c.telemetry.energyKwh)} kWh ·{" "}
                    {c.telemetry.currentA == null ? <span className="muted">{w.noCurrent}</span> : `${fmt(c.telemetry.currentA, 2)} A`}
                    <br />
                    <span className="muted small">
                      seq {c.telemetry.sequence} · {w.received} {ageText(c.telemetry.ageMs, w)}
                    </span>
                  </>
                ) : (
                  "—"
                )}
              </td>
              <td className="mono small">{c.telemetry ? wib(c.telemetry.captured) : "—"}</td>
              <td>{c.checkpoint ? `${fmt(c.checkpoint.energyKwh)} kWh · #${c.checkpoint.index}` : "—"}</td>
              <td className="mono small">{c.checkpoint ? wib(c.checkpoint.captured) : "—"}</td>
            </tr>
          ))}
        </tbody>
      </table>
    </div>
  );
}

function Diagnostics({ view, w, token, onError }) {
  const l = view.link || {};
  const s = view.sink || {};
  const o = view.storage || {};
  const r = view.resources || {};
  async function logs() {
    try {
      const res = await request(token, "/api/logs");
      download(await res.text(), "gateway-log.txt", "text/plain");
    } catch (e) {
      onError(e.message);
    }
  }
  const block = (title, entries) => (
    <section className="panel" key={title}>
      <h2>{title}</h2>
      <dl className="facts">
        {entries.map(([k, v]) => (
          <React.Fragment key={k}>
            <dt>{k}</dt>
            <dd className="mono">{v === undefined || v === null || v === "" ? "—" : String(v)}</dd>
          </React.Fragment>
        ))}
      </dl>
    </section>
  );
  return (
    <div className="diagnostics-grid">
      {block(w.link, [
        ["scheduler", view.scheduler],
        ["state / error", `${view.state} ${view.error || ""}`],
        ["session / frame", `${l.session} / ${l.frame}`],
        ["RX packets → authenticated", `${l.rxPackets} → ${l.authenticated}`],
        ["CRC/header errors / invalid length", `${l.rxCrcErrors ?? "—"} / ${l.rxLengthErrors ?? "—"}`],
        ["Pre-authentication drops / older frame headers", `${l.rxFiltered ?? "—"} / ${l.rxOlderFrame ?? "—"}`],
        ["Authenticated Requests", l.authenticatedRequests],
        ["DATA → app ACK / refused", `${l.data} → ${l.applicationAccepted} / ${l.applicationRefused}`],
        ["in-frame duplicates / retries", `${l.duplicates} / ${l.retries}`],
        ["auth drops / crypto late", `${l.authDrops} / ${l.cryptoLate}`],
        ["airtime waiting / deferrals", `${l.airtimeWaiting} / ${l.airtimeDeferrals}`],
        ["last bitmap", l.bitmapFrame ? `frame ${l.bitmapFrame} round ${l.bitmapRound} mask 0x${Number(l.bitmapAccepted).toString(16)}` : "—"],
        ["unreachable clients", `${l.unreachable} (first #${l.firstUnreachable || "—"})`],
        ["worst sink / crypto TX / RX µs", `${l.worstSinkUs} / ${l.worstCryptoTxUs} / ${l.worstCryptoRxUs}`],
        ["Max radio poll gap / IRQ-to-poll / airtime write (µs)",
          `${l.worstLoopGapUs ?? "—"} / ${l.worstIrqPollUs ?? "—"} / ${l.worstLedgerWriteUs ?? "—"}`],
        ["radio errors / restarts / init attempts", `${l.radioErrors} / ${view.radioRestarts} / ${view.radioInitAttempts}`],
      ])}
      {block("Application sink", [
        ["offers", s.offers],
        ["acknowledged / refused", `${s.acknowledged} / ${s.refused}`],
        ["durable queued → stored", `${s.queued} → ${s.durableStored}`],
        ["durable duplicate ACKs", s.durableDuplicates],
        ["conflicts / invalid / unregistered", `${s.conflicts} / ${s.invalid} / ${s.unregistered}`],
        ["queue full / index busy / store failed", `${s.queueFull} / ${s.indexBusy} / ${s.storeFailed}`],
        ["Durable offers while storage offline", s.storageOffline],
        ["pending writes", s.pendingWrites],
      ])}
      {block(w.storage, [
        ["online / error", `${o.online} ${o.error || ""}`],
        ["stored / capacity", `${o.stored} / ${o.capacity}`],
        ["last sequence / exported", `${o.lastSequence} / ${o.consumed}`],
        ["not exported", o.unconsumed],
        ["corrupt slots / IO errors", `${o.corrupt} / ${o.ioErrors}`],
        ["writes / failures / worst µs", `${o.writes} / ${o.writeFailures} / ${o.worstWriteUs}`],
        ["filesystem", `${o.fsUsed} / ${o.fsTotal} B`],
      ])}
      {block("Airtime", [
        ["regional duty limit", view.airtime?.limited ? `${view.airtime.limitMs} ms per ${view.airtime.windowS} s` : "none"],
        ["used in window / available", view.airtime?.limited ? `${view.airtime.usedMs} / ${view.airtime.availableMs} ms` : "—"],
        ["next frame fits in", view.airtime?.limited ? clock(view.airtime.bootChargeClearsInMs) : "—"],
        ["airtime ledger", view.airtime?.ledgerReason ?? "—"],
        ["wait checkpoints / operator waiver", view.airtime?.limited ? `${view.airtime.checkpoints ?? 0} / ${view.airtime.waived ? "applied" : "no"}` : "—"],
        ["verified lease remaining / writes", view.airtime?.limited ? `${view.airtime.persistedLeaseMs} ms / ${view.airtime.ledgerWrites}` : "—"],
        ["TX time / transmissions", `${view.airtime?.txMs ?? 0} ms / ${view.airtime?.transmissions ?? 0}`],
        ["refused / frames deferred", `${view.airtime?.refused ?? 0} / ${view.airtime?.framesDeferred ?? 0}`],
      ])}
      {block(w.resources, [
        ["free internal heap", r.freeInternal],
        ["largest internal block", r.largestInternal],
        ["minimum internal heap", r.minimumInternal],
        ["stack high-water radio / storage / http", `${r.radioStackMin} / ${o.stackMin} / ${r.httpStackMin}`],
        ...(o.pairingKeygenMs ? [
          ["Pairing verification time", `${o.pairingKeygenMs} ms`],
          ["Storage stack high-water during pairing", `${o.pairingStackMin} B free`],
          ["Internal heap before / minimum during pairing", `${o.pairingHeapBefore} / ${o.pairingHeapMin} B`],
        ] : []),
        [w.resets, `${r.resetReason || "—"} / ${r.bootCount ?? "—"}`],
        ["PSRAM", r.psram ? "present" : "absent (expected on Heltec V3.4)"],
      ])}
      <div className="actions">
        <button className="secondary" onClick={logs}>
          {w.logs}
        </button>
      </div>
    </div>
  );
}
