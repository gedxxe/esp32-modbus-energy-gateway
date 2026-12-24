import test from "node:test";
import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import { JSDOM, VirtualConsole } from "jsdom";

// Exercises the generated production bundle against synthetic Gateway responses.
const html = await readFile(new URL("../dist/index.html", import.meta.url), "utf8");
const wait = (ms = 80) => new Promise((r) => setTimeout(r, ms));

test("Website tab installs credentials, saves station Wi-Fi and shows binding state without echoing secrets", async () => {
  const status = adaptiveStatus();
  status.accessConfigured = false;
  status.website = {
    online: true, state: "online", staConnected: true, credentialsConfigured: true, wifiConfigured: true,
    lastSync: 1765166400, lastForward: 1765166401, lastError: "ingest HTTP 409", skippedRecords: 2,
    lastRejectedEvent: "test_durable_event", lastRejectedCode: "EVENT_CONFLICT",
    quarantinedRecords: 3, lostRecords: 1, candidatesTruncated: true,
    pinnedSequence: 21, pinnedNode: 2, pinnedReason: "record_profile_mismatch",
    tls: {
      freeBeforeBytes: 71424, largestBeforeBytes: 25088, exchangeMinBytes: 17024,
      openAllocFailures: 1, openConnectFailures: 2, openCertificateFailures: 0,
      openTimeoutFailures: 3, lastMbedTlsCode: -0x6800,
    },
  };
  status.clients[0].website = {
    displayName: "Test feeder", location: "Test bench", deviceId: "dev_source",
    fingerprint: "mismatch", reportedFingerprint: "12345678", forwarding: "fingerprint_mismatch",
  };
  const posted = [];
  const inventory = {
    generation: 0xa1b2c3d4, profiles: [],
    positions: [{ position: 0, id: 2, assigned: true, label: "Test feeder" }, { position: 1, id: 3, assigned: false }],
  };
  const card = { device_id: "dev_candidate", display_name: "Available card", location: "Test floor" };
  const dom = new JSDOM(html, {
    url: "http://192.168.4.1/",
    runScripts: "dangerously",
    pretendToBeVisual: true,
    beforeParse(w) {
      w.TextEncoder = TextEncoder;
      w.fetch = async (path, options) => {
        let response = { queued: true };
        if (path === "/api/status") response = status;
        if (path === "/api/pairing") response = inventory;
        if (path === "/api/website/candidates") response = { candidates: [card] };
        if (path === "/api/command") {
          const command = JSON.parse(options.body);
          posted.push(command);
          if (command.type === "add_client") {
            inventory.positions[1].assigned = true;
            response.position = command.position;
          }
        }
        return { ok: true, json: async () => response };
      };
    },
  });
  const w = dom.window;
  const doc = w.document;
  const root = doc.getElementById("root");
  const press = (label) => [...root.querySelectorAll("button")].find((b) => b.textContent.trim() === label).click();
  const submit = (form) => form.dispatchEvent(new w.Event("submit", { bubbles: true, cancelable: true }));
  try {
    await wait(150);
    press("Website");
    await wait();
    assert.match(root.textContent, /Website connection/);
    assert.match(root.textContent, /2025-12-08 04:00:01 UTC/);
    assert.match(root.textContent, /ingest HTTP 409/);
    assert.match(root.textContent, /Rejected records2 · test_durable_event · EVENT_CONFLICT/);
    assert.match(root.textContent, /Quarantined records3Lost records1/);
    assert.match(root.textContent, /Record blocking outbox release#21 \/ node 2\s*\/ record_profile_mismatch/);
    assert.match(root.textContent, /Showing the first 16 candidates/);
    const tlsDetails = [...root.querySelectorAll("details")]
      .find((details) => details.querySelector("summary")?.textContent === "Local TLS diagnostics");
    assert.deepEqual([...tlsDetails.querySelectorAll("dd")].map((value) => value.textContent),
      ["71424 bytes", "25088 bytes", "17024 bytes", "1", "2", "0", "3", "-0x6800"]);
    const bearer = "A".repeat(43); // Public synthetic test value.
    const uploaded = { schema: 1, endpoint: "https://example.test/api/iot-gateway", gateway_id: "gw_test", bearer };
    const file = root.querySelector('input[type="file"]');
    Object.defineProperty(file, "files", { value: [new w.File([JSON.stringify(uploaded)], "gateway_credentials.json")] });
    submit(file.form);
    await wait();
    assert.deepEqual(posted[0], { ...uploaded, type: "website_credentials" });

    const ssid = root.querySelector('input[name="ssid"]');
    ssid.value = "Synthetic network";
    const password = root.querySelector('input[name="password"]');
    password.value = "public-test-value";
    submit(ssid.form);
    await wait();
    assert.deepEqual(posted[1], { type: "website_wifi", ssid: "Synthetic network", password: "public-test-value" });
    assert.equal(password.value, "");
    press("Sync now");
    await wait();
    assert.deepEqual(posted[2], { type: "website_sync" });
    assert.ok(!root.textContent.includes(bearer));
    assert.ok(!JSON.stringify(w.localStorage).includes(bearer));

    press("Connected clients");
    await wait();
    assert.match(root.textContent, /Test feederTest benchdev_source/);
    assert.match(root.textContent, /Mismatch12345678Fingerprint mismatch/);

    press("Provisioning");
    await wait();
    const cardPicker = [...root.querySelectorAll("select")].find((select) =>
      [...select.options].some((option) => option.value === card.device_id));
    assert.match(cardPicker.textContent, /Local label onlyAvailable card · Test floor/);
    cardPicker.value = card.device_id;
    cardPicker.dispatchEvent(new w.Event("change", { bubbles: true }));
    await wait();
    submit(cardPicker.form);
    await wait();
    assert.deepEqual(posted[3], {
      type: "add_client", position: 1, label: "", device_id: card.device_id, generation: inventory.generation,
    });
  } finally {
    w.close();
  }
});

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
    board: "Heltec WiFi LoRa 32 V3.4 (ESP32-S3, SX1262 863-928 MHz)",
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

test("pairing wizard enforces filter and CONFIRM, assigns a Client and streams its file", async () => {
  const status = adaptiveStatus();
  status.config.configured = false;
  status.config.population = 0;
  status.clients = [];
  const profiles = [
    { id: 1, name: "ID_920_923", low: 920063, high: 922937, minPower: -9, maxPower: 22,
      allowance: 10, eirp: 200, conducted: 1000, capacity: 128, capacityReason: "registry_limit", filter: true },
    { id: 2, name: "US_FCC_15_249", low: 902063, high: 927937, minPower: -9, maxPower: 22,
      allowance: 10, eirp: -13, conducted: 1000, capacity: 128, capacityReason: "registry_limit", filter: false },
  ];
  const positions = [];
  const calls = [];
  const downloads = [];
  const publicToken = "0123456789abcdef0123456789abcdef";
  const dom = new JSDOM(html, {
    url: "http://192.168.4.1/",
    runScripts: "dangerously",
    pretendToBeVisual: true,
    beforeParse(w) {
      w.TextEncoder = TextEncoder;
      w.URL.createObjectURL = () => "blob:pairing-test";
      w.URL.revokeObjectURL = () => {};
      w.HTMLAnchorElement.prototype.click = function () { downloads.push(this.download); };
      w.fetch = async (path, options) => {
        assert.equal(options.headers["X-Commissioning-Token"], publicToken);
        let body = status;
        if (path === "/api/pairing") body = { profiles, positions: [...positions], generation: 123, replacement: positions.length > 0 };
        if (path === "/api/command") {
          const command = JSON.parse(options.body);
          calls.push(command);
          if (command.type === "create_network") {
            status.result = { id: 29, done: true, ok: true };
            status.rebootRequired = true;
            for (let i = 0; i < command.capacity; i++) positions.push({ position: i, id: i + 2, assigned: false });
            body = { id: 29 };
          } else if (command.type === "add_client") {
            positions[0] = { ...positions[0], assigned: true, label: command.label };
            body = { position: 0 };
          } else if (command.type === "download_client") {
            return { ok: true, blob: async () => new w.Blob(["public-fixture-credential"]) };
          }
        }
        return { ok: true, json: async () => body };
      };
    },
  });
  try {
    const w = dom.window;
    const d = w.document;
    await wait();
    const setInput = (input, value) => {
      Object.getOwnPropertyDescriptor(w.HTMLInputElement.prototype, "value").set.call(input, value);
      input.dispatchEvent(new w.Event("input", { bubbles: true }));
    };
    setInput(d.querySelector("input"), publicToken);
    d.querySelector("form").dispatchEvent(new w.Event("submit", { bubbles: true, cancelable: true }));
    await wait();
    [...d.querySelectorAll("nav button")].find((b) => b.textContent.includes("Provisioning")).click();
    await wait();
    const button = (label) => [...d.querySelectorAll("button")].find((b) => b.textContent.trim() === label);
    const field = (label, kind) => [...d.querySelectorAll("label")].find((l) => l.textContent.startsWith(label)).querySelector(kind);
    const choose = (element, value) => {
      element.value = value;
      element.dispatchEvent(new w.Event("change", { bubbles: true }));
    };
    assert.equal(field("Regional profile", "select").value, "1");
    assert.equal(field("Frequency", "select").selectedOptions[0].textContent, "922.000 MHz");
    assert.equal(field("Antenna", "select").value, "30");
    assert.equal(field("Feeder", "select").value, "3");
    assert.equal(field("Client capacity", "select").value, "8");
    assert.equal(d.querySelector('input[type="checkbox"]:not(.airtime-waive input)').checked, false);
    assert.equal(button("Create network").disabled, true);
    choose(field("Regional profile", "select"), "2");
    await wait();
    assert.equal(field("Frequency", "select").value, "915000");
    assert.deepEqual([...field("TX power", "select").options].map((option) => option.value), ["-9", "-8", "-7", "-6", "-5"]);
    choose(field("Regional profile", "select"), "1");
    await wait();
    d.querySelector('input[type="checkbox"]:not(.airtime-waive input)').click();
    await wait();
    button("Create network").click();
    await wait(1400);
    assert.equal(calls[0].capacity, 8);
    assert.equal(calls[0].filter, true);
    assert.equal(calls[0].network, null);
    assert.match(d.getElementById("root").textContent, /Free \(not paired\)/);
    setInput(field("Client label", "input"), "Panel A");
    await wait();
    button("Add Client").click();
    await wait();
    button("Download Client file · client-2.csv").click();
    await wait();
    assert.deepEqual(downloads, ["client-2.csv"]);
    assert.deepEqual(calls[2], { type: "download_client", position: 0, generation: 123 });
    button("Create network").click();
    await wait();
    d.querySelector('input[type="checkbox"]:not(.airtime-waive input)').click();
    const confirm = field("CONFIRM", "input");
    setInput(confirm, "confirm");
    await wait();
    assert.equal(button("Create network").disabled, true);
    setInput(confirm, "CONFIRM");
    await wait();
    assert.equal(button("Create network").disabled, false);
    const stored = Object.keys(w.localStorage).map((key) => w.localStorage.getItem(key)).join(" ");
    assert.doesNotMatch(stored, /public-fixture-credential|Panel A|0123456789abcdef/);
    console.log("PASS pairing wizard DOM: defaults, RF filter, assignment, download, CONFIRM, and localStorage hygiene");
  } finally {
    dom.window.close();
  }
});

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
  // A Client without a meter is listed through its status heartbeat, never as a reading.
  Object.assign(status.clients[2], { contact: true, contactAgeMs: 90000, rssi: -60, snr: 9, lastKind: "station_status",
    lastReason: "status_accepted", status: { meterOnline: false, readingFresh: false, clockValid: false, httpsOnline: false, source: "none", count: 1, ageMs: 90000 } });
  await wait(3300);
  assert.equal(d.querySelectorAll(".pill.never").length, 0, "heartbeat Client counts as connected");
  assert.ok(text().includes("Heartbeat: no meter configured · clock not set"));
  click("Received data");
  await wait(150);
  assert.ok(calls.some((c) => c.path === "/api/records?after=0"));
  assert.ok(text().includes("2025-12-08 11:00:01 WIB"), "checkpoint capture time shown in WIB");
  assert.ok(text().includes("current not reported"), "missing current is not rendered as zero");
  assert.ok(text().includes("session 3"));
  assert.match(d.querySelector(".alert.airtime-wait").textContent, /First boot wait.*30:00/, "airtime boot-charge ETA shown");
  // Operator waiver: disabled until the attestation box is ticked, then posted.
  const waive = d.querySelector(".airtime-waive button");
  assert.ok(waive && waive.disabled, "waiver needs the attestation first");
  assert.match(d.querySelector(".airtime-waive").textContent, /not transmitted during the last 60 minutes/);
  d.querySelector(".airtime-waive input[type=checkbox]").click();
  await wait();
  assert.ok(!d.querySelector(".airtime-waive button").disabled);
  d.querySelector(".airtime-waive button").click();
  await wait();
  const waiver = calls.find((c) => c.path === "/api/command" && JSON.parse(c.options.body).type === "waive_airtime");
  assert.ok(waiver, "waiver command sent");
  assert.equal(JSON.parse(waiver.options.body).attestation, "SILENT_ONE_WINDOW");
  // A restored countdown after a frame was sent: wait shown, no waiver offered.
  Object.assign(status.airtime, { ledgerState: "restored", ledgerReason: "restored", bootChargeClearsInMs: 600000,
    persistedLeaseMs: 3800, ledgerWrites: 1, transmissions: 3 });
  await wait(3300);
  assert.match(d.querySelector(".alert.airtime-wait").textContent, /resumed from flash.*10:00/);
  assert.ok(!d.querySelector(".airtime-waive"), "no waiver after a transmission in this boot");
  status.airtime.bootChargeClearsInMs = 0;
  await wait(3300);
  assert.ok(!d.querySelector(".alert.airtime-wait"), "no banner once the next frame fits");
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
  const activePanel = d.querySelector(".active-network");
  assert.ok(activePanel && activePanel.textContent.includes("915.000 MHz") && activePanel.textContent.includes("US_FCC_15_247"),
    "active network shows the saved profile and frequency, not form defaults");
  const area = d.querySelector("textarea");
  Object.getOwnPropertyDescriptor(w.HTMLTextAreaElement.prototype, "value").set.call(area, "key,type,encoding,value\nalora_sec,namespace,,\n");
  area._valueTracker?.setValue("");
  area.dispatchEvent(new w.Event("input", { bubbles: true }));
  await wait();
  [...d.querySelectorAll("button")].find((b) => b.textContent.includes("Verify and save")).click();
  await wait();
  const sent = calls.find((c) => c.path === "/api/command" && JSON.parse(c.options.body).type !== "waive_airtime");
  assert.ok(sent && JSON.parse(sent.options.body).type === "provision");
  assert.equal(d.querySelector("textarea").value, "", "credential text cleared after submit");
  assert.deepEqual(errors, []);
  w.close();
});

