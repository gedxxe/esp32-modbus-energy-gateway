import React, { useState } from "react";

// Owner-chosen, permanent gateway Wi-Fi password and dashboard access code.
// Stored only in the gateway's flash; never in the browser or the repository.
const text = {
  en: {
    title: "Gateway access",
    help: "Set a permanent Wi-Fi password and dashboard access code (8-63 characters, no spaces). Until they are set, the gateway shows a new Wi-Fi password on its display at every start and the dashboard needs no code. New values apply after the next reboot. To clear them, hold the PRG button for 3 s while powering the gateway up.",
    password: "Wi-Fi password",
    code: "Dashboard access code",
    same: "Use the Wi-Fi password as the access code",
    save: "Save access",
    invalid: "Use 8-63 printable characters without spaces.",
    saved: "Saved. Reboot the gateway, then reconnect with the new password.",
  },
  id: {
    title: "Akses gateway",
    help: "Atur password Wi-Fi dan kode akses dashboard yang tetap (8-63 karakter, tanpa spasi). Sebelum diatur, gateway menampilkan password Wi-Fi baru di layarnya setiap kali dinyalakan dan dashboard tanpa kode. Nilai baru berlaku setelah reboot berikutnya. Untuk menghapusnya, tahan tombol PRG 3 detik saat gateway dinyalakan.",
    password: "Password Wi-Fi",
    code: "Kode akses dashboard",
    same: "Pakai password Wi-Fi sebagai kode akses",
    save: "Simpan akses",
    invalid: "Gunakan 8-63 karakter tanpa spasi.",
    saved: "Tersimpan. Reboot gateway, lalu sambung ulang dengan password baru.",
  },
};

export const validAccess = (value) => /^[\x21-\x7e]{8,63}$/.test(value);

export function AccessForm({ lang, command, busy }) {
  const t = text[lang] || text.en;
  const [password, setPassword] = useState("");
  const [code, setCode] = useState("");
  const [same, setSame] = useState(true);
  const [note, setNote] = useState("");
  const effectiveCode = same ? password : code;
  const ok = validAccess(password) && validAccess(effectiveCode);
  async function save(e) {
    e.preventDefault();
    if (!ok) return setNote(t.invalid);
    const done = await command({ type: "access", password, code: effectiveCode }, t.saved);
    if (done !== false) {
      setPassword("");
      setCode("");
      setNote(t.saved);
    }
  }
  return (
    <section className="panel access-form">
      <h2>{t.title}</h2>
      <p className="muted small">{t.help}</p>
      <form onSubmit={save}>
        <label className="field">
          <span>{t.password}</span>
          <input type="password" autoComplete="new-password" maxLength={63} value={password}
            onChange={(e) => setPassword(e.target.value)} />
        </label>
        <label className="field inline">
          <input type="checkbox" checked={same} onChange={(e) => setSame(e.target.checked)} /> {t.same}
        </label>
        {!same && (
          <label className="field">
            <span>{t.code}</span>
            <input type="password" autoComplete="new-password" maxLength={63} value={code}
              onChange={(e) => setCode(e.target.value)} />
          </label>
        )}
        <div className="actions">
          <button className="primary" disabled={busy || !ok}>{t.save}</button>
        </div>
        {note && <p className="small" role="status">{note}</p>}
      </form>
    </section>
  );
}
