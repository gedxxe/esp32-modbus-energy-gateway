import test from "node:test";
import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import { JSDOM, VirtualConsole } from "jsdom";

// Exercises the generated production bundle (dist/index.html) against a
// synthetic Adaptive Gateway /api/status. Simulated data, not RF evidence.
const html = await readFile(new URL("../dist/index.html", import.meta.url), "utf8");
const wait = (ms = 80) => new Promise((r) => setTimeout(r, ms));

function adaptiveStatus() {
  const client = (position, id, extra) => ({
    position,
    id,
    contact: false,
    lastKind: "none",
    lastReason: "none",
    counts: { offers: 0, acknowledged: 0, refused: 0, durableStored: 0, duplicates: 0, conflicts: 0, invalid: 0, telemetry: 0, stale: 0 },
    ...extra,
  });
  return {
    stack: "adaptive",
    board: "Heltec WiFi LoRa 32 V3.4 (ESP32-S3, SX1262 915 MHz)",
    firmware: "0.4.0-adaptive.1",
    adaptiveLoRa: "0.3.0-alpha.1",
    upstreamCommit: "c95ee94bd9d8a8faf2d600e053f406cc01cbeabe",
    clientCommit: "6a9ad29f954b203cb22b253547893d3899b95be8",
    wire: 7,
    schedule: 4,
    scheduler: "FRESHNESS",
    state: "ONLINE",
    error: "",
    radioCode: 0,
    radioRestarts: 0,
    radioInitAttempts: 1,
    rebootRequired: false,
    uptimeMs: 3600000,
    gaugeMaxDefault: 50,
    config: {
      configured: true, profileBound: true, network: 7, gateway: 1, population: 3, generation: "a1b2c3d4",
      frequencyKhz: 915000, txPowerDbm: 14, payloadCeiling: 32, region: "US_FCC_15_247", bandwidthKhz: 125,
      controlSf: 9, syncWord: 18, preamble: 8, dataSfMin: 7, dataSfMax: 10, codingRate: 5,
    },
    link: { frame: 240, session: 3, rxPackets: 90, authenticated: 88, data: 40, applicationAccepted: 30, applicationRefused: 10 },
    sink: { offers: 40, acknowledged: 30, refused: 10, queued: 10, durableStored: 10, durableDuplicates: 10 },
    storage: { mounted: true, online: true, capacity: 2048, stored: 2, unconsumed: 2, lastSequence: 2, consumed: 0 },
    resources: { freeInternal: 120000, largestInternal: 60000, minimumInternal: 90000, psram: false, resetReason: "POWER_ON", bootCount: 1 },
    airtime: { limited: true, windowS: 3600, limitMs: 36000, usedMs: 36000, availableMs: 0, bootChargeClearsInMs: 1800000, txMs: 0, transmissions: 0, refused: 0, framesDeferred: 0, ledgerState: "fallback", ledgerReason: "missing", persistedLeaseMs: 0, ledgerWrites: 0 },
    result: { id: 0, done: false, ok: false, message: "" },
    clients: [
      client(0, 2, {
        contact: true, contactAgeMs: 4000, rssi: -71.5, snr: 6.25, dataSf: 8, dataAgeMs: 4000,
        lastKind: "power_telemetry", lastReason: "telemetry_accepted",
        telemetry: { profile: 7, profileKey: "schneider-pm5100-dr", boot: 2147483649, sequence: 12, captured: 1796145327, energyKwh: 412691.5, currentA: null, ageMs: 4000 },
        checkpoint: { profile: 7, day: 20430, index: 3, target: 1765166400, started: 1765166400, captured: 1765166401, energyKwh: 412600.25, ageMs: 600000 },
      }),
      client(1, 3, {
        contact: true, contactAgeMs: 9000, rssi: -88, snr: -2.5, dataSf: 10, dataAgeMs: 9000,
        lastKind: "gas_hourly", lastReason: "durable_verified_ack",
        gas: { day: 20430, hour: 9, hourStart: 1765184400, started: 1765184401, captured: 1765184402, totalNm3: 98765.43, temperatureC: 31.25, pressureKpa: null, actualM3h: 14.5, standardNm3h: 11.75, ageMs: 9000 },
      }),
      client(2, 4, {}),
    ],
  };
}

const records = [
  {
    sequence: 1, client: 2, session: 3, uptimeS: 3000, bytes: "4d01", kind: "power_checkpoint", day: 20430, index: 3,
    started: 1765166400, captured: 1765166401, profile: 7, profileKey: "schneider-pm5100-dr",
    profileName: "Schneider PM5110 (D+R kWh)", target: 1765166400, energyKwh: 412600.25,
  },
  {
    sequence: 2, client: 3, session: 3, uptimeS: 3500, bytes: "4d01", kind: "gas_hourly", day: 20430, index: 9,
    started: 1765184401, captured: 1765184402, hourStart: 1765184400, totalNm3: 98765.43, temperatureC: 31.25,
    pressureKpa: null, actualM3h: 14.5, standardNm3h: 11.75,
  },
];