test("the release covers only the downloaded CSV and stops before a record that could not be read", async () => {
  const status = adaptiveStatus();
  status.accessConfigured = false;
  let stored = [1, 2].map((sequence) => ({ ...records[0], sequence }));
  const released = [];
  const files = [];
  const dom = new JSDOM(html, {
    url: "http://192.168.4.1/",
    runScripts: "dangerously",
    pretendToBeVisual: true,
    beforeParse(w) {
      w.Blob = class { constructor(parts) { files.push(parts.join("")); } };
      w.URL.createObjectURL = () => "blob:records";
      w.URL.revokeObjectURL = () => {};
      w.HTMLAnchorElement.prototype.click = () => {};
      w.fetch = async (path, options) => {
        let body = status;
        if (path === "/api/pairing") body = { profiles: [], positions: [], generation: 0, replacement: false };
        if (path === "/api/command") { released.push(JSON.parse(options.body)); body = { id: 42 }; }
        if (path.startsWith("/api/records")) {
          const after = Number(path.split("after=")[1]);
          body = { online: true, lastSequence: stored.at(-1).sequence, consumed: 0, oldest: 1, records: stored.filter((r) => r.sequence > after) };
        }
        return { ok: true, json: async () => body, text: async () => "" };
      };
    },
  });
  const d = dom.window.document;
  try {
    await wait(150);
    [...d.querySelectorAll("nav button")].find((b) => b.textContent.includes("Received data")).click();
    await wait(150);
    const button = (label) => [...d.querySelectorAll("button")].find((b) => b.textContent.includes(label));
    const release = () => button("Mark downloaded records");
    assert.ok(release().disabled, "nothing was downloaded yet");
    button("Download CSV").click();
    await wait();
    assert.ok(!release().disabled);
    // Record 3 arrives after the download and is loaded by the page itself.
    stored = [...stored, { ...records[0], sequence: 3 }];
    status.storage.lastSequence = 3;
    await wait(3300);
    assert.ok([...d.querySelectorAll("tbody tr td:first-child")].some((c) => c.textContent === "3"), "record 3 is shown");
    release().click();
    await wait();
    assert.deepEqual(released, [{ type: "consume", upTo: 2 }]);
    status.storage.consumed = 2;
    await wait(3300);
    assert.ok(release().disabled, "the CSV holds nothing more to release");
    // Record 4 cannot be read. The page names it and the release stops before it.
    stored = [stored[0], stored[1], stored[2], { sequence: 4, unread: true }, { ...records[0], sequence: 5 }];
    button("Load newer records").click();
    await wait(150);
    assert.match(d.querySelector(".panel .alert.error").textContent, /could not read/);
    assert.match(d.querySelector(".panel .alert.error").textContent, /: 4$/);
    button("Download CSV").click();
    await wait();
    assert.deepEqual(files.at(-1).trim().split("\n").slice(1).map((line) => Number(line.split(",")[0])), [1, 2, 3, 5]);
    release().click();
    await wait();
    assert.deepEqual(released.at(-1), { type: "consume", upTo: 3 });
    // The next load reads it, so the gap closes.
    stored[3] = { ...records[0], sequence: 4 };
    button("Load newer records").click();
    await wait(150);
    assert.ok(!d.querySelector(".panel .alert.error"));
    button("Download CSV").click();
    await wait();
    release().click();
    await wait();
    assert.deepEqual(released.at(-1), { type: "consume", upTo: 5 });
  } finally {
    dom.window.close();
  }
});

