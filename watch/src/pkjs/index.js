var STORAGE_URL = 'server_url';
var STORAGE_KEY = 'api_key';

var REQUEST_TIMEOUT_MS = 50000;

var STATE_OK = 0;
var STATE_NOT_CONFIGURED = 1;
var STATE_ERROR = 2;

var FLAG_UNLOCK_ALLOWED = 1 << 2;
var FLAG_HAS_LOCATION = 1 << 6;
var ERROR_KIND_SHIFT = 3;

var ERROR_OTHER = 0;
var ERROR_WRONG_KEY = 1;
var ERROR_UNREACHABLE = 2;
var ERROR_SERVER = 3;

var requestInFlight = false;

function normalizeServerUrl(url) {
  return String(url).replace(/\/+$/, '');
}

function trim(value) {
  return String(value).replace(/^\s+|\s+$/g, '');
}

function makeFlags(state, errorKind, unlockAllowed, hasLocation) {
  return state | ((errorKind & 7) << ERROR_KIND_SHIFT) |
    (unlockAllowed ? FLAG_UNLOCK_ALLOWED : 0) |
    (hasLocation ? FLAG_HAS_LOCATION : 0);
}

function sendAppMessage(message) {
  Pebble.sendAppMessage(message, function () {}, function () {
    console.log('Watch for BYD: message send failed');
  });
}

function sendNotConfigured() {
  var message = {};
  message.Flags = makeFlags(STATE_NOT_CONFIGURED, ERROR_OTHER, false, false);
  sendAppMessage(message);
}

function sendError(kind, text) {
  var message = {};
  message.Flags = makeFlags(STATE_ERROR, kind, false, false);
  message.ErrorText = text || '';
  sendAppMessage(message);
}

function booleanOrUnknown(value) {
  if (value === true) {
    return 1;
  }
  if (value === false) {
    return 0;
  }
  return -1;
}

function batteryPercent(value) {
  if (typeof value !== 'number' || !isFinite(value)) {
    return -1;
  }
  return Math.max(0, Math.min(100, Math.round(value)));
}

function rangeKilometres(value) {
  if (typeof value !== 'number' || !isFinite(value)) {
    return -1;
  }
  return Math.max(0, Math.round(value));
}

function ageSeconds(updatedAt) {
  if (typeof updatedAt !== 'number' || !isFinite(updatedAt)) {
    return -1;
  }
  var age = Math.floor(Date.now() / 1000) - Math.floor(updatedAt);
  return age > 0 ? age : 0;
}

function sendStatus(data) {
  var hasLocation = typeof data.latitude === 'number' && isFinite(data.latitude) &&
    typeof data.longitude === 'number' && isFinite(data.longitude);

  var message = {};
  message.Flags = makeFlags(STATE_OK, ERROR_OTHER, data.unlock_allowed === true, hasLocation);
  message.Battery = batteryPercent(data.battery_percent);
  message.Range = rangeKilometres(data.range_km);
  message.Locked = booleanOrUnknown(data.locked);
  message.Climate = booleanOrUnknown(data.climate);
  message.SeatHeat = booleanOrUnknown(data.seat_heating);
  message.WheelHeat = booleanOrUnknown(data.steering_wheel_heating);
  message.BatteryHeat = booleanOrUnknown(data.battery_heating);
  message.Latitude = hasLocation ? Math.round(data.latitude * 10000) : 0;
  message.Longitude = hasLocation ? Math.round(data.longitude * 10000) : 0;
  message.Age = ageSeconds(data.updated_at);
  sendAppMessage(message);
}

function errorMessageFromResponse(text, fallback) {
  try {
    var parsed = JSON.parse(text);
    if (parsed && typeof parsed.message === 'string' && parsed.message) {
      return parsed.message;
    }
  } catch (err) {
    // A proxy or a broken server can return a body that is not JSON.
  }
  return fallback;
}

