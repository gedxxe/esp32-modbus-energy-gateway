import React from "react";
import { Empty } from "./ui.jsx";

// Rolling odometer: every digit is a 0-9 strip moved with a CSS transform
// (no animation library), so only accepted numeric values animate and a
// missing value stays "—". Honors prefers-reduced-motion through CSS.
export function RollingNumber({ value, decimals = 3 }) {
  if (value == null || !Number.isFinite(value)) return <span className="odometer missing">—</span>;
  const text = value.toLocaleString("en-US", { minimumFractionDigits: decimals, maximumFractionDigits: decimals });
  const chars = [...text];
  return (
    <span className="odometer" aria-label={text} data-value={text}>
      {chars.map((ch, i) => {
        const key = chars.length - i;  // Stable from the right, so digits roll in place.
        if (!/\d/.test(ch))
          return (
            <span className="odo-sep" key={`s${key}`} aria-hidden="true">
              {ch}
            </span>
          );
        return (
          <span className="odo-digit" key={`d${key}`} aria-hidden="true">
            <span className="odo-strip" style={{ transform: `translateY(-${Number(ch) * 10}%)` }}>
              {"0123456789".split("").map((d) => (
                <span key={d}>{d}</span>
              ))}
            </span>
          </span>
        );
      })}
    </span>
  );
}

export function PowerMeters({ clients, records, w, fmt, wib, ageText }) {
  const power = clients.filter((c) => c.telemetry || c.checkpoint);
  if (!power.length) return <Empty text={w.noPower} detail="" />;
  return (
    <div className="power-grid">
      {power.map((c) => {
        const live = c.telemetry;
        const cp = c.checkpoint;
        // A difference is shown only for the same meter profile and a live
        // reading captured after the checkpoint; otherwise it is not meaningful.
        const delta =
          live && cp && live.profile === cp.profile && live.captured >= cp.captured &&
          Number.isFinite(live.energyKwh) && Number.isFinite(cp.energyKwh)
            ? live.energyKwh - cp.energyKwh
            : null;
        const history = records.filter((r) => r.client === c.id && r.kind === "power_checkpoint").slice(-10).reverse();
        const shown = live && Number.isFinite(live.energyKwh) ? live : cp;
        return (
          <section className="kwh-meter" key={c.id} aria-label={`${w.power} · ${w.client} ${c.id}`}>
            <header>
              <h2>
                {w.client} #{c.id}
              </h2>
              <span className="muted small">{shown?.profileName || shown?.profileKey || ""}</span>
            </header>
            <div className="kwh-display">
              <RollingNumber value={shown?.energyKwh} />
              <span className="kwh-unit">kWh</span>
            </div>
            <p className="kwh-caption">
              {shown === live && live ? (
                <>
                  {w.energyLive} · {w.captured} {wib(live.captured)} · {w.received} {ageText(live.ageMs, w)}
                  <br />
                  {w.current}: {live.currentA == null ? w.noCurrent : `${fmt(live.currentA, 2)} A`}
                </>
              ) : (
                <>
                  {w.lastCheckpoint} · {w.captured} {cp ? wib(cp.captured) : "—"}
                </>
              )}
            </p>
            <dl className="facts">
              <dt>{w.lastCheckpoint}</dt>
              <dd className="mono">{cp ? `${fmt(cp.energyKwh)} kWh · #${cp.index} · ${wib(cp.captured)}` : "—"}</dd>
              <dt>{w.sinceCheckpoint}</dt>
              <dd className="mono">{delta == null ? "—" : `${fmt(delta)} kWh`}</dd>
            </dl>
            {history.length > 0 && (
              <details>
                <summary>
                  {w.checkpoints} ({history.length})
                </summary>
                <ul className="checkpoint-list">
                  {history.map((r) => (
                    <li key={r.sequence} className="mono small">
                      {wib(r.captured)} · #{r.index} · {fmt(r.energyKwh)} kWh
                    </li>
                  ))}
                </ul>
              </details>
            )}
          </section>
        );
      })}
    </div>
  );
}
