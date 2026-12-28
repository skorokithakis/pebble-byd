# Watch for BYD

An unofficial Pebble watch app for BYD cars, and the small server that it needs.

- `server/`: a Python HTTP service that wraps pybyd. One server serves one car.
- `watch/`: the Pebble app, in C, with PebbleKit JS on the phone.
- `compose.yaml`: stays in the repository root, because Harbormaster looks for it there.

## Rules

- A push to `master` updates the servers of all Harbormaster users. Keep `master` working.
- `compose.yaml` builds the image locally, because Harbormaster restarts an app on a new
  commit, not on a new registry image. Do not add `container_name`.
- Contact BYD only when the watch asks. Polling on a timer drains the car battery.
- Unlock stays off unless the owner turns it on with a server setting.
- Never log credentials, the control PIN, the API key, the VIN or the car location.
- Test with the fake car mode. Never send commands to a real car.
- The watch layout uses the screen bounds and `PBL_ROUND`, not fixed coordinates.
- Decisions are in `.gnosis/` (`gn search`). Tickets are in `.tickets/` (`tk ready`), which
  is not tracked.
