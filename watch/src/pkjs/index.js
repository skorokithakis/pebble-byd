var STORAGE_URL = 'server_url';
var STORAGE_KEY = 'api_key';
var STORAGE_QUICK_ACTIONS = 'quick_actions';

var REQUEST_TIMEOUT_MS = 50000;
var COMMAND_TIMEOUT_MS = 50000;
var MAX_MESSAGE_BYTES = 40;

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

var RESULT_SUCCESS = 0;
var RESULT_FAILURE = 1;
var RESULT_UNKNOWN = 2;
var RESULT_NOT_SENT = 3;

var QUICK_ACTION_COUNT = 8;
var QUICK_SHORTCUTS = [
  'Hold Up',
  'Hold Select',
  'Hold Down',
  'Hold Back',
  'Tap Up',
  'Tap Down',
  'Combo Back+Up',
  'Combo Up+Down'
];
var QUICK_COMMANDS = [
  {id: 1, label: 'Lock'},
  {id: 3, label: 'Start climate'},
  {id: 4, label: 'Stop climate'},
  {id: 5, label: 'Seat heat on'},
  {id: 6, label: 'Seat heat off'},
  {id: 7, label: 'Wheel heat on'},
  {id: 8, label: 'Wheel heat off'},
  {id: 9, label: 'Battery heat on'},
  {id: 10, label: 'Battery heat off'},
  {id: 11, label: 'Find car'},
  {id: 12, label: 'Flash lights'},
  {id: 13, label: 'Close windows'}
];

var requestInFlight = false;
var abortActiveStatusRequest = null;
var watchReady = false;
var configId = newConfigId();
var commandInFlight = false;
var lastCommandRequestId = null;

function newConfigId() {
  return Math.floor(Math.random() * 0x7ffffffe) + 1;
}

function normalizeServerUrl(url) {
  return String(url).replace(/\/+$/, '');
}

function trim(value) {
  return String(value).replace(/^\s+|\s+$/g, '');
}

function limitTextBytes(value, maxBytes) {
  var text = String(value || '');
  var result = '';
  var used = 0;
  for (var i = 0; i < text.length; i++) {
    var code = text.charCodeAt(i);
    var units = 1;
    var size;
    if (code < 0x80) {
      size = 1;
    } else if (code < 0x800) {
      size = 2;
    } else if (code >= 0xd800 && code <= 0xdbff && i + 1 < text.length) {
      size = 4;
      units = 2;
    } else {
      size = 3;
    }
    if (used + size > maxBytes) {
      break;
    }
    result += text.substr(i, units);
    i += units - 1;
    used += size;
  }
  return result;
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
  message.ErrorText = limitTextBytes(text, MAX_MESSAGE_BYTES);
  sendAppMessage(message);
}