function requestStatus() {
  if (requestInFlight) {
    return;
  }
  var serverUrl = normalizeServerUrl(localStorage.getItem(STORAGE_URL) || '');
  var apiKey = localStorage.getItem(STORAGE_KEY) || '';
  if (!serverUrl || !apiKey) {
    sendNotConfigured();
    return;
  }

  requestInFlight = true;
  var finished = false;
  var timer = null;
  var request = new XMLHttpRequest();

  function finish(callback) {
    if (finished) {
      return;
    }
    finished = true;
    if (timer !== null) {
      clearTimeout(timer);
      timer = null;
    }
    requestInFlight = false;
    callback();
  }

  timer = setTimeout(function () {
    finish(function () {
      request.abort();
      sendError(ERROR_UNREACHABLE, 'Request timed out');
    });
  }, REQUEST_TIMEOUT_MS);

  request.open('GET', serverUrl + '/status', true);
  request.setRequestHeader('X-API-Key', apiKey);
  request.timeout = REQUEST_TIMEOUT_MS;

  request.onload = function () {
    finish(function () {
      if (request.status === 401) {
        sendError(ERROR_WRONG_KEY, 'Check the API key in settings');
        return;
      }
      if (request.status < 200 || request.status >= 300) {
        sendError(ERROR_SERVER, errorMessageFromResponse(request.responseText, 'Server error'));
        return;
      }
      var data;
      try {
        data = JSON.parse(request.responseText);
      } catch (err) {
        sendError(ERROR_SERVER, 'Bad response');
        return;
      }
      if (!data || typeof data !== 'object') {
        sendError(ERROR_SERVER, 'Bad response');
        return;
      }
      sendStatus(data);
    });
  };

  request.onerror = function () {
    finish(function () {
      sendError(ERROR_UNREACHABLE, 'Check the server URL and connection');
    });
  };

  request.ontimeout = function () {
    finish(function () {
      sendError(ERROR_UNREACHABLE, 'Request timed out');
    });
  };

  request.send();
}

function escapeHtml(value) {
  return String(value).replace(/[&<>"']/g, function (character) {
    return {
      '&': '&amp;',
      '<': '&lt;',
      '>': '&gt;',
      '"': '&quot;',
      "'": '&#39;'
    }[character];
  });
}

var CONFIG_CSS = [
  'body { margin: 0; padding: 24px 16px; background: #f3f4f6; color: #111827; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; font-size: 16px; line-height: 1.4; }',
  'main { max-width: 420px; margin: 0 auto; }',
  'h1 { margin: 0 0 20px; font-size: 20px; font-weight: 600; }',
  'label { display: block; margin: 0 0 6px; font-size: 14px; font-weight: 600; }',
  'input { display: block; width: 100%; box-sizing: border-box; margin: 0 0 16px; padding: 12px; border: 1px solid #9ca3af; border-radius: 6px; background: #ffffff; color: #111827; font: inherit; }',
  'input:focus { outline: 2px solid #0b63d6; outline-offset: 1px; border-color: #0b63d6; }',
  '#error { margin: 0 0 16px; color: #b91c1c; font-size: 14px; }',
  'button { display: block; width: 100%; padding: 12px 16px; border: 0; border-radius: 6px; background: #111827; color: #ffffff; font: inherit; font-weight: 600; cursor: pointer; }',
  'button:active { background: #374151; }'
].join('\n');

