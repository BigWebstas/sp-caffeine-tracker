// Phone side of the Caffeine watchapp. It speaks MQTT 3.1.1 over a WebSocket straight to the broker the
// Caffeine Tracker MQTT plugin uses: the drink list is the plugin's retained caffeine_tracker/drinks
// message, and each log is published to caffeine_tracker/log, which the plugin is subscribed to.
// If this phone's PebbleKit JS has no WebSocket, it falls back to Home Assistant's REST API (the drink
// list from the 'Drink list' sensor, and logs through the mqtt.publish service).
var MSG = { LIST_BEGIN: 1, DRINK: 2, SUMMARY: 3, LOG: 4, RESULT: 5, REFRESH: 6, THEME: 7 };
var THEMES = { auto: 0, light: 1, dark: 2 };
var LOG_TOPIC = 'caffeine_tracker/log';
var DRINKS_ENTITY = 'sensor.caffeine_tracker_drinks';

function cfg() {
  try {
    return JSON.parse(localStorage.getItem('cfg') || '{}');
  } catch (e) {
    return {};
  }
}

function base(c) {
  return (c.url || '').replace(/\/+$/, '');
}

function request(method, path, body, cb) {
  var c = cfg();
  if (!c.url || !c.token) return cb(new Error(hasWS ? 'Set the MQTT broker in settings' : 'No WebSocket here: set Home Assistant in settings'));
  var xhr = new XMLHttpRequest();
  xhr.open(method, base(c) + path);
  xhr.timeout = 15000;
  xhr.setRequestHeader('Authorization', 'Bearer ' + c.token);
  xhr.setRequestHeader('Content-Type', 'application/json');
  xhr.onload = function () {
    if (xhr.status >= 200 && xhr.status < 300) {
      var data = null;
      try {
        data = JSON.parse(xhr.responseText);
      } catch (e) {}
      cb(null, data);
    } else {
      var e = new Error(xhr.status === 401 ? 'Bad token' : 'Home Assistant ' + xhr.status);
      e.status = xhr.status;
      cb(e);
    }
  };
  xhr.onerror = xhr.ontimeout = function () {
    cb(new Error('Cannot reach Home Assistant'));
  };
  xhr.send(body ? JSON.stringify(body) : null);
}

// AppMessages go out one at a time; the next waits for the previous ack
var queue = [];
var sending = false;
function send(msg) {
  queue.push(msg);
  if (!sending) pump();
}
function pump() {
  var msg = queue.shift();
  if (!msg) {
    sending = false;
    return;
  }
  sending = true;
  Pebble.sendAppMessage(msg, pump, function () {
    setTimeout(pump, 300); // dropped; carry on with the rest
  });
}

function sendTheme() {
  send({ MSG_TYPE: MSG.THEME, THEME: THEMES[cfg().theme] || 0 });
}

function result(ok, text) {
  send({ MSG_TYPE: MSG.RESULT, STATUS_CODE: ok ? 0 : 1, STATUS_MSG: text });
}

function pushState(s) {
  var a = s.attributes || {};
  var drinks = a.drinks || [];
  send({ MSG_TYPE: MSG.LIST_BEGIN, DRINK_TOTAL: Math.min(drinks.length, 16) });
  drinks.slice(0, 16).forEach(function (d, i) {
    send({ MSG_TYPE: MSG.DRINK, DRINK_INDEX: i, DRINK_ID: String(d.id), DRINK_NAME: String(d.label), DRINK_MG: Math.round(d.mg) });
  });
  send({ MSG_TYPE: MSG.SUMMARY, LEVEL_MG: Math.round(a.level || 0), TODAY_MG: Math.round(a.today_mg || 0), TODAY_COUNT: a.today_drinks || 0 });
}


// ---------------- MQTT over WebSocket ----------------
var DRINKS_TOPIC = 'caffeine_tracker/drinks';
var hasWS = typeof WebSocket !== 'undefined';
var mq = { ws: null, ready: false, waiting: [], acks: {}, nextId: 1, onList: null, ping: null };