function sendResult(requestId, kind, text) {
  var message = {};
  message.RequestId = requestId;
  message.Result = kind;
  if (text) {
    message.ResultText = limitTextBytes(text, MAX_MESSAGE_BYTES);
  }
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
  message.ConfigId = configId;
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

function abortStatusRequest() {
  if (abortActiveStatusRequest !== null) {
    var abort = abortActiveStatusRequest;
    abortActiveStatusRequest = null;
    abort();
  }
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
    if (abortActiveStatusRequest === cancel) {
      abortActiveStatusRequest = null;
    }
    callback();
  }

  function cancel() {
    finish(function () {
      request.abort();
    });
  }
  abortActiveStatusRequest = cancel;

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

function commandSpec(commandId) {
  switch (commandId) {
    case 1:
      return {path: '/lock'};
    case 2:
      return {path: '/unlock'};
    case 3:
      return {path: '/climate/start'};
    case 4:
      return {path: '/climate/stop'};
    case 5:
      return {path: '/seat-heating', body: '{"on":true}'};
    case 6:
      return {path: '/seat-heating', body: '{"on":false}'};
    case 7:
      return {path: '/steering-wheel-heating', body: '{"on":true}'};
    case 8:
      return {path: '/steering-wheel-heating', body: '{"on":false}'};
    case 9:
      return {path: '/battery-heating/on'};
    case 10:
      return {path: '/battery-heating/off'};
    case 11:
      return {path: '/find-car'};
    case 12:
      return {path: '/flash-lights'};
    case 13:
      return {path: '/close-windows'};
  }
  return null;
}

function isFailureCode(code) {
  switch (code) {
    case 'invalid_api_key':
    case 'unlock_disabled':
    case 'invalid_request':
    case 'not_supported':
    case 'not_found':
    case 'method_not_allowed':
    case 'payload_too_large':
    case 'busy':
    case 'car_unavailable':
    case 'capability_unavailable':
    case 'command_rejected':
    case 'command_failed':
    case 'control_pin_missing':
    case 'control_pin_rejected':
    case 'auth_failed':
    case 'byd_unreachable':
    case 'byd_error':
      return true;
    default:
      return false;
  }
}

function handleCommandResponse(requestId, status, text) {
  if (status === 200) {
    var response;
    try {
      response = JSON.parse(text);
    } catch (err) {
      sendResult(requestId, RESULT_UNKNOWN, '');
      return;
    }
    if (response && response.ok === true) {
      sendResult(requestId, RESULT_SUCCESS, '');
    } else {
      sendResult(requestId, RESULT_UNKNOWN, '');
    }
    return;
  }
  if (status >= 200 && status < 300) {
    sendResult(requestId, RESULT_UNKNOWN, '');
    return;
  }

  var error;
  try {
    error = JSON.parse(text);
  } catch (err) {
    // A proxy or broken server response does not prove the command failed.
    sendResult(requestId, RESULT_UNKNOWN, '');
    return;
  }
  if (!error || typeof error !== 'object') {
    sendResult(requestId, RESULT_UNKNOWN, '');
    return;
  }
  var code = typeof error.code === 'string' ? error.code : '';
  var message = typeof error.message === 'string' ? error.message : '';
  if (code === 'result_unknown') {
    sendResult(requestId, RESULT_UNKNOWN, '');
  } else if (code === 'command_not_sent') {
    sendResult(requestId, RESULT_NOT_SENT, message || 'Command not sent');
  } else if (isFailureCode(code)) {
    sendResult(requestId, RESULT_FAILURE, message || 'Request failed');
  } else {
    sendResult(requestId, RESULT_UNKNOWN, '');
  }
}

function handleCommand(commandId, requestId, configIdFromWatch, quickIndex) {
  if (requestId === lastCommandRequestId) {
    return;
  }
  var quick = quickIndex >= 0;
  if (quick && (commandId === 0 || commandId === 2)) {
    sendResult(requestId, RESULT_FAILURE, 'Command not supported');
    return;
  }
  if (quick) {
    var quickActions = readQuickActions();
    if (quickIndex >= QUICK_ACTION_COUNT || quickActions[quickIndex] !== commandId) {
      sendResult(requestId, RESULT_NOT_SENT, 'Quick action changed');
      return;
    }
  }
  if (!quick && configIdFromWatch !== configId) {
    sendResult(requestId, RESULT_NOT_SENT, 'Status out of date');
    return;
  }
  if (commandInFlight) {
    sendResult(requestId, RESULT_NOT_SENT, 'Command in progress');
    return;
  }
  lastCommandRequestId = requestId;
  var serverUrl = normalizeServerUrl(localStorage.getItem(STORAGE_URL) || '');
  var apiKey = localStorage.getItem(STORAGE_KEY) || '';
  if (!serverUrl || !apiKey) {
    sendResult(requestId, RESULT_NOT_SENT, 'Not configured');
    return;
  }
  var spec = commandSpec(commandId);
  if (!spec) {
    sendResult(requestId, RESULT_FAILURE, 'Command not supported');
    return;
  }

  commandInFlight = true;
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
    commandInFlight = false;
    callback();
  }

  timer = setTimeout(function () {
    finish(function () {
      request.abort();
      sendResult(requestId, RESULT_UNKNOWN, '');
    });
  }, COMMAND_TIMEOUT_MS);

  request.open('POST', serverUrl + spec.path, true);
  request.setRequestHeader('X-API-Key', apiKey);
  if (spec.body) {
    request.setRequestHeader('Content-Type', 'application/json');
  }
  request.timeout = COMMAND_TIMEOUT_MS;

  request.onload = function () {
    finish(function () {
      handleCommandResponse(requestId, request.status, request.responseText);
    });
  };
  request.onerror = function () {
    finish(function () {
      sendResult(requestId, RESULT_UNKNOWN, '');
    });
  };
  request.ontimeout = function () {
    finish(function () {
      sendResult(requestId, RESULT_UNKNOWN, '');
    });
  };

  if (spec.body) {
    request.send(spec.body);
  } else {
    request.send();
  }
}

