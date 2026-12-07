(() => {
  const p = PluginAPI;
  const openView = () => p.showIndexHtmlAsView();

  // ---- SleepSense: each rated night arrives over MQTT (WebSockets) and lands in the sleep log ----
  // Lives here rather than in the view so it keeps listening while the view is closed.
  // The broker is the 'sleepsense' synced part ({url}, as ws://user:password@host:port), edited in the view's Settings.
  const TOPIC = 'sleepsense/last_night';
  // ---- Home Assistant: caffeine stats are published over the same connection using MQTT discovery ----
  const NODE = 'caffeine_tracker';
  const BASE = 'homeassistant'; // HA's default discovery prefix
  const STATE_TOPIC = `${NODE}/state`;
  const AVAIL_TOPIC = `${NODE}/availability`;
  const DEVICE = { identifiers: [NODE], name: 'Caffeine Tracker', manufacturer: 'Super Productivity plugin', model: 'Caffeine Tracker' };
  // [component, object id, config]; every value comes from the JSON on STATE_TOPIC
  const ENTITIES = [
    ['sensor', 'level', { name: 'Caffeine level', unit_of_measurement: 'mg', state_class: 'measurement', icon: 'mdi:coffee' }],
    ['sensor', 'today_mg', { name: 'Caffeine today', unit_of_measurement: 'mg', state_class: 'measurement', icon: 'mdi:coffee-outline' }],
    ['sensor', 'today_drinks', { name: 'Drinks today', state_class: 'measurement', icon: 'mdi:cup' }],
    ['sensor', 'last_drink', { name: 'Last drink', device_class: 'timestamp' }],
    ['sensor', 'minutes_to_threshold', { name: 'Time until sleep-ready', device_class: 'duration', unit_of_measurement: 'min', icon: 'mdi:sleep' }],
    ['binary_sensor', 'above_threshold', { name: 'Caffeine above sleep threshold', icon: 'mdi:alert-circle-outline' }],
  ];
  let connected = false;
  let cfgJson = null;
  let socket = null;
  let retry = null;
  let ping = null;
  let statePing = null;

  const dayKey = (ms) => {
    const d = new Date(ms);
    return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
  };
  const isNum = (v) => typeof v === 'number' && isFinite(v);

  // {start, end, minutes asleep, rating} from the phone. It is re-sent when the rating changes, so the
  // same night is updated in place instead of adding its minutes twice.
  async function importNight(n) {
    if (!n || !isNum(n.start) || !isNum(n.end) || !isNum(n.minutes) || !(n.rating >= 1 && n.rating <= 5)) return;
    const state = JSON.parse((await p.loadSyncedData('sleep')) || (await p.loadSyncedData()) || '{}');
    const entries = state.sleepEntries || [];
    const key = dayKey(n.end);
    const existing = entries.find((e) => e.dayKey === key);
    if (existing) {
      if (existing.night === n.start && existing.nightMin === n.minutes && existing.rating === n.rating) return;
      existing.durationMin += n.minutes - (existing.night === n.start ? existing.nightMin || 0 : 0);
      existing.rating = n.rating;
      existing.night = n.start;
      existing.nightMin = n.minutes;
      existing.time = Math.max(existing.time, n.end);
    } else {
      const id = `${Date.now()}-${Math.random().toString(36).slice(2, 8)}`;
      entries.push({ id, dayKey: key, time: n.end, durationMin: n.minutes, rating: n.rating, night: n.start, nightMin: n.minutes });
      p.showSnack?.({ msg: `Logged last night's sleep (${Math.floor(n.minutes / 60)}h ${n.minutes % 60}m)`, type: 'SUCCESS' });
    }
    await p.persistDataSynced(JSON.stringify({ sleepEntries: entries }), 'sleep'); // the open view reloads on this
  }

  // Just enough MQTT 3.1.1 to connect and listen to one topic
  const str = (s) => {
    const b = new TextEncoder().encode(s);
    return [b.length >> 8, b.length & 255, ...b];
  };

  const packet = (first, body) => {
    const len = [];
    let n = body.length;
    do {
      const digit = n % 128;
      n = Math.floor(n / 128);
      len.push(n > 0 ? digit | 128 : digit);
    } while (n > 0);
    return new Uint8Array([first, ...len, ...body]);
  };

  const publish = (ws, topic, text, retain) => ws.send(packet(0x30 | (retain ? 1 : 0), [...str(topic), ...new TextEncoder().encode(text)]));

  function publishDiscovery(ws) {
    for (const [component, id, cfg] of ENTITIES) {
      const config = {
        ...cfg,
        unique_id: `${NODE}_${id}`,
        object_id: `${NODE}_${id}`,
        state_topic: STATE_TOPIC,
        value_template: `{{ value_json.${id} }}`,
        availability_topic: AVAIL_TOPIC,
        device: DEVICE,
      };
      if (component === 'binary_sensor') Object.assign(config, { payload_on: 'ON', payload_off: 'OFF' });
      publish(ws, `${BASE}/${component}/${NODE}/${id}/config`, JSON.stringify(config), true);
    }
  }

  // Same model as the view's entryLevelAt: exponential decay, with a linear ramp while a drink is being sipped
  function entryLevelAt(e, ts, H) {
    const D = (e.drinkTimeMin || 0) * 60000;
    const t0 = D > 0 ? (e.rampStart ?? e.time) : e.time;
    if (ts < t0) return 0;
    if (D <= 0) return e.mg * Math.pow(2, (t0 - ts) / H);
    const u = Math.min(ts, t0 + D);
    const k = Math.LN2 / H;
    return (e.mg / D / k) * (Math.pow(2, (u - ts) / H) - Math.pow(2, (t0 - ts) / H));
  }

  async function publishState() {
    if (!connected || !socket) return;
    let state = {};
    try {
      state = JSON.parse((await p.loadSyncedData()) || '{}');
      for (const part of ['entries', 'settings']) {
        const raw = await p.loadSyncedData(part);
        if (raw) state = { ...state, ...JSON.parse(raw) };
      }
    } catch (e) {
      return console.error('[Caffeine Tracker] could not read data for Home Assistant', e);
    }
    const entries = state.entries || [];
    const H = (state.halfLifeHours || 5) * 3600000;
    const threshold = state.threshold ?? 50;
    const levelAt = (ts) => entries.reduce((sum, e) => sum + entryLevelAt(e, ts, H), 0);
    const now = Date.now();
    const level = levelAt(now);
    const midnight = new Date(now).setHours(0, 0, 0, 0);
    const today = entries.filter((e) => e.time >= midnight && e.time <= now);
    const last = entries.reduce((m, e) => (e.time <= now && e.time > m ? e.time : m), 0);
    let minutes = 0;
    if (level > threshold) {
      minutes = null; // beyond the 48 h search
      for (let m = 5; m <= 2880; m += 5) {
        if (levelAt(now + m * 60000) <= threshold) {
          minutes = m;
          break;
        }
      }
    }
    const payload = {
      level: Math.round(level * 10) / 10,
      today_mg: Math.round(today.reduce((sum, e) => sum + e.mg, 0)),
      today_drinks: today.length,
      last_drink: last ? new Date(last).toISOString() : null,
      minutes_to_threshold: minutes,
      above_threshold: level > threshold ? 'ON' : 'OFF',
    };
    if (socket && connected) publish(socket, STATE_TOPIC, JSON.stringify(payload), true);
  }

  function disconnect() {
    connected = false;
    clearTimeout(retry);
    clearInterval(ping);
    clearInterval(statePing);
    if (socket) {
      socket.onclose = null;
      socket.close();
      socket = null;
    }
  }

  // After a settings change the first outcome is written to the 'sleepsense-status' part, tagged with
  // the saved settings' `t`, for the view's Settings to show.
  function connect(cfg, test) {
    disconnect();
    let timeout = null;
    const report = (ok, msg) => {
      if (!test) return;
      test = false;
      clearTimeout(timeout);
      p.persistDataSynced(JSON.stringify({ t: cfg.t, msg: `${ok ? '✅' : '❌'} ${msg}` }), 'sleepsense-status');
    };
    if (!cfg.url) return report(true, 'No broker set');
    let ws;
    let user = '';
    let pass = '';
    try {
      const u = new URL(cfg.url);
      user = decodeURIComponent(u.username);
      pass = decodeURIComponent(u.password);
      u.username = u.password = '';
      ws = new WebSocket(u.href, 'mqtt');
    } catch (e) {
      return report(false, `Bad URL (${e.message})`);
    }
    timeout = setTimeout(() => report(false, 'No answer from the broker (is the WebSocket listener on, and is it ws:// or wss://?)'), 6000);
    ws.binaryType = 'arraybuffer';
    socket = ws;
    let buf = [];
    ws.onopen = () => {
      // clean session + retained last will, so Home Assistant marks the entities unavailable if we drop
      const flags = 0x02 | 0x04 | 0x20 | (user ? 0x80 | (pass ? 0x40 : 0) : 0);
      const body = [...str('MQTT'), 4, flags, 0, 60, ...str(`caffeine-${Math.random().toString(36).slice(2, 10)}`), ...str(AVAIL_TOPIC), ...str('offline')];
      if (user) body.push(...str(user));
      if (user && pass) body.push(...str(pass));
      ws.send(packet(0x10, body));
    };
    ws.onmessage = (ev) => {
      buf.push(...new Uint8Array(ev.data));
      while (buf.length >= 2) {
        let len = 0;
        let mult = 1;
        let i = 1;
        let digit;
        do {
          if (i >= buf.length) return; // the length itself is still arriving
          digit = buf[i++];
          len += (digit & 127) * mult;
          mult *= 128;
        } while (digit & 128);
        if (buf.length < i + len) return; // wait for the rest of the packet
        const type = buf[0] >> 4;
        const qos = (buf[0] >> 1) & 3;
        const body = buf.slice(i, i + len);
        buf = buf.slice(i + len);
        if (type === 2) {
          if (body[1] !== 0) {
            report(false, body[1] === 4 || body[1] === 5 ? 'Broker refused the user or password' : `Broker refused the connection (code ${body[1]})`);
            ws.onclose = null;
            ws.close();
            return;
          }
          report(true, 'Connected');
          ws.send(packet(0x82, [0, 1, ...str(TOPIC), 0]));
          ping = setInterval(() => ws.send(new Uint8Array([0xc0, 0])), 30000);
          connected = true;
          publishDiscovery(ws);
          publish(ws, AVAIL_TOPIC, 'online', true);
          publishState();
          statePing = setInterval(publishState, 60000); // the level decays all the time
        } else if (type === 3) {
          const payload = body.slice(2 + ((body[0] << 8) | body[1]) + (qos ? 2 : 0));
          try {
            importNight(JSON.parse(new TextDecoder().decode(new Uint8Array(payload)))).catch((e) =>
              console.error('[Caffeine Tracker] could not log SleepSense night', e),
            );
          } catch (e) {
            console.error('[Caffeine Tracker] bad SleepSense message', e);
          }
        }
      }
    };
    ws.onclose = () => {
      connected = false;
      clearInterval(statePing);
      report(false, 'Could not reach the broker (check the address, port and ws:// or wss://)');
      clearInterval(ping);
      retry = setTimeout(() => connect(cfg, false), 15000);
    };
  }

  async function applySettings() {
    publishState();
    const json = (await p.loadSyncedData('sleepsense')) || '{}';
    if (json === cfgJson) return;
    const test = cfgJson !== null; // not the first read at startup
    cfgJson = json;
    try {
      connect(JSON.parse(json), test);
    } catch (e) {
      console.error('[Caffeine Tracker] bad SleepSense settings', e);
    }
  }

  p.onReady(() => {
    p.registerHeaderButton?.({
      id: 'caffeine-tracker-header-btn',
      label: 'Caffeine',
      icon: 'coffee',
      onClick: openView,
    });
    applySettings();
    p.registerHook?.(p.Hooks.PERSISTED_DATA_CHANGED, applySettings);
  });
})();
