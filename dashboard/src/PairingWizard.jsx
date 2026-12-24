import React, { useEffect, useState } from "react";
import { api, downloadClient, utc } from "./api";
import { websiteWords } from "./Website.jsx";

const copy = {
  en: {
    create: "Create network", region: "Regional profile", frequency: "Frequency", antenna: "Antenna",
    feeder: "Feeder", power: "TX power", capacity: "Client capacity", network: "Network ID (optional)",
    random: "Generate automatically", filter: "The Gateway has the required 920–923 MHz band filter",
    duty: "This profile allows up to 1% transmit time per hour. Declare the filter only after fitting or verifying it.",
    resize: "To increase capacity, create a new network and pair every Client again.",
    replace: "A new network invalidates every existing Client file and the saved airtime allowance. A duty-limited network waits through its first airtime window after reboot. Type CONFIRM to continue.",
    add: "Add Client", label: "Client label (optional)", name: "Label", state: "Connection", client: "Client",
    free: "Free (not paired)", assigned: "assigned", available: "free", pending: "Gateway reboot pending",
    download: "Download Client file", remove: "Unassign", cancel: "Cancel", last: "Last download",
    secret: "The Client file is a secret. Use a trusted local commissioning connection, upload the file to the matching Client dashboard, then delete the downloaded copy.",
    removal: "Unassigning frees the position and queues removal of its website binding. The old radio file still works. Remove it from the old board before reusing the position, or create a new network to invalidate it.",
    noPower: "These antenna and feeder values leave no supported TX power for both boards.",
    custom: "Custom", saved: "Verifying and saving network…", loading: "Loading pairing settings…",
    dipole: "Generic dipole / T-antenna 3.0 dBi", spring: "Small PCB/spring 2.0 dBi",
    direct: "Direct/short pigtail 0.3 dB", cable: "1 m cable 1.5 dB",
    limits: {
      registry_limit: "radio registry limit",
      rf_band_outside_board: "outside the 902–928 MHz board band",
      rf_hopping_required: "requires frequency hopping",
      rf_lbt_required: "requires listen-before-talk",
      type_CONFIRM_to_replace_network: "Type CONFIRM to replace the existing network.",
      pairing_position_changed: "The assignment changed. Refresh the provisioning page before adding a Client.",
      website_binding_not_known: "The website card of this Client is not known yet. Nothing was changed. Try again after the next website sync.",
      schedule_gateway_frame_exceeds_access_rule: "a Gateway frame would exceed its airtime allowance",
      schedule_client_frame_exceeds_access_rule: "a Client frame would exceed its airtime allowance",
    },
  },
  id: {
    create: "Buat jaringan", region: "Profil regional", frequency: "Frekuensi", antenna: "Antena",
    feeder: "Kabel antena", power: "Daya pancar", capacity: "Kapasitas Client", network: "ID jaringan (opsional)",
    random: "Buat otomatis", filter: "Gateway dilengkapi filter pita 920–923 MHz yang diwajibkan",
    duty: "Profil ini membatasi waktu pancar hingga 1% per jam. Centang setelah filter terpasang atau terverifikasi.",
    resize: "Untuk menambah kapasitas, buat jaringan baru lalu pasangkan ulang semua Client.",
    replace: "Jaringan baru membatalkan semua file Client dan anggaran waktu pancar yang tersimpan. Setelah reboot, jaringan dengan batas waktu pancar harus menunggu satu jendela pemakaian. Ketik CONFIRM untuk melanjutkan.",
    add: "Tambah Client", label: "Label Client (opsional)", name: "Label", state: "Koneksi", client: "Client",
    free: "Kosong (belum dipasangkan)", assigned: "terisi", available: "kosong", pending: "Menunggu reboot Gateway",
    download: "Unduh file Client", remove: "Kosongkan", cancel: "Batal", last: "Unduhan terakhir",
    secret: "File Client bersifat rahasia. Gunakan koneksi lokal yang tepercaya, unggah file ke dasbor Client yang sesuai, lalu hapus file unduhannya.",
    removal: "Pengosongan posisi juga menjadwalkan penghapusan pasangan kartu di situs web. File radio lama masih bisa digunakan. Hapus kredensial di perangkat lama sebelum memakai ulang posisi ini, atau buat jaringan baru untuk membatalkannya.",
    noPower: "Kombinasi antena dan kabel ini tidak menyisakan daya pancar yang diizinkan untuk kedua perangkat.",
    custom: "Kustom", saved: "Memeriksa dan menyimpan jaringan…", loading: "Memuat pengaturan pairing…",
    dipole: "Dipol / antena T generik 3,0 dBi", spring: "Antena PCB/pegas kecil 2,0 dBi",
    direct: "Langsung/kabel pendek 0,3 dB", cable: "Kabel 1 m 1,5 dB",
    limits: {
      registry_limit: "batas jumlah perangkat",
      rf_band_outside_board: "di luar pita perangkat 902–928 MHz",
      rf_hopping_required: "memerlukan frequency hopping",
      rf_lbt_required: "memerlukan listen-before-talk",
      type_CONFIRM_to_replace_network: "Ketik CONFIRM untuk mengganti jaringan yang ada.",
      pairing_position_changed: "Posisi berubah. Muat ulang halaman Provisioning sebelum menambah Client.",
      website_binding_not_known: "Kartu situs web untuk Client ini belum diketahui. Tidak ada yang diubah. Coba lagi setelah sinkronisasi situs web berikutnya.",
      schedule_gateway_frame_exceeds_access_rule: "satu frame Gateway melebihi jatah waktu pancar",
      schedule_client_frame_exceeds_access_rule: "satu frame Client melebihi jatah waktu pancar",
    },
  },
};