test("adaptive console lists connected Clients, data timestamps and the Client-style flow gauge", async () => {
  const errors = [];
  const calls = [];
  const status = adaptiveStatus();
  const vc = new VirtualConsole();
  vc.on("jsdomError", (e) => errors.push(e.message));
  const dom = new JSDOM(html, {
    url: "http://192.168.4.1/",
    runScripts: "dangerously",
    virtualConsole: vc,
    pretendToBeVisual: true,
    beforeParse(w) {
      w.fetch = async (path, options) => {
        calls.push({ path, options });
        const body =
          path === "/api/status"
            ? status
            : path.startsWith("/api/records")
              ? { online: true, lastSequence: 2, consumed: 0, oldest: 1, records: path.endsWith("after=0") ? records : [] }
              : { id: 7 };
        return { ok: true, json: async () => body, text: async () => "" };
      };
    },
  });
  const w = dom.window;
  const d = w.document;
  await wait();
  const input = d.querySelector("input");
  Object.getOwnPropertyDescriptor(w.HTMLInputElement.prototype, "value").set.call(input, "0123456789abcdef0123456789abcdef");
  input._valueTracker?.setValue("");
  input.dispatchEvent(new w.Event("input", { bubbles: true }));
  d.querySelector("form").dispatchEvent(new w.Event("submit", { bubbles: true, cancelable: true }));
  await wait();
  // Only the rendered UI: body.textContent would also contain the bundled script source.
  const text = () => d.getElementById("root").textContent;
  assert.ok(text().includes("ADAPTIVE-LORA"), "adaptive console rendered");
  assert.ok(text().includes("Heltec V3.4") && !text().includes("ESP32-C3"));
  assert.ok(text().includes("FRESHNESS") && text().includes("Wire v7"));
  // Connection state per registry position: two authenticated, one never heard.
  assert.equal(d.querySelectorAll(".pill.online").length, 2);
  assert.equal(d.querySelectorAll(".pill.never").length, 1);
  const click = (label) => [...d.querySelectorAll("nav button")].find((b) => b.textContent.includes(label)).click();
  click("Connected clients");
  await wait();
  assert.match(text(), /-71\.5 dBm \/ 6\.[23] dB/);
  assert.ok(text().includes("SF10"));
  click("Received data");
  await wait(150);
  assert.ok(calls.some((c) => c.path === "/api/records?after=0"));
  assert.ok(text().includes("2025-12-08 11:00:01 WIB"), "checkpoint capture time shown in WIB");
  assert.ok(text().includes("current not reported"), "missing current is not rendered as zero");
  assert.ok(text().includes("session 3"));
  assert.match(d.querySelector(".alert.airtime-wait").textContent, /First boot wait.*30:00/, "airtime boot-charge ETA shown");
  Object.assign(status.airtime, { ledgerState: "restored", ledgerReason: "restored", bootChargeClearsInMs: 0,
    persistedLeaseMs: 3800, ledgerWrites: 1 });
  await wait(1200);
  assert.match(d.querySelector(".alert.airtime-wait").textContent, /restored from flash/);
  assert.ok(!text().includes("The gateway restarted"), "no reset warning after a single cold boot");
  click("Power meters");
  await wait(150);
  const odometers = [...d.querySelectorAll(".kwh-meter .odometer")];
  assert.equal(odometers.length, 1, "one kWh meter for the one power Client");
  assert.equal(odometers[0].getAttribute("aria-label"), "412,691.500");
  assert.equal(d.querySelectorAll(".kwh-meter .odo-digit").length, 9);
  assert.match(d.querySelector(".kwh-meter").textContent, /91[.,]250 kWh/, "energy since the last checkpoint of the same profile");
  assert.ok(d.querySelector(".kwh-meter").textContent.includes("current not reported"));
  click("Flow meters");
  await wait();
  assert.ok(d.querySelector(".flow-gauge"), "flow gauge rendered");
  assert.equal(d.querySelector(".flow-readout output").textContent.replace(/[^0-9]/g, ""), "1175");
  assert.match(d.querySelector(".flow-level").getAttribute("stroke-dasharray"), /^23\.5/);
  assert.ok(d.querySelector(".flow-process").textContent.includes("—"), "missing pressure stays missing");
  click("Provisioning");
  await wait();
  const area = d.querySelector("textarea");
  Object.getOwnPropertyDescriptor(w.HTMLTextAreaElement.prototype, "value").set.call(area, "key,type,encoding,value\nalora_sec,namespace,,\n");
  area._valueTracker?.setValue("");
  area.dispatchEvent(new w.Event("input", { bubbles: true }));
  await wait();
  [...d.querySelectorAll("button")].find((b) => b.textContent.includes("Verify and save")).click();
  await wait();
  const sent = calls.find((c) => c.path === "/api/command");
  assert.ok(sent && JSON.parse(sent.options.body).type === "provision");
  assert.equal(d.querySelector("textarea").value, "", "credential text cleared after submit");
  assert.deepEqual(errors, []);
  w.close();
});