var CONFIG_SCRIPT = [
  '(function () {',
  '  var form = document.getElementById("config-form");',
  '  var error = document.getElementById("error");',
  '  function getQueryParam(name) {',
  '    var query = location.search.substring(1);',
  '    var vars = query.split("&");',
  '    for (var i = 0; i < vars.length; i++) {',
  '      var pair = vars[i].split("=");',
  '      if (pair[0] === name) {',
  '        return decodeURIComponent(pair[1] || "");',
  '      }',
  '    }',
  '    return "";',
  '  }',
  '  function showError(text) {',
  '    error.textContent = text;',
  '    error.hidden = false;',
  '  }',
  '  form.addEventListener("submit", function (event) {',
  '    event.preventDefault();',
  '    var url = document.getElementById("server_url").value.replace(/^\\s+|\\s+$/g, "");',
  '    var key = document.getElementById("api_key").value.replace(/^\\s+|\\s+$/g, "");',
  '    url = url.replace(/\\/+$/, "");',
  '    if (!url || !key) {',
  '      showError("Enter a server URL and API key.");',
  '      return;',
  '    }',
  '    if (!/^https?:\\/\\//i.test(url)) {',
  '      showError("Server URL must start with http:// or https://.");',
  '      return;',
  '    }',
  '    error.hidden = true;',
  '    var returnTo = getQueryParam("return_to") || "pebblejs://close#";',
  '    var options = {server_url: url, api_key: key};',
  '    document.location = returnTo + encodeURIComponent(JSON.stringify(options));',
  '  });',
  '})();'
].join('\n');

function buildConfigPage(serverUrl, apiKey) {
  return [
    '<!DOCTYPE html>',
    '<html>',
    '<head>',
    '<meta charset="utf-8">',
    '<meta name="viewport" content="width=device-width, initial-scale=1">',
    '<title>Watch for BYD</title>',
    '<style>' + CONFIG_CSS + '</style>',
    '</head>',
    '<body>',
    '<main>',
    '<h1>Watch for BYD</h1>',
    '<form id="config-form" novalidate>',
    '<label for="server_url">Server URL</label>',
    '<input id="server_url" type="url" inputmode="url" autocomplete="url" autocapitalize="off" spellcheck="false" placeholder="https://byd.example.com" value="' + escapeHtml(serverUrl) + '">',
    '<label for="api_key">API key</label>',
    '<input id="api_key" type="password" autocomplete="off" autocapitalize="off" spellcheck="false" value="' + escapeHtml(apiKey) + '">',
    '<p id="error" role="alert" hidden></p>',
    '<button type="submit">Save</button>',
    '</form>',
    '</main>',
    '<script>' + CONFIG_SCRIPT + '</script>',
    '</body>',
    '</html>'
  ].join('\n');
}

function parseConfigResponse(response) {
  if (!response) {
    return null;
  }
  var text = response;
  // The phone app percent-decodes the payload once; the emulator passes it still encoded.
  if (text.charAt(0) !== '{') {
    text = decodeURIComponent(text);
  }
  return JSON.parse(text);
}

Pebble.addEventListener('ready', function () {
  sendAppMessage({JsReady: 1});
});

Pebble.addEventListener('appmessage', function (event) {
  var payload = event.payload;
  if (payload && payload.Request !== undefined) {
    requestStatus();
  }
});

Pebble.addEventListener('showConfiguration', function () {
  var serverUrl = localStorage.getItem(STORAGE_URL) || '';
  var apiKey = localStorage.getItem(STORAGE_KEY) || '';
  var page = buildConfigPage(serverUrl, apiKey);
  Pebble.openURL('data:text/html;charset=utf-8,' + encodeURIComponent(page));
});

Pebble.addEventListener('webviewclosed', function (event) {
  var saved;
  try {
    saved = parseConfigResponse(event && event.response);
  } catch (err) {
    // Ignore a response that is not our configuration JSON.
    return;
  }
  if (!saved || typeof saved.server_url !== 'string' || typeof saved.api_key !== 'string') {
    return;
  }
  var serverUrl = normalizeServerUrl(trim(saved.server_url));
  var apiKey = trim(saved.api_key);
  if (!serverUrl || !apiKey) {
    return;
  }
  localStorage.setItem(STORAGE_URL, serverUrl);
  localStorage.setItem(STORAGE_KEY, apiKey);
});