function tenths(value) {
  return /^-?\d+(\.\d)?$/.test(value) ? Math.round(Number(value) * 10) : NaN;
}

function Preset({ title, value, onChange, presets, custom, setCustom, min, max, w }) {
  return (
    <>
      <label>{title}
        <select value={value} onChange={(e) => onChange(e.target.value)}>
          {presets.map(([id, name]) => <option key={id} value={id}>{name}</option>)}
          <option value="custom">{w.custom}</option>
        </select>
      </label>
      {value === "custom" && <label>{title} ({w.custom})
        <input type="number" step="0.1" min={min} max={max} required
          value={custom} onChange={(e) => setCustom(e.target.value)} />
      </label>}
    </>
  );
}

export function PairingWizard({ token, lang, view, inventory, reload, connectionLabel, onError }) {
  const w = copy[lang] || copy.en;
  const web = websiteWords(lang);
  const [profile, setProfile] = useState(1);
  const [frequency, setFrequency] = useState(922000);
  const [power, setPower] = useState(10);
  const [antenna, setAntenna] = useState("30");
  const [feeder, setFeeder] = useState("3");
  const [customAntenna, setCustomAntenna] = useState("3.0");
  const [customFeeder, setCustomFeeder] = useState("0.3");
  const [capacity, setCapacity] = useState(8);
  const [filter, setFilter] = useState(false);
  const [network, setNetwork] = useState("");
  const [confirmation, setConfirmation] = useState("");
  const [label, setLabel] = useState("");
  const [candidates, setCandidates] = useState([]);
  const [device, setDevice] = useState("");
  const [bindPosition, setBindPosition] = useState(null);
  const [unassign, setUnassign] = useState(null);
  const [busy, setBusy] = useState(false);
  const [pending, setPending] = useState(0);
  const [showCreate, setShowCreate] = useState(false);
  const [offer, setOffer] = useState(null);
  const p = inventory?.profiles?.find((item) => item.id === profile);
  const positions = inventory?.positions ?? [];
  const occupied = positions.filter((item) => item.assigned).length;
  const nextFree = positions.find((item) => !item.assigned)?.position;
  const replacement = Boolean(inventory?.replacement || view.config?.configured || view.rebootRequired);
  const antennaValue = antenna === "custom" ? tenths(customAntenna) : Number(antenna);
  const feederValue = feeder === "custom" ? tenths(customFeeder) : Number(feeder);
  const validSite = antennaValue >= -100 && antennaValue <= 300 && feederValue >= 0 && feederValue <= 300;
  const validNetwork = network === "" || (/^\d{1,5}$/.test(network) && Number(network) > 0 && Number(network) <= 65535);
  const frequencies = [];
  const powers = [];
  if (p && !p.unavailable) {
    for (let f = Math.ceil(p.low / 125) * 125; f <= p.high; f += 125) frequencies.push(f);
    if (validSite) {
      for (let tx = p.minPower; tx <= p.maxPower; tx++) {
        const conducted = tx * 10 + p.allowance;
        if (conducted <= p.conducted && conducted + antennaValue - feederValue <= p.eirp) powers.push(tx);
      }
    }
  }
  const chosenFrequency = frequencies.includes(frequency) ? frequency :
    frequencies.includes(915000) ? 915000 : frequencies[0];
  const chosenPower = powers.includes(power) ? power : powers.at(-1);
  const chosenCapacity = Math.min(capacity, p?.capacity ?? 0);
  const canCreate = p && chosenFrequency && chosenPower !== undefined && chosenCapacity > 0 && validNetwork &&
    (!p.filter || filter) && (!replacement || confirmation === "CONFIRM");
  const currentGeneration = inventory?.generation?.toString(16).padStart(8, "0");
  const active = view.config?.configured ? view.config : null;
  useEffect(() => {
    let active = true;
    if (!view.website?.online) {
      setCandidates([]);
      setDevice("");
      setBindPosition(null);
      return;
    }
    api(token, "/api/website/candidates").then((data) => {
      if (active) setCandidates(data.candidates || []);
    }).catch(() => { if (active) setCandidates([]); });
    return () => { active = false; };
  }, [token, view.website?.online, view.website?.lastSync]);
  // Open the form with the network that is actually running, so a saved
  // setting never looks lost after a reboot.
  function openCreate() {
    if (active) {
      const match = inventory?.profiles?.find((item) => item.name === active.region);
      if (match) setProfile(match.id);
      if (active.frequencyKhz) setFrequency(active.frequencyKhz);
      if (Number.isFinite(active.txPowerDbm)) setPower(active.txPowerDbm);
      if (active.population) setCapacity(active.population);
    }
    setShowCreate(true);
  }

  useEffect(() => {
    if (!pending || view.result?.id !== pending || !view.result.done) return;
    setPending(0);
    if (view.result.ok) {
      setShowCreate(false);
      setConfirmation("");
      setFilter(false);
      setOffer(null);
      reload();
    } else onError(w.limits[view.result.message] || view.result.message);
  }, [pending, view.result]);

  async function run(operation) {
    setBusy(true);
    try { await operation(); }
    catch (e) { onError(w.limits[e.message] || e.message); }
    finally { setBusy(false); }
  }
  const generation = inventory?.generation;
  const command = (body) => api(token, "/api/command", { ...body, generation });
  const download = (item) => run(async () => {
    await downloadClient(token, item.position, item.id, generation);
    await reload();
  });

  const activePanel = (
    <section className="panel active-network">
        <h2>{lang === "id" ? "Jaringan aktif" : "Active network"}</h2>
        {active ? (
          <dl className="facts">
            <dt>{w.region}</dt><dd className="mono">{active.region}</dd>
            <dt>{w.frequency}</dt><dd className="mono">{(active.frequencyKhz / 1000).toFixed(3)} MHz</dd>
            <dt>{w.power}</dt><dd className="mono">{active.txPowerDbm} dBm</dd>
            <dt>{w.capacity}</dt><dd className="mono">{active.population}</dd>
            <dt>Network ID</dt><dd className="mono">{active.network}</dd>
          </dl>
        ) : (
          <p>{lang === "id" ? "Belum ada jaringan aktif. Buat jaringan di bawah." : "No active network yet. Create one below."}</p>
        )}
        {view.rebootRequired && (
          <p className="alert" role="status">
            {lang === "id"
              ? "Pengaturan baru sudah tersimpan di flash dan berlaku setelah reboot gateway."
              : "New settings are saved in flash and take effect after the gateway reboots."}
          </p>
        )}
    </section>
  );
  if (!inventory?.profiles) return <>{activePanel}<p role="status">{w.loading}</p></>;
  return (
    <>
      {activePanel}
      {positions.length > 0 && (
        <section className="panel">
          <h2>{w.capacity} · {positions.length}</h2>
          <p>{occupied} {w.assigned} · {positions.length - occupied} {w.available}</p>
          <p>{w.secret}</p>
          <form className="actions" onSubmit={(e) => {
            e.preventDefault();
            if (bindPosition === null && nextFree === undefined) return;
            run(async () => {
              const selected = candidates.find((card) => card.device_id === device);
              if (bindPosition !== null) {
                if (!selected) return;
                await command({ type: "bind_client", position: bindPosition, device_id: selected.device_id });
                setBindPosition(null);
                setDevice("");
                await reload();
                return;
              }
              const reply = await command({ type: "add_client", position: nextFree, label: label.trim(),
                ...(selected ? { device_id: selected.device_id } : {}) });
              setLabel("");
              setDevice("");
              setOffer(reply.position);
              await reload();
            });
          }}>
            {candidates.length > 0 && (bindPosition !== null || nextFree + 2 <= 128) &&
              <label>{web.card}{bindPosition !== null ? ` · #${positions[bindPosition]?.id}` : ""}
                <select value={device} onChange={(e) => setDevice(e.target.value)}>
                  <option value="">{bindPosition === null ? web.local : "—"}</option>
                  {candidates.map((item) => <option key={item.device_id} value={item.device_id}>
                    {item.display_name || item.device_id}{item.location ? ` · ${item.location}` : ""} · {item.device_id}
                  </option>)}
                </select>
              </label>}
            {bindPosition === null ?
              <>
                <label>{w.label}<input maxLength={24} value={label} onChange={(e) => setLabel(e.target.value)} /></label>
                <button className="primary" disabled={busy || occupied === positions.length ||
                  new TextEncoder().encode(label.trim()).length > 24}>{w.add}</button>
              </> :
              <>
                <button className="primary" disabled={busy || !device}>{web.bind}</button>
                <button type="button" onClick={() => { setBindPosition(null); setDevice(""); }}>{w.cancel}</button>
              </>}
          </form>
          {offer !== null && positions[offer]?.assigned && (
            <p><button className="primary" disabled={busy} onClick={() => download(positions[offer])}>
              {w.download} · client-{positions[offer].id}.csv
            </button></p>
          )}
          <div className="table-wrap">
            <table>
              <thead><tr><th>{w.client}</th><th>{w.name}</th><th>{w.state}</th><th>{w.last}</th><th /></tr></thead>
              <tbody>{positions.map((item) => (
                <tr key={item.position}>
                  <th>{item.id}</th><td>{item.label || "—"}</td>
                  <td>{item.assigned ? (view.rebootRequired || currentGeneration !== view.config?.generation ?
                    w.pending : connectionLabel(item.position)) : w.free}</td>
                  <td>{item.downloadedUtc ? utc(item.downloadedUtc) : item.downloadedBoot ?
                    `+${item.downloadedUptime}s · boot ${item.downloadedBoot}` : "—"}</td>
                  <td>{item.assigned && <div className="actions">
                    <button disabled={busy} aria-label={`${w.download} client-${item.id}.csv`}
                      onClick={() => download(item)}>{w.download}</button>
                    {candidates.length > 0 && item.id <= 128 && !view.clients?.[item.position]?.website?.deviceId &&
                      <button disabled={busy} onClick={() => { setBindPosition(item.position); setDevice(""); }}>{web.bind}</button>}
                    <button disabled={busy} onClick={() => setUnassign(item.position)}>{w.remove}</button>
                  </div>}</td>
                </tr>
              ))}</tbody>
            </table>
          </div>
          {unassign !== null && <div role="alert">
            <p>{w.removal}</p>
            <button disabled={busy} onClick={() => run(async () => {
              await command({ type: "unassign_client", position: unassign });
              setOffer(null);
              setUnassign(null);
              await reload();
            })}>{w.remove} · {positions[unassign]?.id}</button>
            <button disabled={busy} onClick={() => setUnassign(null)}>{w.cancel}</button>
          </div>}
        </section>
      )}
      <section className="panel">
        {positions.length > 0 && !showCreate ?
          <button onClick={openCreate}>{w.create}</button> : <>
          <h2>{w.create}</h2>
          <form onSubmit={(e) => {
            e.preventDefault();
            if (!canCreate || busy || pending) return;
            run(async () => {
              const reply = await api(token, "/api/command", {
                type: "create_network", profile, frequency: chosenFrequency, power: chosenPower,
                capacity: chosenCapacity, filter: Boolean(p.filter && filter),
                antenna: antennaValue, feeder: feederValue, network: network ? Number(network) : null, confirmation,
              });
              setPending(reply.id);
            });
          }}>
            <div className="pairing-fields">
              <label>{w.region}
                <select value={profile} onChange={(e) => {
                  const value = Number(e.target.value);
                  setProfile(value);
                  setFrequency(value === 1 ? 922000 : 915000);
                  setFilter(false);
                }}>
                  {inventory.profiles.map((item) => <option key={item.id} value={item.id} disabled={Boolean(item.unavailable)}>
                    {item.name}{item.unavailable ? ` · ${w.limits[item.unavailable] || item.unavailable}` : ""}
                  </option>)}
                </select>
              </label>
              <label>{w.frequency}
                <select value={chosenFrequency ?? ""} onChange={(e) => setFrequency(Number(e.target.value))}>
                  {frequencies.map((f) => <option key={f} value={f}>{(f / 1000).toFixed(3)} MHz</option>)}
                </select>
              </label>
              <Preset title={w.antenna} value={antenna} onChange={setAntenna}
                presets={[["30", w.dipole], ["20", w.spring]]} custom={customAntenna}
                setCustom={setCustomAntenna} min={-10} max={30} w={w} />
              <Preset title={w.feeder} value={feeder} onChange={setFeeder}
                presets={[["3", w.direct], ["15", w.cable]]} custom={customFeeder}
                setCustom={setCustomFeeder} min={0} max={30} w={w} />
              <label>{w.power}
                <select value={chosenPower ?? ""} onChange={(e) => setPower(Number(e.target.value))}>
                  {powers.map((tx) => <option key={tx} value={tx}>{tx} dBm</option>)}
                </select>
              </label>
              <label>{w.capacity}
                <select value={chosenCapacity} onChange={(e) => setCapacity(Number(e.target.value))}>
                  {Array.from({ length: p?.capacity ?? 0 }, (_, i) => <option key={i + 1}>{i + 1}</option>)}
                </select>
              </label>
              <label>{w.network}<input inputMode="numeric" placeholder={w.random} value={network}
                onChange={(e) => setNetwork(e.target.value)} /></label>
            </div>
            {p && <p>{w.capacity} 1–{p.capacity} ({w.limits[p.capacityReason] || p.capacityReason}). {w.resize}</p>}
            {p && !powers.length && <p role="alert">{w.noPower}</p>}
            {p?.filter && <><p>{w.duty}</p><label>
              <input type="checkbox" checked={filter} onChange={(e) => setFilter(e.target.checked)} /> {w.filter}
            </label></>}
            {replacement && <><p>{w.replace}</p><label>CONFIRM
              <input autoComplete="off" value={confirmation} onChange={(e) => setConfirmation(e.target.value)} />
            </label></>}
            <div className="actions">
              <button className="primary" disabled={!canCreate || busy || Boolean(pending)}>{w.create}</button>
              {pending !== 0 && <span role="status">{w.saved}</span>}
            </div>
          </form>
        </>}
      </section>
    </>
  );
}
