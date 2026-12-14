// One bounded attempt. A dropped Wi-Fi frame or a reset socket surfaces as a
// plain TypeError ("Failed to fetch"); report it in words the operator can act on.
async function request(token, path, body, timeoutMs = 12000) {
  const abort = typeof AbortController === "function" ? new AbortController() : null;
  const timer = abort ? setTimeout(() => abort.abort(), timeoutMs) : null;
  let r;
  try {
    r = await fetch(path, {
      method: body ? "POST" : "GET",
      cache: "no-store",
      headers: {
        "X-Commissioning-Token": token,
        ...(body ? { "Content-Type": "application/json" } : {}),
      },
      ...(body ? { body: JSON.stringify(body) } : {}),
      ...(abort ? { signal: abort.signal } : {}),
    });
  } catch (e) {
    const error = new Error("Gateway not reachable. Check that this device is still on the gateway Wi-Fi.");
    error.network = true;
    throw error;
  } finally {
    if (timer) clearTimeout(timer);
  }
  if (!r.ok)
    throw new Error(
      r.status === 401
        ? "Access code rejected. Check Serial Monitor OUTPUT."
        : await r.text(),
    );
  return r;
}
export async function api(token, path, body) {
  return (await request(token, path, body)).json();
}
export async function downloadClient(token, position, id, generation) {
  const r = await request(token, "/api/command", { type: "download_client", position, generation });
  const url = URL.createObjectURL(await r.blob());
  const link = document.createElement("a");
  link.href = url;
  link.download = `client-${id}.csv`;
  document.body.appendChild(link);
  link.click();
  link.remove();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}
export function age(ms) {
  if (ms == null) return "—";
  if (ms < 1000) return "<1s";
  if (ms < 60000) return `${Math.floor(ms / 1000)}s`;
  return `${Math.floor(ms / 60000)}m`;
}
export function utc(t) {
  return t
    ? new Date(t * 1000)
        .toISOString()
        .replace("T", " ")
        .replace(".000Z", " UTC")
    : "UTC unavailable";
}
export function fresh(n) {
  return (
    n.session &&
    n.hasLive &&
    n.live.flags & 1 &&
    n.receiveAge + n.live.sampleAge <= 15000
  );
}