test("first setup: open gateway skips login, warns, and saves a permanent password", async () => {
  const status = adaptiveStatus();
  status.accessConfigured = false;
  const calls = [];
  const dom = new JSDOM(html, {
    url: "http://192.168.4.1/",
    runScripts: "dangerously",
    pretendToBeVisual: true,
    beforeParse(w) {
      w.fetch = async (path, options) => {
        calls.push({ path, options });
        let body = status;
        if (path === "/api/pairing") body = { profiles: [], positions: [], generation: 0, replacement: false };
        if (path === "/api/command") body = { id: 41 };
        return { ok: true, json: async () => body, text: async () => "" };
      };
    },
  });
  const w = dom.window;
  const d = w.document;
  try {
    await wait(150);
    const root = () => d.getElementById("root").textContent;
    assert.ok(root().includes("ADAPTIVE-LORA"), "no login form in first setup");
    assert.match(root(), /The Gateway is NOT PROTECTED/);
    [...d.querySelectorAll("nav button")].find((b) => b.textContent.includes("Provisioning")).click();
    await wait();
    const form = d.querySelector(".access-form form");
    assert.ok(form, "access form rendered");
    const input = form.querySelector('input[type="password"]');
    const set = (value) => {
      Object.getOwnPropertyDescriptor(w.HTMLInputElement.prototype, "value").set.call(input, value);
      input.dispatchEvent(new w.Event("input", { bubbles: true }));
    };
    set("short");
    await wait();
    assert.ok(form.querySelector("button.primary").disabled, "fewer than 8 characters refused");
    set("factory-pass-01");
    await wait();
    form.dispatchEvent(new w.Event("submit", { bubbles: true, cancelable: true }));
    await wait();
    const sent = calls.find((c) => c.path === "/api/command");
    assert.deepEqual(JSON.parse(sent.options.body), { type: "access", password: "factory-pass-01", code: "factory-pass-01" });
    assert.equal(input.value, "", "password cleared after saving");
    assert.equal(w.localStorage.length, 0, "nothing kept in the browser");
  } finally {
    w.close();
  }
});

