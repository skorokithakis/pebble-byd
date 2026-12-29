# Watch for BYD

Watch for BYD is an unofficial Pebble watch app and a small server for BYD cars. The watch shows battery charge, range, door lock state, climate and heating, and sends remote commands from the watch. One server serves one car.

It is not affiliated with or endorsed by BYD. The app is not in the Pebble app store yet, so you build and install it with the `pebble` tool.

## Warnings

- Use a second BYD account with access to the car and its own control PIN. Signing in from this server can sign you out of the BYD app on your phone.
- China accounts do not work.
- BYD can break this at any time. It is an unofficial API and may stop working after a BYD change.
- Whoever has the API key can control the car. Treat the key like a car key. If you enable `ALLOW_UNLOCK`, they can also unlock the car.
- Frequent refresh can drain the car battery. The server contacts BYD only when a request arrives, so do not poll it on a timer.
- `BYD_BASE_URL` and `BYD_COUNTRY_CODE` must match the account region. The defaults are for Europe. See [Settings](#settings) for what is known about other regions.
- BYD uses only the first 21 characters of a password.
- An HTTPS proxy in front of the server must not retry `POST` requests. A retry can send a car command twice.
- A command result can be unknown. If that happens, the car may have obeyed the command. Check the car before you send the command again.
- The app has not been tested on a real car yet. Use `FAKE_CAR=true` for testing, and do not send commands to a real car while developing.

## What you need

- A machine that stays on with Docker and the Compose plugin, or an existing Harbormaster install.
- A BYD account with access to the car. Use a second account as described in Warnings. You need its login name and password, plus the 6-digit control PIN from the BYD app.
- A way for the phone to reach the server: an HTTPS reverse proxy, Tailscale, or Cloudflare Tunnel. The server itself serves plain HTTP.
- A Pebble watch and phone with the Pebble mobile app.
- The `pebble` tool and SDK to build the watch app until it is in the store.

If you use an AI agent on your server, give it the [agent prompt](#agent-prompt) and it will do the server setup with you. Otherwise, follow one of the next two sections.

## Server setup with Docker Compose

Run these commands on the server, in the repository root.

1. Clone the repository:

   ```sh
   git clone https://github.com/skorokithakis/pebble-byd.git
   cd pebble-byd
   ```

2. Create `.env` in the repository root. Compose reads it from the directory where you run `docker compose`. The repository ignores this file. Put the required lines in it:

   ```sh
   API_KEY=replace-me
   BYD_USERNAME=replace-with-the-byd-account-email-or-phone
   BYD_PASSWORD='replace-with-the-byd-account-password'
   BYD_CONTROL_PIN=replace-with-the-6-digit-control-pin
   ```

   Keep the single quotes around the password. Without them, Compose changes a password that contains `$` or `#`. Then run `chmod 600 .env`, so that other users of the machine cannot read it.

   Generate `API_KEY` with `openssl rand -hex 32` or another random source. The server refuses to start if `API_KEY` is missing or shorter than 32 characters.

   If your account is outside the EU, add the matching `BYD_BASE_URL`, `BYD_COUNTRY_CODE`, `BYD_LANGUAGE` and `BYD_TIME_ZONE` lines. Leave out any optional `BYD_*` line you do not need. Do not write an optional setting with an empty value. See [Settings](#settings).

3. Start the server:

   ```sh
   docker compose up -d --build
   ```

   By default it publishes on `127.0.0.1:8000`, which only accepts connections on the server itself. Set `LISTEN_ADDRESS` and `PORT` in the environment or in `.env` to change the host address and port. The container always listens on port 8000.

4. Check the status from the server:

   ```sh
   sed -n 's/^API_KEY=/X-API-Key: /p' .env | curl -q -sS -o /dev/null -w '%{http_code}\n' -H @- http://127.0.0.1:8000/status
   ```

   The answer must be `200`. This command keeps the key out of the shell history and does not print the location of the car. It reads the status only and sends no car command.

To see logs, run `docker compose logs -f server`. To stop the server, run `docker compose down`.

## Server setup with Harbormaster

Harbormaster finds `compose.yaml` in the repository root. Add the app to `harbormaster.yml`:

```yaml
apps:
  pebble-byd:
    url: https://github.com/skorokithakis/pebble-byd.git
    branch: master
    environment_file: secrets/pebble-byd.txt
```

Keep `branch: master`. The `environment_file` path is relative to the directory that holds `harbormaster.yml`, not the repository. Create that file next to `harbormaster.yml`:

```sh
API_KEY=...
BYD_USERNAME=...
BYD_PASSWORD=...
BYD_CONTROL_PIN=...
```

Generate `API_KEY` with `openssl rand -hex 32`. A plain `environment_file` has no comments and no empty lines: every line must be `KEY=value`, and a line without `=` is a fatal error. Add optional `BYD_*` settings on their own lines only when you need them, and leave out the rest. See [Settings](#settings).

Check the status on the machine that runs Harbormaster with the same command as in the Docker Compose setup, but with the path of the environment file in place of `.env`. Change the address in the command if you changed the host address or port.

For installing Harbormaster itself, follow its agent guide at https://harbormaster.readthedocs.io/en/latest/llms.txt.

## HTTPS and reachability

The server serves plain HTTP on port 8000 and binds to `127.0.0.1:8000` by default. The phone must be able to reach the server URL you enter in the watch settings. Pick one route:

**Reverse proxy with HTTPS.** Run a proxy such as Caddy or nginx on the server and forward it to `http://127.0.0.1:8000`. Give the proxy a TLS certificate and use its `https://` address as the watch server URL. Configure the proxy so it does not retry `POST` requests. A retry can send a car command twice.

**Tailscale.** Put the server and the phone on the same tailnet. Use the server's tailnet address in the watch settings. Either set `LISTEN_ADDRESS` to the Tailscale interface address and use `http://<tailnet-address>:8000`, or use Tailscale Serve to put HTTPS in front of `http://127.0.0.1:8000`. Traffic stays inside the tailnet and is encrypted by Tailscale.

**Cloudflare Tunnel.** Run `cloudflared` on the server and point a public hostname at `http://127.0.0.1:8000`. Use the `https://` hostname in the watch settings. The hostname is public, so the API key is the only thing that protects the car. Make sure the tunnel or any proxy in front of the server does not retry `POST` requests.

Enter the final address of the server in the watch settings, not one that redirects. The phone can follow a redirect, and then it sends the API key and the command again to the new address. For example, use the `https://` address if the proxy redirects `http://` to it.

On a trusted local network you can set `LISTEN_ADDRESS=0.0.0.0` and use `http://<server-address>:8000`. Do not expose plain HTTP to the internet.

## Settings

These are the settings the server and `compose.yaml` use. Values come from the environment. Booleans accept `true` or `false`; the server also accepts `1`/`0`, `yes`/`no` and `on`/`off`. An invalid boolean stops the server at startup.

| Setting | Default | Notes |
| --- | --- | --- |
| `API_KEY` | required | At least 32 characters. The server refuses to start if it is missing or shorter. Send it as `X-API-Key`. |
| `BYD_USERNAME` | required unless `FAKE_CAR=true` | BYD account email or phone number. |
| `BYD_PASSWORD` | required unless `FAKE_CAR=true` | BYD account password. BYD uses only the first 21 characters. |
| `BYD_CONTROL_PIN` | unset | 6-digit control PIN from the BYD app. Needed for commands; status can work without it. |
| `BYD_VIN` | the only car | Selects one car from the account. Optional when the account has one car. Required when it has more than one: without it the server refuses status and commands, and the watch shows "Set BYD_VIN on server". |
| `BYD_BASE_URL` | `https://dilinkappoversea-eu.byd.auto` | Optional. Must match the account region. |
| `BYD_COUNTRY_CODE` | `NL` | Optional. ISO country code for the account region. |
| `BYD_LANGUAGE` | `en` | Optional. Language code. |
| `BYD_TIME_ZONE` | `Europe/Amsterdam` | Optional. IANA time zone. |
| `BYD_IDENTIFIER_TYPE` | `0` | Optional. `0` is email; other values are for accounts registered another way, such as phone. |
| `ALLOW_UNLOCK` | off | Optional. Set to `true` to allow the unlock command. |
| `FAKE_CAR` | off | Optional. `true` uses an in-memory fake car and never contacts BYD. |
| `LISTEN_ADDRESS` | `127.0.0.1` | Compose only. Host address for the published port. |
| `PORT` | `8000` | Compose only. Host port for the published port. The container always listens on 8000. |

Optional `BYD_*` settings must be left out when you do not need them. Do not write them with an empty value. An empty `BYD_BASE_URL=` is passed through to the container and is not the same as leaving the line out.

`compose.yaml` passes only the settings in the table into the container. Other pybyd variables have no effect unless you add them to `compose.yaml`.

The default BYD settings are for the EU: `BYD_BASE_URL=https://dilinkappoversea-eu.byd.auto`, `BYD_COUNTRY_CODE=NL`, `BYD_LANGUAGE=en`, `BYD_TIME_ZONE=Europe/Amsterdam`. These are pybyd's defaults. The pybyd repository includes reference captures for an AU endpoint, `https://dilinkappoversea-au.byd.auto`, and no other regional base URLs. For any other region, find the correct `BYD_BASE_URL` and `BYD_COUNTRY_CODE` by checking pybyd's repository and issues or by capturing the base URL from the BYD app's network traffic. Do not guess a base URL.

If a phone is lost or the API key leaks, replace the key. Set a new `API_KEY` in the settings file and restart the server. Harbormaster restarts the app when the configuration changes; with plain Docker Compose, run `docker compose up -d`. Then enter the new key in the watch settings.

## Watch app setup

The watch app is not in the Pebble app store yet. Build and install it with the `pebble` tool. Install the tool and SDK first; Pebble's guide is at https://developer.repebble.com/guides/tools-and-resources/pebble-tool/.

Build in the `watch/` directory:

```sh
cd watch
pebble build
```

This writes `build/watch.pbw`. The app supports aplite, basalt, chalk, diorite, emery, flint and gabbro; gabbro is the main target.

To install on a physical watch, enable the Developer Connection in the Pebble mobile app. In the Pebble app, open the Devices tab, open the watch menu and turn on Dev Connection. For the LAN connection, also enable Settings > Phone > Connectivity > Use LAN developer connection and note the IPv4 address, then run:

```sh
pebble install --phone <phone-ip>
```

For the CloudPebble connection, run `pebble login` and then `pebble install --phone`. For the emulator, run:

```sh
pebble install --emulator gabbro
```

On the watch, open Watch for BYD, then open its settings in the Pebble mobile app. Enter the server URL (it must start with `http://` or `https://`) and the API key. The settings page is built into the app and needs no external page.

## What the watch shows

The first screen shows battery percent, range in km, lock state, climate state and the age of the car's data. The second screen shows seat heating, steering wheel heating, battery heating and GPS coordinates when the car reports them. Unknown values show as unknown.

The actions menu has refresh and the server commands: lock, unlock (only when `ALLOW_UNLOCK` is on, with a confirmation screen), climate start and stop, seat heating on and off, steering wheel heating on and off, battery heating on and off, find car, flash lights, and close windows.

A command shows "Sending..." until the server answers. The watch vibrates for the result, then shows success or the server's error message. The watch refreshes the status after a command.

`locked` is `true` only when all four main doors report locked. It is `false` if any main door or the sliding door reports unlocked. Otherwise it is unknown. It is often unknown while the car is parked. A sliding door that sends no data does not count.

If the result is unknown, the car may have obeyed the command. Check the car before sending it again. The server sends each command at most once and never retries it.

The watch shows "Wrong API key" when the key is rejected and "Server unreachable" when it cannot reach the server.

## Quick actions

Quick actions are supported on emery, flint and gabbro watches. The Quick actions section is hidden on aplite, basalt, chalk and diorite, which do not provide the quick launch action API.

Assign the app to a quick launch shortcut in the watch settings, then choose a command for that shortcut in the app settings. The Quick actions section has one select for each shortcut: hold Up, hold Select, hold Down, hold Back, tap Up, tap Down, Back+Up, and Up+Down. Each shortcut can send one command, or "Open the app" (the default) for the normal launch. Refresh and Unlock are not available as quick actions. Changing quick actions does not need the API key again.

When a mapped shortcut starts the app, the watch shows "Sending..." with the command and waits for the phone. On success it vibrates and returns to the watchface. On failure it shows the result or error screen, and any button closes the app. A quick action does not request the car status before or after the command. The phone sends the mapping to the watch, which saves it, so the watch knows at launch whether the shortcut has a command.

## Updates

For plain Docker Compose, pull the repository and rebuild:

```sh
git pull
docker compose up -d --build
```

If you changed `.env`, run `docker compose up -d` to recreate the container with the new environment.

For Harbormaster, each run pulls `master` and restarts the app when there are new commits or the stanza changes. A push to `master` updates every Harbormaster user, so keep `master` working.

For the watch app, pull the repository, run `pebble build`, and install it again with `pebble install`. It is not in the store yet.

## Development

The server needs Python 3.13 or newer and uv. pybyd is pinned to 0.0.99. From `server/`, run the same checks as CI:

```sh
cd server
uv sync --frozen
uv run --frozen ruff check .
uv run --frozen ruff format --check .
uv run --frozen mypy app.py tests
uv run --frozen pytest -q
```

For a server without BYD credentials, use the fake car mode. From the repository root:

```sh
API_KEY=0123456789abcdef0123456789abcdef FAKE_CAR=true docker compose up --build
```

`FAKE_CAR=true` keeps car state in memory and never contacts BYD. Check it with:

```sh
curl -fsS -H 'X-API-Key: 0123456789abcdef0123456789abcdef' http://127.0.0.1:8000/status
```

Build the watch and run it on the emulator against the fake server with `pebble build` and `pebble install --emulator gabbro`. Use only a dummy key in the emulator, because other machines on your network can reach its settings page.

The full HTTP API is in `server/API.md`. The licence is MIT; see `LICENSE`.

## Agent prompt

Copy this prompt and paste it into an agent that can work on your server. It works on its own, with no other context.

```text
Set up the server for Watch for BYD from https://github.com/skorokithakis/pebble-byd (branch master, MIT licence). Read README.md and AGENTS.md in the repository first.

Before changing anything, ask me:
1. Should the server run under plain Docker Compose or under Harbormaster?
2. How will my phone reach the server: a reverse proxy with HTTPS, Tailscale, Cloudflare Tunnel, or something else?
3. In which country is my BYD account registered? If it is outside Europe, read the Settings section of README.md and do not guess a base URL.

For Harbormaster, follow https://harbormaster.readthedocs.io/en/latest/llms.txt and add this app to harbormaster.yml under apps with the repository URL, branch: master, and an environment_file path relative to the Harbormaster config directory. The environment_file is a plain key=value file with no comments or empty lines. Create it if it is missing; if it exists, keep any BYD values already in it. Do not commit it.

For plain Docker Compose, clone the repository on the server if it is not already there. Create .env in the repository root if it is missing; if it exists, keep any BYD values already in it. Compose reads .env from the directory you run docker compose in, and the repository already ignores .env. Do not commit it.

Settings file rules for both modes:
- If the settings file has no API_KEY, generate one with `openssl rand -hex 32` and write it into the file without printing it. If it already has one, keep it.
- Create the required lines BYD_USERNAME, BYD_PASSWORD and BYD_CONTROL_PIN as placeholders for me to fill in, or keep them if they are already set. Tell me to edit the settings file directly and never ask me for these values in this chat. Do not print them.
- Leave ALLOW_UNLOCK off (omit it or set it to false) unless I explicitly ask you to turn it on.
- Set optional BYD_* settings only when needed (BYD_BASE_URL, BYD_COUNTRY_CODE, BYD_LANGUAGE, BYD_TIME_ZONE, BYD_IDENTIFIER_TYPE, BYD_VIN). Set BYD_VIN when the account has more than one car. Leave a setting out instead of leaving it blank. The defaults are EU settings.
- In .env, put single quotes around the BYD_PASSWORD value, because Compose changes unquoted values that contain $ or #. In a Harbormaster environment_file, do not add quotes.
- Set the mode of the settings file to 600.
- Do not commit the settings file, and do not print any key or secret in the chat.

After I have filled in the file:
- Plain Docker Compose: run `docker compose up -d --build`. Keep the default 127.0.0.1:8000 binding unless the way my phone reaches the server needs something else.
- Harbormaster: make sure the Harbormaster run succeeds.
- If I chose a reverse proxy, Tailscale or Cloudflare Tunnel, help me expose the server and tell me the URL to use. Do not expose plain HTTP to the internet. Make sure any proxy in front of the server does not retry POST requests.

Check the result with GET /status only. The response contains the location of my car, so do not print it. Use this command, with the path of the settings file in place of SETTINGS_FILE. It must print 200:
sed -n 's/^API_KEY=/X-API-Key: /p' SETTINGS_FILE | curl -q -sS -o /dev/null -w '%{http_code}\n' -H @- http://127.0.0.1:8000/status
Then run it with the URL that my phone will use. That URL must also print 200 directly, without a redirect. Do not call any POST endpoint, do not send any car command, and do not test lock, unlock, climate, heating, find-car, flash-lights, close-windows or any other command. Never send a car command from this setup.

Finish by telling me:
- where the settings file is,
- where to read the API key for the watch settings page,
- the server URL to enter on the phone,
- that the watch app needs to be built and installed with the pebble tool (see README.md).
```
