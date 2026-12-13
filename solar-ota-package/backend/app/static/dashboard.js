/* Solar Disconnect dashboard. No secrets here: login sets an HttpOnly cookie.
   All dynamic text is inserted with textContent (never innerHTML). */
(function () {
  "use strict";
  var $ = function (id) { return document.getElementById(id); };
  var FINAL = { CONFIRMED: 1, FAILED: 1, PUBLISH_FAILED: 1 };
  var S = { lastSent: null, trackedDone: null, deviceId: null, health: null, tracked: null, timers: [], expiryGraceMs: 8000 };

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = text;
    return e;
  }
  function fmtTime(sec) {
    if (sec === null || sec === undefined) return "–";
    return new Date(sec * 1000).toLocaleString([], { hour12: false });
  }
  function fmtAge(s) {
    if (s === null || s === undefined) return "";
    if (s < 90) return s + " s ago";
    if (s < 5400) return Math.round(s / 60) + " min ago";
    return Math.round(s / 3600) + " h ago";
  }

  async function api(path, opts) {
    opts = opts || {};
    var init = { method: opts.method || "GET", credentials: "same-origin", headers: {} };
    if (opts.body !== undefined) {
      init.headers["Content-Type"] = "application/json";
      init.body = JSON.stringify(opts.body);
    }
    var r = await fetch(path, init);
    var data = null;
    try { data = await r.json(); } catch (e) { /* non-JSON */ }
    if (r.status === 401 && path.indexOf("/api/auth/") !== 0) { showLogin(); throw new Error("login required"); }
    return { status: r.status, data: data };
  }

  /* ---------------- login / session ---------------- */
  function stopTimers() { S.timers.forEach(clearInterval); S.timers = []; }
  function showLogin(note) {
    stopTimers();
    $("app-view").hidden = true; $("logout-btn").hidden = true; $("login-view").hidden = false;
    $("login-msg").textContent = note || "";
    $("login-msg").className = "msg err";
  }
  async function showApp() {
    $("login-view").hidden = true; $("app-view").hidden = false; $("logout-btn").hidden = false;
    var d = await api("/api/devices");
    if (!d.data || !d.data.devices || !d.data.devices.length) { return; }
    S.deviceId = d.data.devices[0].device_id;
    $("dev-id").textContent = S.deviceId; $("confirm-dev").textContent = S.deviceId;
    refreshAll();
    stopTimers();
    S.timers.push(setInterval(refreshDevice, 3000));
    S.timers.push(setInterval(refreshHistory, 4000));
    S.timers.push(setInterval(refreshTracked, 1000));
  }
  $("login-form").addEventListener("submit", async function (ev) {
    ev.preventDefault();
    var r = await api("/api/auth/login", { method: "POST", body: { password: $("pw").value } });
    $("pw").value = "";
    if (r.status === 200) { showApp(); }
    else { $("login-msg").className = "msg err"; $("login-msg").textContent = (r.data && r.data.detail) || "Login failed"; }
  });
  $("logout-btn").addEventListener("click", async function () { await api("/api/auth/logout", { method: "POST" }); showLogin(); });

  /* ---------------- backend health pill + banner ---------------- */
  async function refreshHealth() {
    var pill = $("backend-pill");
    try {
      var r = await fetch("/api/health"); var h = await r.json(); S.health = h;
      var ok = h.status === "ok";
      pill.className = "pill " + (ok ? "pill-ok" : "pill-warn");
      pill.textContent = ok ? "backend + MQTT ok" : "backend degraded: MQTT " + h.mqtt;
      pill.title = h.mqtt_last_error || "";
    } catch (e) { pill.className = "pill pill-bad"; pill.textContent = "backend unreachable"; S.health = null; }
    updateControls();
  }
  function updateControls() {
    var h = S.health, enabled = !!(h && h.commands && h.commands.publish_enabled);
    var mqttUp = !!(h && h.mqtt === "connected");
    $("btn-on").disabled = $("btn-off").disabled = !(enabled && mqttUp);
    if (h && h.commands) $("validity").textContent = h.commands.validity_seconds;
    var b = $("banner");
    if (!h) { b.hidden = false; b.className = "banner bad"; b.textContent = "Backend unreachable."; }
    else if (!enabled) { b.hidden = false; b.className = "banner warn"; b.textContent = "Command publishing is DISABLED on the server (COMMAND_PUBLISH_ENABLED=false). Controls are off."; }
    else if (!mqttUp) { b.hidden = false; b.className = "banner warn"; b.textContent = "Backend is not connected to the MQTT broker; commands cannot be sent."; }
    else { b.hidden = true; }
  }

  /* ---------------- device panel ---------------- */
  async function refreshDevice() {
    refreshHealth();
    if (!S.deviceId) return;
    var r = await api("/api/devices/" + S.deviceId);
    if (r.status !== 200) return;
    var d = r.data, st = d.state, link = d.link;
    var conn = $("conn-pill");
    var hbAge = link.last_heartbeat ? link.last_heartbeat.age_s : null;
    if (link.mqtt_status === "online" && (hbAge === null || hbAge > 90)) {
      conn.className = "pill pill-warn"; conn.textContent = "ONLINE (no recent heartbeat)";
    } else if (link.mqtt_status === "online") { conn.className = "pill pill-ok"; conn.textContent = "ONLINE"; }
    else if (link.mqtt_status === "offline") { conn.className = "pill pill-bad"; conn.textContent = "OFFLINE"; }
    else { conn.className = "pill pill-unknown"; conn.textContent = "UNKNOWN"; }
    var hbAge = link.last_heartbeat ? link.last_heartbeat.age_s : null;
    if (link.mqtt_status === "online" && hbAge !== null && hbAge > 100) {
      // The broker keeps "online" until the MQTT keepalive times out; the device
      // sends a heartbeat every ~30 s, so a long silence means it may be unreachable.
      conn.className = "pill pill-warn"; conn.textContent = "ONLINE? no heartbeat";
    }
    $("conn-detail").textContent = link.mqtt_status_at ? "broker status since " + fmtTime(link.mqtt_status_at) +
      (link.mqtt_status_retained ? " (retained)" : "") : "no status received";
    var a = $("actual");
    var ra = d.reported_actual_state || {};
    var actual = ra.value || null;
    a.textContent = actual || "?";
    a.className = "bigstate " + (actual === "ON" ? "on" : actual === "OFF" ? "off" : "unknown");
    var fr = { no_data: "no state received yet", retained_last_known: "last known (retained, may be old)",
               live: "live" + (st && st.age_s !== null ? " · " + fmtAge(st.age_s) : ""),
               stale: "STALE · " + (st && st.age_s !== null ? fmtAge(st.age_s) : "") };
    $("fresh").textContent = (ra.source === "command_event"
      ? "from device result of " + ra.command_id + " · " + fmtAge(Math.max(0, Math.round(d.server_time - ra.at)))
      : (fr[d.state_freshness] || d.state_freshness));
    $("f-desired").textContent = (st && st.desired_state) || "–";
    $("f-result").textContent = (st && st.last_result) || "–";
    $("f-lastcmd").textContent = (st && st.last_command_id) || "–";
    $("f-signal").textContent = st && (st.csq !== null || st.rssi_dbm !== null)
      ? "CSQ " + (st.csq === null ? "–" : st.csq) + " · " + (st.rssi_dbm === null ? "–" : st.rssi_dbm + " dBm") : "–";
    $("f-uptime").textContent = st ? (st.uptime_s === null ? "–" : st.uptime_s + " s") + " / boot " + (st.boot_count === null ? "–" : st.boot_count) : "–";
    var hb = link.last_heartbeat;
    $("f-hb").textContent = hb ? fmtAge(hb.age_s) : "none received";
  }

  /* ---------------- sending ---------------- */
  function setMsg(text, kind) { var m = $("send-msg"); m.textContent = text; m.className = "msg " + (kind || ""); }
  async function sendCommand(state) {
    $("btn-on").disabled = $("btn-off").disabled = true;
    setMsg("Sending " + state + " …");
    try {
      var r = await api("/api/devices/" + S.deviceId + "/commands", { method: "POST", body: { desired_state: state } });
      var d = r.data || {};
      if (d.command_id) { S.tracked = d.command_id; S.lastSent = d.command_id; renderTracked(d); }
      if (r.status === 202) setMsg("Command " + d.command_id + " accepted. Waiting for the device …", "okk");
      else if (r.status === 403) setMsg("Publishing is disabled on the server; nothing was sent.", "err");
      else if (r.status === 503) setMsg("Not sent: " + (d.error || "MQTT not connected"), "err");
      else if (r.status === 502) setMsg("Broker refused the publish: " + (d.error || ""), "err");
      else setMsg("Error " + r.status + ": " + (d.detail || ""), "err");
    } catch (e) { if (e.message !== "login required") setMsg("Request failed: " + e.message, "err"); }
    updateControls(); refreshHistory();
  }
  $("btn-on").addEventListener("click", function () { sendCommand("ON"); });
  $("btn-off").addEventListener("click", function () {
    var dlg = $("confirm-off");
    dlg.returnValue = "";
    dlg.addEventListener("close", function once() {
      dlg.removeEventListener("close", once);
      if (dlg.returnValue === "ok") sendCommand("OFF");
    });
    if (dlg.showModal) dlg.showModal(); else if (window.confirm("Send OFF to " + S.deviceId + "?")) sendCommand("OFF");
  });

  /* ---------------- lifecycle tracker ---------------- */
  var STEPS = [
    ["rest_request_received", "Requested (REST)"], ["mqtt_publish_handed_off", "Published by backend"],
    ["broker_puback", "Broker accepted (PUBACK)"], ["device_ack", "Device ACK"],
    ["device_executed", "Device executed"], ["device_confirmed", "Device confirmed"]
  ];
  async function refreshTracked() {
    if (!S.tracked || S.trackedDone === S.tracked) return;
    var r = await api("/api/commands/" + S.tracked);
    if (r.status === 200) renderTracked(r.data);
  }
  function renderTracked(c) {
    $("track-empty").hidden = true; $("steps").hidden = false; $("track-summary").hidden = false;
    $("track-id").textContent = c.command_id + " · " + c.desired_state;
    var st = c.stages, ol = $("steps"); ol.textContent = "";
    var final = !!FINAL[c.status], failed = c.status === "FAILED", pubFailed = c.status === "PUBLISH_FAILED";
    var expired = Date.now() / 1000 > c.expires_at;
    var waitingMarked = false;
    STEPS.forEach(function (s) {
      var stage = st[s[0]], li = el("li"), ic = el("span", "ic"), cls = "", label = s[1], extra = "";
      if (stage.received) {
        cls = "done"; ic.textContent = "✓";
        if (s[0] === "broker_puback" && st.broker_puback.reason_code !== 0 && st.broker_puback.reason_code !== null) {
          cls = (st.broker_puback.reason_code >= 128) ? "fail" : "warn";
          ic.textContent = cls === "fail" ? "✗" : "!";
          extra = " — " + st.broker_puback.reason;
        }
      } else if (s[0] === "device_confirmed" && failed) {
        cls = "fail"; ic.textContent = "✗"; label = "Device FAILED"; extra = c.failure_reason ? " — " + c.failure_reason : "";
      } else if (final || expired) { ic.textContent = "–"; }
      else if (!waitingMarked) { cls = "wait"; ic.textContent = "●"; waitingMarked = true; }
      else { ic.textContent = "○"; }
      li.className = cls; li.appendChild(ic); li.appendChild(el("span", null, label + extra));
      var when = stage.received ? fmtTime(stage.at) : (failed && s[0] === "device_confirmed" ? fmtTime(st.device_failed.at) : "");
      li.appendChild(el("span", "when", when)); ol.appendChild(li);
    });
    var sum = $("track-summary"), t = "", k = "info";
    if (c.status === "CONFIRMED") { k = "ok"; t = "CONFIRMED by the device" + (c.actual_state ? ": actual state " + c.actual_state : "") + "."; }
    else if (failed) { k = "bad"; t = "FAILED on the device: " + (c.failure_reason || "no reason given") + (c.actual_state ? " (actual state " + c.actual_state + ")" : "") + "."; }
    else if (pubFailed) { k = "bad"; t = "NOT delivered: " + (c.failure_reason || "publish failed") + "."; }
    else if (c.expiry) { k = "warn"; t = c.expiry.note; }
    else { t = "In progress: status " + c.status + ". Waiting for the device to respond."; }
    sum.className = "summary " + k; sum.textContent = t;
    (c.warnings || []).forEach(function (w) { sum.appendChild(el("div", "small", "⚠ " + w)); });
    $("detail").textContent = JSON.stringify(c, null, 2); $("detail-card").hidden = false;
    // Stop polling once the command is final, or well past its expiry.
    if ((final || Date.now() / 1000 > c.expires_at + S.expiryGraceMs / 1000) && S.trackedDone !== c.command_id) {
      S.trackedDone = c.command_id; refreshHistory(); refreshDevice();
      if (S.lastSent === c.command_id) {
        if (c.status === "CONFIRMED") setMsg("Command " + c.command_id + " confirmed by the device.", "okk");
        else if (c.status === "FAILED") setMsg("Command " + c.command_id + " FAILED on the device: " + (c.failure_reason || "no reason"), "err");
        else if (c.expiry) setMsg("Command " + c.command_id + ": " + c.expiry.label.replace(/_/g, " ") + ".", "err");
      }
    }
  }

  /* ---------------- history + events ---------------- */
  function badge(status) {
    var k = { CONFIRMED: "pill-ok", FAILED: "pill-bad", PUBLISH_FAILED: "pill-bad", ACKNOWLEDGED: "pill-info",
              EXECUTED: "pill-info", PUBLISHED: "pill-warn", CREATED: "pill-unknown" }[status] || "pill-unknown";
    return el("span", "pill " + k, status);
  }
  async function refreshHistory() {
    if (!S.deviceId) return;
    var r = await api("/api/devices/" + S.deviceId + "/commands?limit=50");
    if (r.status !== 200) return;
    var tb = document.querySelector("#hist tbody"); tb.textContent = "";
    var cmds = r.data.commands; $("hist-empty").hidden = cmds.length > 0;
    cmds.forEach(function (c) {
      var tr = el("tr", S.tracked === c.command_id ? "sel" : "");
      tr.appendChild(el("td", null, fmtTime(c.stages.rest_request_received.at)));
      tr.appendChild(el("td", "mono", c.command_id));
      tr.appendChild(el("td", null, c.desired_state));
      var tds = el("td"); tds.appendChild(badge(c.status));
      if (c.expiry) tds.appendChild(el("div", "small dim", c.expiry.label.replace(/_/g, " ")));
      tr.appendChild(tds);
      var res = c.status === "FAILED" ? (c.failure_reason || "failed") : c.status === "PUBLISH_FAILED" ? (c.failure_reason || "") :
                c.actual_state ? "actual " + c.actual_state : "";
      tr.appendChild(el("td", null, res));
      tr.addEventListener("click", function () { S.tracked = c.command_id; renderTracked(c); refreshHistory(); });
      tb.appendChild(tr);
    });
    if ($("events-card").open) refreshEvents();
  }
  async function refreshEvents() {
    var r = await api("/api/devices/" + S.deviceId + "/events?limit=40");
    if (r.status !== 200) return;
    var tb = document.querySelector("#events tbody"); tb.textContent = "";
    r.data.events.forEach(function (e) {
      var tr = el("tr");
      tr.appendChild(el("td", null, fmtTime(e.received_at)));
      tr.appendChild(el("td", null, e.type + (e.retained ? " (retained)" : "")));
      tr.appendChild(el("td", "mono", e.command_id || ""));
      tr.appendChild(el("td", "payload mono", e.raw));
      tb.appendChild(tr);
    });
  }
  $("events-card").addEventListener("toggle", function () { if (this.open) refreshEvents(); });

  function refreshAll() { refreshDevice(); refreshHistory(); }

  /* ---------------- start ---------------- */
  (async function init() {
    refreshHealth();
    try {
      var s = await api("/api/auth/session");
      if (s.data && s.data.authenticated) showApp();
      else showLogin(s.data && !s.data.login_enabled ? "Login is not enabled: set DASHBOARD_PASSWORD in the server's .env." : "");
    } catch (e) { showLogin("Backend unreachable."); }
    setInterval(refreshHealth, 5000);
  })();
})();