function isQuickCommand(commandId) {
  return commandId !== 2 && commandSpec(commandId) !== null;
}

function normalizeQuickActions(value) {
  var actions = [];
  for (var i = 0; i < QUICK_ACTION_COUNT; i++) {
    var id = 0;
    if (value && typeof value.length === 'number' && i < value.length && isQuickCommand(value[i])) {
      id = value[i];
    }
    actions.push(id);
  }
  return actions;
}

function supportsQuickActions() {
  try {
    var info = Pebble.getActiveWatchInfo();
    var platform = info && info.platform;
    return platform === 'emery' || platform === 'flint' || platform === 'gabbro';
  } catch (err) {
    return false;
  }
}

function readQuickActions() {
  var stored = localStorage.getItem(STORAGE_QUICK_ACTIONS);
  if (!stored) {
    return normalizeQuickActions(null);
  }
  try {
    return normalizeQuickActions(JSON.parse(stored));
  } catch (err) {
    return normalizeQuickActions(null);
  }
}

function packQuickActions(actions) {
  var packed = 0;
  for (var i = 0; i < QUICK_ACTION_COUNT; i++) {
    var id = isQuickCommand(actions[i]) ? actions[i] : 0;
    packed |= id << (i * 4);
  }
  return packed | 0;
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
  'h2 { margin: 24px 0 16px; font-size: 17px; font-weight: 600; }',
  'input, select { display: block; width: 100%; box-sizing: border-box; margin: 0 0 16px; padding: 12px; border: 1px solid #9ca3af; border-radius: 6px; background: #ffffff; color: #111827; font: inherit; }',
  'input:focus, select:focus { outline: 2px solid #0b63d6; outline-offset: 1px; border-color: #0b63d6; }',
  '.hint { margin: -10px 0 16px; color: #4b5563; font-size: 14px; }',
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
  '    if (!url) {',
  '      showError("Enter a server URL.");',
  '      return;',
  '    }',
  '    if (!/^https?:\\/\\//i.test(url)) {',
  '      showError("Server URL must start with http:// or https://.");',
  '      return;',
  '    }',
  '    var originalUrl = document.getElementById("server_url").defaultValue.replace(/\\/+$/, "");',
  '    var hasKey = form.getAttribute("data-key-saved") === "1";',
  '    var urlChanged = url !== originalUrl;',
  '    if (!key && (!hasKey || urlChanged)) {',
  '      showError(urlChanged ? "Enter the API key for the new server." : "Enter an API key.");',
  '      return;',
  '    }',
  '    error.hidden = true;',
  '    var returnTo = getQueryParam("return_to") || "pebblejs://close#";',
  '    var options = {server_url: url, api_key: key};',
  '    var firstQuickAction = document.getElementById("quick_action_0");',
  '    if (firstQuickAction) {',
  '      var quickActions = [];',
  '      for (var i = 0; i < 8; i++) {',
  '        var select = document.getElementById("quick_action_" + i);',
  '        quickActions.push(select ? parseInt(select.value, 10) || 0 : 0);',
  '      }',
  '      options.quick_actions = quickActions;',
  '    }',
  '    document.location = returnTo + encodeURIComponent(JSON.stringify(options));',
  '  });',
  '})();'
].join('\n');