function utf8(str) {
  var s = unescape(encodeURIComponent(str));
  var out = [];
  for (var i = 0; i < s.length; i++) out.push(s.charCodeAt(i));
  return out;
}
function fromUtf8(bytes) {
  var s = '';
  for (var i = 0; i < bytes.length; i++) s += String.fromCharCode(bytes[i]);
  try {
    return decodeURIComponent(escape(s));
  } catch (e) {
    return s;
  }
}
function mstr(str) {
  var b = utf8(str);
  return [b.length >> 8, b.length & 255].concat(b);
}
function mpacket(first, body) {
  var len = [];
  var n = body.length;
  do {
    var digit = n % 128;
    n = Math.floor(n / 128);
    len.push(n > 0 ? digit | 128 : digit);
  } while (n > 0);
  return new Uint8Array([first].concat(len, body)).buffer;
}

// ws://user:password@host:port, with the login percent-encoded
function parseBroker(u) {
  var m = /^(wss?):\/\/(?:([^:@\/]*)(?::([^@\/]*))?@)?([^\/?#]+)(.*)$/.exec(u || '');
  if (!m) return null;
  return { url: m[1] + '://' + m[4] + m[5], user: decodeURIComponent(m[2] || ''), pass: decodeURIComponent(m[3] || '') };
}

function mqFail(err) {
  var w = mq.waiting;
  var acks = mq.acks;
  mq.waiting = [];
  mq.acks = {};
  mq.ready = false;
  clearInterval(mq.ping);
  if (mq.ws) {
    mq.ws.onclose = null;
    try {
      mq.ws.close();
    } catch (e) {}
    mq.ws = null;
  }
  w.forEach(function (cb) {
    cb(err);
  });
  Object.keys(acks).forEach(function (k) {
    acks[k](err);
  });
}

function mqHandle(bytes) {
  var type = bytes[0] >> 4;
  var i = 1;
  while (bytes[i] & 128) i++;
  var body = bytes.slice(i + 1);
  if (type === 2) {
    if (body[1] !== 0) return mqFail(new Error(body[1] === 4 || body[1] === 5 ? 'Broker refused the user or password' : 'Broker refused the connection'));
    mq.ready = true;
    mq.ws.send(mpacket(0x82, [0, 1].concat(mstr(DRINKS_TOPIC), [0])));
    mq.ping = setInterval(function () {
      mq.ws.send(new Uint8Array([0xc0, 0]).buffer);
    }, 30000);
    var w = mq.waiting;
    mq.waiting = [];
    w.forEach(function (cb) {
      cb(null);
    });
  } else if (type === 3) {
    var qos = (bytes[0] >> 1) & 3;
    var tlen = (body[0] << 8) | body[1];
    var topic = fromUtf8(body.slice(2, 2 + tlen));
    var text = fromUtf8(body.slice(2 + tlen + (qos ? 2 : 0)));
    if (topic === DRINKS_TOPIC && mq.onList) {
      try {
        mq.onList(JSON.parse(text));
      } catch (e) {}
    }
  } else if (type === 4) {
    var id = (body[0] << 8) | body[1];
    var cb = mq.acks[id];
    if (cb) {
      delete mq.acks[id];
      cb(null);
    }
  }
}

// Calls cb(err) once connected and subscribed (immediately if it already is)
function mqConnect(cb) {
  if (mq.ready) return cb(null);
  mq.waiting.push(cb);
  if (mq.ws) return;
  var b = parseBroker(cfg().broker);
  if (!b) return mqFail(new Error('Bad broker URL'));
  var ws;
  try {
    ws = new WebSocket(b.url, 'mqtt');
  } catch (e) {
    return mqFail(new Error('Cannot open ' + b.url));
  }
  ws.binaryType = 'arraybuffer';
  mq.ws = ws;
  var buf = [];
  var timeout = setTimeout(function () {
    if (!mq.ready) mqFail(new Error('No answer from the broker'));
  }, 8000);
  ws.onopen = function () {
    var flags = 0x02 | (b.user ? 0x80 | (b.pass ? 0x40 : 0) : 0);
    var body = [].concat(mstr('MQTT'), [4, flags, 0, 60], mstr('pebble-' + Math.random().toString(36).slice(2, 10)));
    if (b.user) body = body.concat(mstr(b.user));
    if (b.user && b.pass) body = body.concat(mstr(b.pass));
    ws.send(mpacket(0x10, body));
  };
  ws.onmessage = function (ev) {
    var arr = new Uint8Array(ev.data);
    for (var k = 0; k < arr.length; k++) buf.push(arr[k]);
    while (buf.length >= 2) {
      var len = 0;
      var mult = 1;
      var j = 1;
      var digit;
      do {
        if (j >= buf.length) return;
        digit = buf[j++];
        len += (digit & 127) * mult;
        mult *= 128;
      } while (digit & 128);
      if (buf.length < j + len) return;
      var pkt = buf.slice(0, j + len);
      buf = buf.slice(j + len);
      mqHandle(pkt);
    }
  };
  ws.onerror = function () {
    clearTimeout(timeout);
    mqFail(new Error('Cannot reach the broker'));
  };
  ws.onclose = function () {
    clearTimeout(timeout);
    mqFail(new Error('Broker connection closed'));
  };
}

// QoS 1: cb(err) once the broker has acknowledged it
function mqPublish(topic, text, cb) {
  mqConnect(function (err) {
    if (err) return cb(err);
    var id = mq.nextId++ % 65535 || 1;
    var timer = setTimeout(function () {
      delete mq.acks[id];
      cb(new Error('Broker did not acknowledge'));
    }, 8000);
    mq.acks[id] = function (e) {
      clearTimeout(timer);
      cb(e);
    };
    mq.ws.send(mpacket(0x32, [].concat(mstr(topic), [id >> 8, id & 255], utf8(text))));
  });
}

// What the plugin publishes on DRINKS_TOPIC has the same shape as the Home Assistant sensor's attributes
function mqRefresh() {
  mq.onList = function (a) {
    pushState({ attributes: a });
  };
  mqConnect(function (err) {
    if (err) return result(false, err.message);
    // Subscribing again makes the broker resend the retained list: that is the poll
    if (mq.polled) mq.ws.send(mpacket(0x82, [0, 2].concat(mstr(DRINKS_TOPIC), [0])));
    mq.polled = true;
  });
}

function publishLog(payload, cb) {
  if (hasWS && cfg().broker) return mqPublish(LOG_TOPIC, payload, cb);
  request('POST', '/api/services/mqtt/publish', { topic: LOG_TOPIC, payload: payload, qos: 0 }, cb);
}

function refresh() {
  if (hasWS && cfg().broker) return mqRefresh();
  request('GET', '/api/states/' + DRINKS_ENTITY, null, function (err, s) {
    if (!err) return pushState(s);
    if (err.status !== 404) return result(false, err.message);
    // the entity id can differ if Home Assistant renamed it: find the one that carries a drink list
    request('GET', '/api/states', null, function (err2, all) {
      if (err2) return result(false, err2.message);
      var found = (all || []).filter(function (e) {
        return e.entity_id.indexOf('sensor.caffeine_tracker') === 0 && e.attributes && e.attributes.drinks;
      })[0];
      if (found) pushState(found);
      else result(false, 'Drink list not found. Is the MQTT plugin running?');
    });
  });
}

// Logs that could not be sent are kept and retried; the id makes a repeat harmless on the plugin's side
function pending() {
  try {
    return JSON.parse(localStorage.getItem('pending') || '[]');
  } catch (e) {
    return [];
  }
}
function setPending(p) {
  localStorage.setItem('pending', JSON.stringify(p));
}

function flush(done) {
  var p = pending();
  var item = p[0];
  if (!item) return done && done(null, 0);
  var ago = Math.max(0, Math.round((Date.now() - item.at) / 60000));
  if (ago > 24 * 60) {
    setPending(p.slice(1)); // too old for the plugin to accept
    return flush(done);
  }
  publishLog(JSON.stringify({ drink: item.drink, ago: ago, id: item.id }), function (err) {
    if (err) return done && done(err);
    setPending(pending().slice(1));
    flush(function (e, n) {
      done && done(e, (n || 0) + 1);
    });
  });
}

function logDrink(drinkId, agoMin) {
  var p = pending();
  p.push({ drink: drinkId, at: Date.now() - agoMin * 60000, id: 'w' + Date.now().toString(36) + Math.random().toString(36).slice(2, 6) });
  setPending(p);
  flush(function (err) {
    if (err) return result(false, 'Will retry: ' + err.message);
    result(true, 'Logged!');
    setTimeout(refresh, 2500); // let the plugin write it, then update the numbers
  });
}

var POLL_MS = 60000;
Pebble.addEventListener('ready', function () {
  sendTheme();
  flush(function () {
    refresh();
  });
  // keep the list and numbers current while the app is open (the PebbleKit JS runtime stops with it)
  setInterval(function () {
    flush(refresh);
  }, POLL_MS);
});

Pebble.addEventListener('appmessage', function (e) {
  var p = e.payload;
  if (p.MSG_TYPE === MSG.LOG) logDrink(p.DRINK_ID, p.AGO_MIN || 0);
  else if (p.MSG_TYPE === MSG.REFRESH) flush(refresh);
});

function page(c) {
  var esc = function (s) {
    return String(s || '').replace(/&/g, '&amp;').replace(/"/g, '&quot;').replace(/</g, '&lt;');
  };
  return (
    '<!DOCTYPE html><meta name="viewport" content="width=device-width,initial-scale=1"><title>Caffeine</title>' +
    '<style>body{font:16px sans-serif;padding:16px;max-width:520px;margin:auto}label{display:block;margin:12px 0 4px}' +
    'input,select{width:100%;box-sizing:border-box;padding:8px;font-size:16px}button{margin-top:16px;padding:10px 16px;font-size:16px}</style>' +
    '<h2>Caffeine</h2><p>Needs the MQTT variant of the Caffeine Tracker plugin running. Use the broker address directly (the same one as in the plugin), or Home Assistant below if this phone cannot open WebSockets from the Pebble app.</p>' +
    '<label>MQTT broker (WebSocket)</label><input id="b" value="' + esc(c.broker) + '" placeholder="ws://user:password@host:9001">' +
    '<h3>Or Home Assistant</h3>' +
    '<label>Home Assistant URL</label><input id="u" value="' + esc(c.url) + '" placeholder="http://homeassistant.local:8123">' +
    '<label>Long-lived access token</label><input id="t" value="' + esc(c.token) + '" placeholder="Profile > Security > Long-lived tokens">' +
    '<h3>Look</h3><label>Theme</label><select id="th">' +
    [['auto', 'Follow the watch (dark mode setting)'], ['light', 'Light'], ['dark', 'Dark']]
      .map(function (o) {
        return '<option value="' + o[0] + '"' + ((c.theme || 'auto') === o[0] ? ' selected' : '') + '>' + o[1] + '</option>';
      })
      .join('') +
    '</select>' +
    '<button id="s">Save</button>' +
    '<script>document.getElementById("s").onclick=function(){var o={broker:document.getElementById("b").value.trim(),url:document.getElementById("u").value.trim(),token:document.getElementById("t").value.trim(),theme:document.getElementById("th").value};' +
    'document.location="pebblejs://close#"+encodeURIComponent(JSON.stringify(o));};<\/script>'
  );
}

Pebble.addEventListener('showConfiguration', function () {
  Pebble.openURL('data:text/html,' + encodeURIComponent(page(cfg())));
});

Pebble.addEventListener('webviewclosed', function (e) {
  if (!e || !e.response) return;
  try {
    var c = JSON.parse(decodeURIComponent(e.response));
    localStorage.setItem('cfg', JSON.stringify({ broker: c.broker || '', url: c.url || '', token: c.token || '', theme: THEMES[c.theme] !== undefined ? c.theme : 'auto' }));
    sendTheme();
    refresh();
  } catch (err) {}
});
