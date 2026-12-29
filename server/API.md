# Server API

The watch and its phone-side JavaScript talk to this HTTP service. Every response is JSON
and carries `Cache-Control: no-store`.

## Authentication

Send the server's API key in the `X-API-Key` header on every request:

```
X-API-Key: <API_KEY>
```

`API_KEY` is set in the server environment and must be at least 32 characters. A missing or
wrong key returns `401` with code `invalid_api_key`.

## Errors

Every error, including `404`, `405` and malformed bodies, has the same shape:

```json
{"code": "unlock_disabled", "message": "Unlock is disabled"}
```

`code` is stable and is meant for program logic. `message` is short and is meant to be shown
on the watch.

| HTTP | `code` | `message` | Meaning |
|---|---|---|---|
| 401 | `invalid_api_key` | `Wrong API key` | Missing or wrong `X-API-Key` header. |
| 403 | `unlock_disabled` | `Unlock is disabled` | `ALLOW_UNLOCK` is off. |
| 400 | `invalid_request` | `Bad request` | Malformed JSON body or missing boolean `on`. |
| 400 | `not_supported` | `Command not supported` | The car does not support this command. |
| 404 | `not_found` | `Not found` | Unknown path. |
| 405 | `method_not_allowed` | `Method not allowed` | Wrong HTTP method for the path. |
| 413 | `payload_too_large` | `Body too large` | Request body exceeds 1024 bytes. |
| 503 | `busy` | `Command in progress` | This server already runs a command; it is not queued. |
| 503 | `busy` | `Car busy, try again` / `Service busy, try again` | BYD reported busy before the command was sent. |
| 503 | `car_unavailable` | `Car unavailable` | The car could not be reached. |
| 503 | `capability_unavailable` | `Capabilities unavailable` | The car's capability list could not be read; try again. |
| 503 | `command_not_sent` | `Command not sent` | The caller went away before the command was sent. |
| 504 | `command_not_sent` | `Command not sent` | The request timed out before the command was sent. It is safe to send it again. |
| 504 | `result_unknown` | `Result unknown` | The command may have reached the car, but was not confirmed. Never resend it automatically. |
| 504 | `status_timeout` | `Status timed out` | Reading the car status took too long. |
| 502 | `command_rejected` | `Car rejected command` | The car explicitly refused the command. |
| 502 | `command_failed` | `Command failed` | The command failed. |
| 502 | `control_pin_missing` | `Control PIN not set` | No BYD control PIN is configured. |
| 502 | `control_pin_rejected` | `Control PIN rejected` | BYD rejected the control PIN. |
| 502 | `auth_failed` | `BYD login failed` | BYD rejected the account credentials. |
| 502 | `byd_unreachable` | `BYD unreachable` | The BYD service could not be reached. |
| 502 | `byd_error` | `BYD error` | Another BYD API error. |
| 502 | `byd_error` | `Car not in account` | The selected car is no longer in the BYD account. |
| 502 | `byd_error` | `Set BYD_VIN on server` | The BYD account has more than one car and no `BYD_VIN` is configured. |
| 500 | `internal_error` | `Server error` | Unexpected server error. |
| other | `http_error` | `Request error` | Another HTTP error. |

## `GET /status`

Returns the car's current state. Values that are unknown, negative, non-finite or
unrecognised, and coordinates outside their valid ranges, are `null`. `locked` is `false` if any of the five door lock values is unlocked, `true` only if
all four main doors are locked, and `null` otherwise. A sliding door lock is ignored unless
it reports unlocked. `updated_at` is the car's own telemetry timestamp in Unix seconds.

```json
{
  "battery_percent": 72.5,
  "range_km": 310.0,
  "locked": true,
  "climate": false,
  "seat_heating": false,
  "steering_wheel_heating": false,
  "battery_heating": false,
  "latitude": 52.3702,
  "longitude": 4.8952,
  "updated_at": 1765813250,
  "unlock_allowed": false
}
```

| Field | Type | Meaning |
|---|---|---|
| `battery_percent` | number or null | State of charge, 0 to 100. |
| `range_km` | number or null | Remaining range in kilometres. |
| `locked` | boolean or null | Door lock state. |
| `climate` | boolean or null | Whether climate control is running. |
| `seat_heating` | boolean or null | Whether driver seat heating is on. |
| `steering_wheel_heating` | boolean or null | Whether steering wheel heating is on. |
| `battery_heating` | boolean or null | Whether battery heating is on. |
| `latitude` | number or null | GPS latitude. |
| `longitude` | number or null | GPS longitude. |
| `updated_at` | integer or null | Car telemetry timestamp in Unix seconds. |
| `unlock_allowed` | boolean | Whether `POST /unlock` is enabled on the server. |

The server waits up to about 40 seconds for `/status` and then returns `status_timeout`.

## Commands

Every command is a `POST` with no required body. The server waits until the car confirms the
command and then returns `200` with `{"ok": true}`, or returns an error. Only an explicit
car confirmation returns `{"ok": true}`: a refusal returns `command_rejected` or
`command_failed`, and a pending or unconfirmed outcome returns `result_unknown`. A command
that is not confirmed within about 40 seconds also returns `result_unknown`. If the timeout
happens before the command was sent, the server returns `command_not_sent` instead.

If another command is still in progress, the server immediately returns `busy` with
`Command in progress`; it does not queue commands. `busy` also means BYD reported busy before
the command was sent; an unconfirmed second attempt is `result_unknown`.

`POST /seat-heating` and `POST /steering-wheel-heating` accept an optional JSON body:

```json
{"on": false}
```

With an empty body, `on` defaults to `true`. A non-empty body must be a JSON object with a
boolean `on` field; anything else returns `invalid_request`. Bodies are limited to 1024
bytes.

| Method | Path | Action |
|---|---|---|
| POST | `/lock` | Lock all doors. |
| POST | `/unlock` | Unlock all doors. Refused with `unlock_disabled` unless `ALLOW_UNLOCK` is on. |
| POST | `/climate/start` | Start climate control at 21 °C for 20 minutes, using the car's temperature scale. |
| POST | `/climate/stop` | Stop climate control, including seat and steering wheel heating. |
| POST | `/seat-heating` | Turn driver seat heating on (`{"on": true}`, default) or off (`{"on": false}`). |
| POST | `/steering-wheel-heating` | Turn steering wheel heating on (`{"on": true}`, default) or off (`{"on": false}`). |
| POST | `/battery-heating/on` | Turn battery heating on. |
| POST | `/battery-heating/off` | Turn battery heating off. |
| POST | `/find-car` | Find the car (horn and lights). |
| POST | `/flash-lights` | Flash the lights. |
| POST | `/close-windows` | Close all windows. |

## Timeouts, retries and proxies

The server sends each command at most once. It never retries a command, including after
`result_unknown`. If a command's result is unknown, the watch must show that the result is
unknown and must not automatically resend it, because the car may have received it.

A lost connection, a proxy timeout, or any response that is not the documented JSON also
means the command result is unknown. The watch must not treat that as a failed command or
resend it automatically.

A reverse proxy in front of the server must not retry `POST` requests on its own. Configure
it so that only the watch decides whether to send a command again.