function buildQuickActionSelect(index, selectedId) {
  var options = [];
  options.push('<option value="0"' + (selectedId === 0 ? ' selected' : '') + '>Open the app</option>');
  for (var i = 0; i < QUICK_COMMANDS.length; i++) {
    var command = QUICK_COMMANDS[i];
    options.push('<option value="' + command.id + '"' + (selectedId === command.id ? ' selected' : '') + '>' + escapeHtml(command.label) + '</option>');
  }
  return [
    '<label for="quick_action_' + index + '">' + escapeHtml(QUICK_SHORTCUTS[index]) + '</label>',
    '<select id="quick_action_' + index + '">' + options.join('') + '</select>'
  ].join('\n');
}

function buildConfigPage(serverUrl, hasKey, quickActions, showQuickActions) {
  var hint = hasKey
    ? 'A key is saved. Leave this field empty to keep it. If you change the server URL, enter the key again.'
    : 'No key is saved. Enter the API key.';
  var page = [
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
    '<form id="config-form" data-key-saved="' + (hasKey ? '1' : '0') + '" novalidate>',
    '<label for="server_url">Server URL</label>',
    '<input id="server_url" type="url" inputmode="url" autocomplete="url" autocapitalize="off" spellcheck="false" placeholder="https://byd.example.com" value="' + escapeHtml(serverUrl) + '">',
    '<label for="api_key">API key</label>',
    '<input id="api_key" type="password" autocomplete="off" autocapitalize="off" spellcheck="false">',
    '<p class="hint">' + hint + '</p>'
  ];
  if (showQuickActions) {
    page.push('<h2>Quick actions</h2>');
    page.push('<p class="hint">Choose the command each watch shortcut sends. Open the app keeps the normal launch.</p>');
    for (var i = 0; i < QUICK_ACTION_COUNT; i++) {
      page.push(buildQuickActionSelect(i, quickActions[i] || 0));
    }
  }
  page = page.concat([
    '<p id="error" role="alert" hidden></p>',
    '<button type="submit">Save</button>',
    '</form>',
    '</main>',
    '<script>' + CONFIG_SCRIPT + '</script>',
    '</body>',
    '</html>'
  ]);
  return page.join('\n');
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
  watchReady = true;
  sendAppMessage({JsReady: 1, QuickActions: packQuickActions(readQuickActions())});
});

Pebble.addEventListener('appmessage', function (event) {
  var payload = event.payload;
  if (!payload) {
    return;
  }
  if (payload.Command !== undefined) {
    handleCommand(
      payload.Command,
      payload.RequestId || 0,
      payload.ConfigId,
      payload.Quick === undefined ? -1 : payload.Quick
    );
  } else if (payload.Request !== undefined) {
    requestStatus();
  }
});

Pebble.addEventListener('showConfiguration', function () {
  var serverUrl = localStorage.getItem(STORAGE_URL) || '';
  var hasKey = (localStorage.getItem(STORAGE_KEY) || '') !== '';
  var quickActions = readQuickActions();
  var page = buildConfigPage(serverUrl, hasKey, quickActions, supportsQuickActions());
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
  if (!serverUrl) {
    return;
  }
  var oldUrl = normalizeServerUrl(localStorage.getItem(STORAGE_URL) || '');
  var oldKey = localStorage.getItem(STORAGE_KEY) || '';
  if (!apiKey) {
    if (!oldKey || serverUrl !== oldUrl) {
      return;
    }
    apiKey = oldKey;
  }
  var quickActions = saved.quick_actions === undefined
    ? readQuickActions()
    : normalizeQuickActions(saved.quick_actions);
  localStorage.setItem(STORAGE_URL, serverUrl);
  localStorage.setItem(STORAGE_KEY, apiKey);
  localStorage.setItem(STORAGE_QUICK_ACTIONS, JSON.stringify(quickActions));
  configId = newConfigId();
  abortStatusRequest();
  if (watchReady) {
    sendAppMessage({SettingsChanged: 1, QuickActions: packQuickActions(quickActions)});
  }
});
