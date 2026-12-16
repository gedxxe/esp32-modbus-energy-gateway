import React, { useState } from "react";
import { api, utc } from "./api.js";

const labels = {
  en: {
    title: "Website connection", credentials: "Gateway credentials (JSON)", upload: "Install credentials",
    installed: "Installed", missing: "Required", wifi: "Factory Wi-Fi", ssid: "Wi-Fi network (SSID)",
    password: "Wi-Fi password", save: "Save Wi-Fi", disconnect: "Forget factory Wi-Fi",
    sync: "Sync now", lastSync: "Last sync", lastForward: "Last forward", error: "Last error",
    tlsDiagnostics: "Local TLS diagnostics",
    tlsFreeBefore: "Internal heap free before last TLS open",
    tlsLargestBefore: "Largest free block before last TLS open",
    tlsExchangeMin: "Internal heap low-water mark for last completed exchange",
    tlsAlloc: "TLS open failures due to allocation",
    tlsConnect: "TLS open failures due to connection or DNS",
    tlsCertificate: "TLS open failures due to certificate validation",
    tlsTimeout: "TLS open failures due to timeout",
    tlsLastCode: "mbedTLS code from last open failure",
    bytes: "bytes",
    held: "Rejected records", saved: "Settings saved", saving: "Saving settings…",
    invalid: "Select a valid gateway_credentials.json file.", card: "Website card", local: "Local label only",
    bind: "Bind website card", location: "Location", device: "Device ID", fingerprint: "Fingerprint",
    forwarding: "Website forwarding", connected: "Connected", disconnected: "Disconnected",
    starting: "Starting", unconfigured: "Credentials required", waiting_wifi: "Waiting for factory Wi-Fi",
    waiting_sntp: "Waiting for network time", waiting_network: "Waiting for active LoRa network",
    heap_wait: "Waiting for memory", sync_error: "Sync failed", storage_error: "Storage unavailable",
    saving_bindings: "Saving bindings", online: "Online", match: "Match", mismatch: "Mismatch",
    unreported: "Unavailable", unbound: "Unbound", ready: "Ready", forwarded: "Forwarded",
    website_offline: "Website offline", binding_pending: "Binding pending",
    waiting_for_binding: "Waiting for a binding", fingerprint_mismatch: "Fingerprint mismatch",
    record_from_previous_network: "Record belongs to a previous network", record_identity_invalid: "Invalid record identity",
    record_identity_changed: "Binding identity changed", verifying_consume: "Verifying record release",
    parked: "Record parked", retrying: "Retrying", bind_card_unavailable: "Card unavailable for binding",
    quarantine: "Quarantined records", lost: "Lost records", quota: "Quota refusals",
    pinnedRecord: "Record blocking outbox release", pinnedNode: "node",
    candidatesUnavailable: "Candidate list unavailable", candidatesTruncated: "Showing the first 16 candidates",
    held_by_website: "Held by website", event_too_early: "Waiting for event time",
    rejected_by_website: "Rejected by website", record_encoding_failed: "Record encoding failed",
    websiteRelease: "Retained records can be downloaded as CSV. Use USB serial to resolve quarantined records.",
  },
  id: {
    title: "Koneksi situs web", credentials: "Kredensial Gateway (JSON)", upload: "Pasang kredensial",
    installed: "Terpasang", missing: "Belum dipasang", wifi: "Wi-Fi pabrik", ssid: "Jaringan Wi-Fi (SSID)",
    password: "Kata sandi Wi-Fi", save: "Simpan Wi-Fi", disconnect: "Hapus pengaturan Wi-Fi pabrik",
    sync: "Sinkronkan sekarang", lastSync: "Sinkronisasi terakhir", lastForward: "Pengiriman terakhir", error: "Kesalahan terakhir",
    tlsDiagnostics: "Diagnostik TLS lokal",
    tlsFreeBefore: "Heap internal bebas sebelum pembukaan TLS terakhir",
    tlsLargestBefore: "Blok bebas terbesar sebelum pembukaan TLS terakhir",
    tlsExchangeMin: "Heap internal bebas terendah selama pertukaran terakhir yang selesai",
    tlsAlloc: "Pembukaan TLS gagal karena alokasi memori",
    tlsConnect: "Pembukaan TLS gagal karena koneksi atau DNS",
    tlsCertificate: "Pembukaan TLS gagal karena validasi sertifikat",
    tlsTimeout: "Pembukaan TLS gagal karena tenggat waktu terlampaui",
    tlsLastCode: "Kode mbedTLS dari kegagalan pembukaan terakhir",
    bytes: "byte",
    held: "Rekaman ditolak", parked: "Record ditahan", saved: "Pengaturan tersimpan", saving: "Menyimpan pengaturan…",
    invalid: "Pilih file gateway_credentials.json yang valid.", card: "Kartu di situs web", local: "Label lokal saja",
    bind: "Hubungkan kartu situs web", location: "Lokasi", device: "ID perangkat", fingerprint: "Sidik perangkat",
    forwarding: "Pengiriman ke situs web", connected: "Terhubung", disconnected: "Terputus",
    starting: "Memulai", unconfigured: "Kredensial diperlukan", waiting_wifi: "Menunggu Wi-Fi pabrik",
    waiting_sntp: "Menunggu waktu jaringan", waiting_network: "Menunggu jaringan LoRa aktif",
    heap_wait: "Menunggu memori", sync_error: "Sinkronisasi gagal", storage_error: "Penyimpanan tidak tersedia",
    saving_bindings: "Menyimpan pasangan", online: "Terhubung", match: "Cocok", mismatch: "Tidak cocok",
    unreported: "Tidak tersedia", unbound: "Belum terhubung", ready: "Siap", forwarded: "Terkirim",
    website_offline: "Situs web terputus", binding_pending: "Menunggu pengaitan",
    waiting_for_binding: "Menunggu kartu", fingerprint_mismatch: "Sidik perangkat tidak cocok",
    record_from_previous_network: "Record dari jaringan sebelumnya", record_identity_invalid: "Identitas record tidak valid",
    record_identity_changed: "Identitas kartu berubah", verifying_consume: "Memverifikasi pelepasan record",
    retrying: "Mencoba ulang", bind_card_unavailable: "Kartu tidak tersedia untuk dipasangkan",
    quarantine: "Rekaman dikarantina", lost: "Rekaman hilang", quota: "Penolakan karena kuota",
    pinnedRecord: "Rekaman yang menahan pelepasan antrean", pinnedNode: "node",
    candidatesUnavailable: "Daftar calon kartu tidak tersedia", candidatesTruncated: "Menampilkan 16 calon kartu pertama",
    held_by_website: "Ditahan situs web", event_too_early: "Menunggu waktu rekaman",
    rejected_by_website: "Ditolak situs web", record_encoding_failed: "Gagal mengodekan rekaman",
    websiteRelease: "Rekaman tersimpan dapat diunduh sebagai CSV. Gunakan serial USB untuk menangani rekaman dalam karantina.",
  },
};