test("an offline outbox asks for a copy and a restart before any erase, in both languages", async () => {
  const status = adaptiveStatus();
  status.accessConfigured = false;
  status.storage = { ...status.storage, online: false, error: "outbox_open_failed" };
  const dom = new JSDOM(html, {
    url: "http://192.168.4.1/",
    runScripts: "dangerously",
    pretendToBeVisual: true,
    beforeParse(w) {
      w.TextEncoder = TextEncoder;
      w.fetch = async () => ({ ok: true, json: async () => status });
    },
  });
  const d = dom.window.document;
  const advice = () => [...d.querySelectorAll(".alert.error")].find((a) => a.textContent.includes("outbox_open_failed")).textContent;
  try {
    await wait(150);
    assert.match(advice(), /save a copy.*restart.*erase deletes the stored records/i);
    [...d.querySelectorAll("button")].find((b) => b.textContent === "EN / ID").click();
    await wait();
    assert.match(advice(), /salinan flash.*mulai ulang.*menghapus record yang tersimpan/i);
  } finally {
    dom.window.close();
  }
});

test("the login waits for the limit of wrong codes, and a signed-in page goes back to the form when its code is refused", async () => {
  const status = adaptiveStatus();
  const calls = [];
  let answer = "wait";
  const reply = (code, body, headers = {}) => ({
    ok: code === 200, status: code, headers: { get: (name) => headers[name] ?? null },
    json: async () => body, text: async () => String(body),
  });
  const dom = new JSDOM(html, {
    url: "http://192.168.4.1/",
    runScripts: "dangerously",
    pretendToBeVisual: true,
    beforeParse(w) {
      w.TextEncoder = TextEncoder;
      w.fetch = async (path, options) => {
        calls.push({ path, headers: options.headers });
        if (!options.headers["X-Commissioning-Token"] || answer === "refuse") return reply(401, "code required");
        if (answer === "wait") {
          answer = "accept";
          return reply(429, "Wait 1 s", { "Retry-After": "1" });
        }
        if (path !== "/api/status") return reply(200, { profiles: [], positions: [], generation: 0, replacement: false });
        return reply(200, status, { "X-Gateway-Session": "0123456789abcdef" });
      };
    },
  });
  const w = dom.window;
  const d = w.document;
  try {
    await wait(100);
    const input = d.querySelector('input[type="password"]');
    Object.getOwnPropertyDescriptor(w.HTMLInputElement.prototype, "value").set.call(input, "test-code");
    input.dispatchEvent(new w.Event("input", { bubbles: true }));
    await wait();
    d.querySelector("form").dispatchEvent(new w.Event("submit", { bubbles: true, cancelable: true }));
    await wait();
    assert.match(d.querySelector('[role="alert"]').textContent, /in 1 s/);
    assert.ok(d.querySelector("button.primary").disabled, "one login at a time");
    await wait(1200);
    assert.match(d.getElementById("root").textContent, /ADAPTIVE-LORA/, "logged in without another click");
    await wait(3300);
    const polls = calls.filter((c) => c.path === "/api/status" && c.headers["X-Commissioning-Token"]);
    assert.equal(polls.at(-1).headers["X-Gateway-Session"], "0123456789abcdef");
    answer = "refuse";
    await wait(3300);
    assert.ok(d.querySelector(".login form"), "back at the form");
    const count = calls.length;
    await wait(3300);
    assert.equal(calls.length, count, "a refused code is not repeated");
    assert.equal(w.localStorage.length + w.sessionStorage.length, 0);
  } finally {
    w.close();
  }
});