export function websiteWords(lang) {
  return labels[lang] || labels.en;
}

function readFile(file) {
  if (file.text) return file.text();
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => resolve(reader.result);
    reader.onerror = reject;
    reader.readAsText(file);
  });
}

export function WebsitePanel({ website = {}, token, lang, onError }) {
  const w = websiteWords(lang);
  const tls = website.tls;
  const [working, setWorking] = useState(false);
  const blocked = working || website.settingsPending;

  async function run(action) {
    setWorking(true);
    try { await action(); }
    catch (error) { onError(error.message); }
    finally { setWorking(false); }
  }
  function upload(e) {
    e.preventDefault();
    const form = e.currentTarget;
    const file = form.elements.credentials.files[0];
    run(async () => {
      try {
        let credentials;
        try {
          if (!file || file.size > 1024) throw new Error();
          credentials = JSON.parse(await readFile(file));
          if (Object.keys(credentials).sort().join(",") !== "bearer,endpoint,gateway_id,schema" ||
              credentials.schema !== 1 || !["endpoint", "gateway_id", "bearer"]
                .every((key) => typeof credentials[key] === "string")) throw new Error();
        } catch {
          throw new Error(w.invalid);
        }
        await api(token, "/api/command", { ...credentials, type: "website_credentials" });
      } finally {
        form.reset();
      }
    });
  }
  function wifi(e) {
    e.preventDefault();
    const form = e.currentTarget;
    run(async () => {
      try {
        await api(token, "/api/command", {
          type: "website_wifi", ssid: form.elements.ssid.value, password: form.elements.password.value,
        });
      } finally {
        form.elements.password.value = "";
      }
    });
  }

  return (
    <>
      <section className="panel">
        <h2>{w.title}</h2>
        <dl className="facts">
          <dt>{w.credentials}</dt><dd>{website.credentialsConfigured ? w.installed : w.missing}</dd>
          <dt>{w.wifi}</dt><dd>{website.staConnected ? w.connected : w.disconnected}</dd>
          <dt>{w.title}</dt><dd>{w[website.state] || w.starting}</dd>
          <dt>{w.lastSync}</dt><dd>{website.lastSync ? utc(website.lastSync) : "—"}</dd>
          <dt>{w.lastForward}</dt><dd>{website.lastForward ? utc(website.lastForward) : "—"}</dd>
          <dt>{w.error}</dt><dd>{website.lastError || "—"}</dd>
          {Boolean(website.skippedRecords) && <><dt>{w.held}</dt><dd>{website.skippedRecords} � {website.lastRejectedEvent} � {website.lastRejectedCode}</dd></>}
          <dt>{w.quarantine}</dt><dd>{website.quarantinedRecords || 0}</dd>
          <dt>{w.lost}</dt><dd>{website.lostRecords || 0}</dd>
          {Boolean(website.pinnedSequence) && <>
            <dt>{w.pinnedRecord}</dt>
            <dd>#{website.pinnedSequence}{website.pinnedNode ? " / " + w.pinnedNode + " " + website.pinnedNode : ""}
              {website.pinnedReason ? " / " + website.pinnedReason : ""}</dd>
          </>}
          {website.candidatesUnavailable && <><dt>{w.card}</dt><dd>{w.candidatesUnavailable}</dd></>}
          {!website.candidatesUnavailable && website.candidatesTruncated && <><dt>{w.card}</dt><dd>{w.candidatesTruncated}</dd></>}
        </dl>
        {tls && <details>
          <summary>{w.tlsDiagnostics}</summary>
          <dl className="facts">
            {[[w.tlsFreeBefore, tls.freeBeforeBytes], [w.tlsLargestBefore, tls.largestBeforeBytes],
              [w.tlsExchangeMin, tls.exchangeMinBytes]].map(([label, bytes]) =>
              <React.Fragment key={label}>
                <dt>{label}</dt>
                <dd className="mono">{Number.isFinite(bytes) ? `${bytes} ${w.bytes}` : "\u2014"}</dd>
              </React.Fragment>
            )}
            <dt>{w.tlsAlloc}</dt><dd>{tls.openAllocFailures}</dd>
            <dt>{w.tlsConnect}</dt><dd>{tls.openConnectFailures}</dd>
            <dt>{w.tlsCertificate}</dt><dd>{tls.openCertificateFailures}</dd>
            <dt>{w.tlsTimeout}</dt><dd>{tls.openTimeoutFailures}</dd>
            <dt>{w.tlsLastCode}</dt>
            <dd className="mono">{tls.lastMbedTlsCode
              ? `${tls.lastMbedTlsCode < 0 ? "-" : ""}0x${Math.abs(tls.lastMbedTlsCode).toString(16).padStart(4, "0")}`
              : "\u2014"}</dd>
          </dl>
        </details>}
        <div className="actions">
          <button disabled={blocked || !website.credentialsConfigured}
            onClick={() => run(() => api(token, "/api/command", { type: "website_sync" }))}>{w.sync}</button>
        </div>
        {website.settingsPending && <p role="status">{w.saving}</p>}
        {!website.settingsPending && website.settingsResult &&
          <p role="status">{website.settingsResult === "saved" ? w.saved : website.settingsResult}</p>}
      </section>
      <section className="panel">
        <form className="actions" onSubmit={upload}>
          <label>{w.credentials}<input name="credentials" type="file" accept=".json,application/json" required /></label>
          <button className="primary" disabled={blocked}>{w.upload}</button>
        </form>
      </section>
      <section className="panel">
        <h2>{w.wifi}</h2>
        <form className="actions" onSubmit={wifi} autoComplete="off">
          <label>{w.ssid}<input name="ssid" required maxLength={32} /></label>
          <label>{w.password}<input name="password" type="password" maxLength={64} autoComplete="new-password" /></label>
          <button className="primary" disabled={blocked}>{w.save}</button>
          {website.wifiConfigured && <button type="button" disabled={blocked}
            onClick={() => run(() => api(token, "/api/command", { type: "website_wifi", ssid: "", password: "" }))}>
            {w.disconnect}
          </button>}
        </form>
      </section>
    </>
  );
}
