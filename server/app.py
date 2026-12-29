"""HTTP service that wraps pybyd for the Watch for BYD Pebble app."""

from __future__ import annotations

import asyncio
import contextlib
import hmac
import json
import logging
import math
import os
import time
from collections.abc import AsyncIterator, Awaitable, Callable
from dataclasses import dataclass
from enum import StrEnum

import aiohttp
from aiohttp import web
from pybyd import (
    BydApiError,
    BydAuthenticationError,
    BydClient,
    BydConfig,
    BydControlPasswordError,
    BydDataUnavailableError,
    BydEndpointNotSupportedError,
    BydError,
    BydRateLimitError,
    BydRemoteControlError,
    BydServiceBusyError,
    BydTransportError,
)
from pybyd.models import (
    BatteryHeatParams,
    ClimateStartParams,
    ControlState,
    GpsInfo,
    LockState,
    RemoteControlResult,
    SeatClimateParams,
    SeatHeatVentState,
    VehicleRealtimeData,
    minutes_to_time_span,
)

logger = logging.getLogger(__name__)

COMMAND_TIMEOUT_SECONDS = 40.0
STATUS_TIMEOUT_SECONDS = 40.0
BODY_LIMIT_BYTES = 1024
GPS_NULL_ISLAND_THRESHOLD = 0.1
API_KEY_HEADER = "X-API-Key"
KM_UNITS = frozenset({"km", "kilometer", "kilometers", "kilometre", "kilometres", "公里"})
TRIGGER_PATHS = ("/control/remoteControl", "/control/remoteControlBatteryHeat")
REDIRECT_STATUSES = frozenset({301, 302, 303, 307, 308})


class ConfigError(Exception):
    """Invalid server configuration."""


class ApiError(Exception):
    """An error that is returned to the watch with a stable code."""

    def __init__(self, status: int, code: str, message: str) -> None:
        self.status = status
        self.code = code
        self.message = message
        super().__init__(code)


class Command(StrEnum):
    LOCK = "lock"
    UNLOCK = "unlock"
    CLIMATE_START = "climate_start"
    CLIMATE_STOP = "climate_stop"
    SEAT_HEATING = "seat_heating"
    STEERING_WHEEL_HEATING = "steering_wheel_heating"
    BATTERY_HEATING_ON = "battery_heating_on"
    BATTERY_HEATING_OFF = "battery_heating_off"
    FIND_CAR = "find_car"
    FLASH_LIGHTS = "flash_lights"
    CLOSE_WINDOWS = "close_windows"


@dataclass(frozen=True)
class Settings:
    api_key: str
    allow_unlock: bool
    fake_car: bool
    byd_vin: str | None
    byd_config: BydConfig | None


@dataclass(frozen=True)
class CarStatus:
    battery_percent: float | None
    range_km: float | None
    locked: bool | None
    climate: bool | None
    seat_heating: bool | None
    steering_wheel_heating: bool | None
    battery_heating: bool | None
    latitude: float | None
    longitude: float | None
    updated_at: int | None

    def as_json(self) -> dict[str, float | bool | None]:
        return {
            "battery_percent": self.battery_percent,
            "range_km": self.range_km,
            "locked": self.locked,
            "climate": self.climate,
            "seat_heating": self.seat_heating,
            "steering_wheel_heating": self.steering_wheel_heating,
            "battery_heating": self.battery_heating,
            "latitude": self.latitude,
            "longitude": self.longitude,
            "updated_at": self.updated_at,
        }


class CommandGuard:
    def __init__(self, can_send: Callable[[], bool], deadline: float | None = None) -> None:
        self._can_send = can_send
        self.deadline = deadline if deadline is not None else float("inf")
        self.triggered = False

    def check_and_mark_triggered(self) -> None:
        if self.triggered:
            raise AssertionError("command already triggered")
        if not self._can_send() or time.monotonic() >= self.deadline:
            raise ApiError(503, "command_not_sent", "Command not sent")
        self.triggered = True


def _parse_bool_env(name: str, default: bool) -> bool:
    raw = os.environ.get(name)
    if raw is None or raw == "":
        return default
    normalized = raw.strip().lower()
    if normalized in {"1", "true", "yes", "on"}:
        return True
    if normalized in {"0", "false", "no", "off"}:
        return False
    raise ConfigError(f"{name} must be true or false")


def load_settings() -> Settings:
    api_key = os.environ.get("API_KEY", "")
    if len(api_key) < 32:
        raise ConfigError("API_KEY must be set and at least 32 characters long")
    allow_unlock = _parse_bool_env("ALLOW_UNLOCK", False)
    fake_car = _parse_bool_env("FAKE_CAR", False)
    byd_vin = os.environ.get("BYD_VIN") or None
    byd_config: BydConfig | None = None
    if not fake_car:
        try:
            # Nothing may run between HTTP requests, so never start pybyd's MQTT listener.
            byd_config = BydConfig.from_env(mqtt_enabled=False)
        except (ValueError, TypeError) as exc:
            raise ConfigError("BYD_* environment variables are invalid or incomplete") from exc
    return Settings(
        api_key=api_key,
        allow_unlock=allow_unlock,
        fake_car=fake_car,
        byd_vin=byd_vin,
        byd_config=byd_config,
    )


def _seat_heating_state(state: SeatHeatVentState | None) -> bool | None:
    if state is None or state in (SeatHeatVentState.UNKNOWN, SeatHeatVentState.NO_DATA):
        return None
    return state in (SeatHeatVentState.LOW, SeatHeatVentState.HIGH)


def _locked_state(realtime: VehicleRealtimeData) -> bool | None:
    # Most cars have no sliding door, and an unavailable or unknown sliding lock
    # reading does not show that one exists. Only an explicit UNLOCKED sliding
    # lock counts; otherwise the four main doors decide.
    main_doors = [
        realtime.left_front_door_lock,
        realtime.right_front_door_lock,
        realtime.left_rear_door_lock,
        realtime.right_rear_door_lock,
    ]
    if realtime.sliding_door_lock == LockState.UNLOCKED or any(lock == LockState.UNLOCKED for lock in main_doors):
        return False
    if all(lock == LockState.LOCKED for lock in main_doors):
        return True
    return None


def _battery_percent(realtime: VehicleRealtimeData) -> float | None:
    value = realtime.elec_percent if realtime.elec_percent is not None else realtime.power_battery
    if value is None or not math.isfinite(value) or not 0 <= value <= 100:
        return None
    return value


def _range_km(realtime: VehicleRealtimeData) -> float | None:
    value = realtime.endurance_mileage
    if value is not None and math.isfinite(value) and value >= 0:
        return value
    value = realtime.endurance_mileage_v2
    unit = realtime.endurance_mileage_v2_unit
    if (
        value is not None
        and math.isfinite(value)
        and value >= 0
        and unit is not None
        and unit.strip().lower() in KM_UNITS
    ):
        return value
    return None


def _battery_heating_state(value: int | None) -> bool | None:
    if value is None or value < 0:
        return None
    if value == 0:
        return False
    if value == 1:
        return True
    return None


def _updated_at(realtime: VehicleRealtimeData | None) -> int | None:
    if realtime is None or realtime.timestamp is None:
        return None
    return int(realtime.timestamp.timestamp())


def _valid_coordinates(gps: GpsInfo | None) -> tuple[float | None, float | None]:
    if gps is None:
        return None, None
    latitude, longitude = gps.latitude, gps.longitude
    if latitude is None or longitude is None:
        return None, None
    if not (math.isfinite(latitude) and math.isfinite(longitude)):
        return None, None
    if not (-90 <= latitude <= 90 and -180 <= longitude <= 180):
        return None, None
    if abs(latitude) < GPS_NULL_ISLAND_THRESHOLD and abs(longitude) < GPS_NULL_ISLAND_THRESHOLD:
        return None, None
    return latitude, longitude


def status_from_realtime(realtime: VehicleRealtimeData | None, gps: GpsInfo | None) -> CarStatus:
    latitude, longitude = _valid_coordinates(gps)
    updated_at = _updated_at(realtime)
    if realtime is None:
        return CarStatus(
            battery_percent=None,
            range_km=None,
            locked=None,
            climate=None,
            seat_heating=None,
            steering_wheel_heating=None,
            battery_heating=None,
            latitude=latitude,
            longitude=longitude,
            updated_at=None,
        )
    return CarStatus(
        battery_percent=_battery_percent(realtime),
        range_km=_range_km(realtime),
        locked=_locked_state(realtime),
        climate=realtime.is_ac_running,
        seat_heating=_seat_heating_state(realtime.main_seat_heat_state),
        steering_wheel_heating=realtime.is_steering_wheel_heating,
        battery_heating=_battery_heating_state(realtime.battery_heat_state),
        latitude=latitude,
        longitude=longitude,
        updated_at=updated_at,
    )


class CarBackend:
    async def get_status(self) -> CarStatus:
        raise NotImplementedError

    async def run(self, command: Command, on: bool = True, *, guard: CommandGuard) -> None:
        raise NotImplementedError

    async def close(self) -> None:
        return None


SETTINGS_KEY: web.AppKey[Settings] = web.AppKey("settings", Settings)
BACKEND_KEY: web.AppKey[CarBackend] = web.AppKey("backend", CarBackend)


class CommandCoordinator:
    def __init__(self) -> None:
        self.in_progress = False


COMMAND_COORDINATOR_KEY: web.AppKey[CommandCoordinator] = web.AppKey("command_coordinator", CommandCoordinator)


class FakeCar(CarBackend):
    """In-memory car for development without BYD credentials or network access."""

    def __init__(self) -> None:
        self._battery_percent = 72.5
        self._range_km = 310.0
        self._locked = True
        self._climate = False
        self._seat_heating = False
        self._steering_wheel_heating = False
        self._battery_heating = False
        self._latitude = 52.3702
        self._longitude = 4.8952

    async def get_status(self) -> CarStatus:
        return CarStatus(
            battery_percent=self._battery_percent,
            range_km=self._range_km,
            locked=self._locked,
            climate=self._climate,
            seat_heating=self._seat_heating,
            steering_wheel_heating=self._steering_wheel_heating,
            battery_heating=self._battery_heating,
            latitude=self._latitude,
            longitude=self._longitude,
            updated_at=int(time.time()),
        )

    async def run(self, command: Command, on: bool = True, *, guard: CommandGuard) -> None:
        guard.check_and_mark_triggered()
        if command is Command.LOCK:
            self._locked = True
        elif command is Command.UNLOCK:
            self._locked = False
        elif command is Command.CLIMATE_START:
            self._climate = True
        elif command is Command.CLIMATE_STOP:
            self._climate = False
            self._seat_heating = False
            self._steering_wheel_heating = False
        elif command is Command.SEAT_HEATING:
            self._seat_heating = on
        elif command is Command.STEERING_WHEEL_HEATING:
            self._steering_wheel_heating = on
        elif command is Command.BATTERY_HEATING_ON:
            self._battery_heating = True
        elif command is Command.BATTERY_HEATING_OFF:
            self._battery_heating = False
        elif command in (Command.FIND_CAR, Command.FLASH_LIGHTS, Command.CLOSE_WINDOWS):
            return
        else:
            raise AssertionError(f"unhandled command {command}")


def _specific_byd_error(exc: Exception) -> ApiError | None:
    if isinstance(exc, BydControlPasswordError):
        if exc.code == "no_pin":
            return ApiError(502, "control_pin_missing", "Control PIN not set")
        return ApiError(502, "control_pin_rejected", "Control PIN rejected")
    if isinstance(exc, BydRemoteControlError):
        if exc.code == "2":
            return ApiError(502, "command_rejected", "Car rejected command")
        if exc.code == "1001":
            return ApiError(502, "command_failed", "Command failed")
        return ApiError(504, "result_unknown", "Result unknown")
    if isinstance(exc, BydRateLimitError):
        return ApiError(503, "busy", "Car busy, try again")
    if isinstance(exc, BydEndpointNotSupportedError):
        return ApiError(400, "not_supported", "Command not supported")
    return None


def _post_trigger_error(exc: Exception, guard: CommandGuard) -> ApiError:
    if isinstance(exc, ApiError):
        return exc
    specific = _specific_byd_error(exc)
    if specific is not None:
        return specific
    if not guard.triggered:
        return ApiError(503, "command_not_sent", "Command not sent")
    return ApiError(504, "result_unknown", "Result unknown")


def _require_confirmed_result(result: RemoteControlResult) -> None:
    if result.success is True and result.control_state == ControlState.SUCCESS:
        return
    if result.control_state == ControlState.FAILURE:
        raise ApiError(502, "command_rejected", "Car rejected command")
    raise ApiError(504, "result_unknown", "Result unknown")


class PybydCar(CarBackend):
    """One BYD car, reached through pybyd only while a request is being served."""

    def __init__(self, config: BydConfig, configured_vin: str | None) -> None:
        self._config = config
        self._configured_vin = configured_vin
        self._client: BydClient | None = None
        self._session: aiohttp.ClientSession | None = None
        self._vin: str | None = None
        self._lock = asyncio.Lock()
        self._active_guard: CommandGuard | None = None
        self._capabilities_failed = False

    async def _middleware(
        self,
        request: aiohttp.ClientRequest,
        handler: aiohttp.ClientHandlerType,
    ) -> aiohttp.ClientResponse:
        guard = self._active_guard
        if guard is not None and request.url.path.endswith(TRIGGER_PATHS):
            if guard.triggered:
                raise ApiError(504, "result_unknown", "Result unknown")
            guard.check_and_mark_triggered()
        response = await handler(request)
        if response.status in REDIRECT_STATUSES:
            response.close()
            if guard is not None and guard.triggered:
                raise ApiError(504, "result_unknown", "Result unknown")
            raise ApiError(502, "byd_unreachable", "BYD unreachable")
        return response

    async def _ensure_ready_locked(self) -> tuple[BydClient, str]:
        if self._client is not None and self._vin is not None:
            return self._client, self._vin
        session = aiohttp.ClientSession(
            cookie_jar=aiohttp.CookieJar(unsafe=True),
            middlewares=[self._middleware],
        )
        client = BydClient(self._config, session=session)
        try:
            await client.async_start()
            vehicles = await client.get_vehicles()
            if self._vin is not None:
                if not any(item.vin == self._vin for item in vehicles):
                    raise ApiError(502, "byd_error", "Car not in account")
                vin = self._vin
            elif self._configured_vin is not None:
                vehicle = next((item for item in vehicles if item.vin == self._configured_vin), None)
                if vehicle is None:
                    raise ApiError(502, "byd_error", "Car not in account")
                vin = vehicle.vin
            else:
                if not vehicles:
                    raise BydError("The BYD account has no vehicles")
                # Nothing guarantees the order of the BYD vehicle list, so the first car
                # could be a different car after a restart. A command to the wrong car
                # is worse than an error, so the owner must choose with BYD_VIN.
                if len(vehicles) > 1:
                    raise ApiError(502, "byd_error", "Set BYD_VIN on server")
                vin = vehicles[0].vin
        except BaseException:
            try:
                await client.async_close()
            finally:
                await session.close()
            raise
        self._client = client
        self._session = session
        self._vin = vin
        self._capabilities_failed = False
        return client, vin

    async def _discard_client_locked(self) -> None:
        client = self._client
        session = self._session
        self._client = None
        self._session = None
        self._capabilities_failed = False
        if client is not None:
            try:
                await client.async_close()
            finally:
                if session is not None:
                    await session.close()
        elif session is not None:
            await session.close()

    async def _discard_after_error_locked(self) -> None:
        with contextlib.suppress(BaseException):
            await asyncio.shield(self._discard_client_locked())

    async def _ensure_command_access_locked(self, client: BydClient, vin: str) -> None:
        if client.commands_enabled:
            return
        try:
            await client.verify_command_access(vin)
        except BydControlPasswordError:
            # pybyd requires a fresh client to retry after a failed PIN verification.
            await self._discard_client_locked()
            raise

    async def _ensure_capabilities_locked(self, client: BydClient, vin: str) -> None:
        capabilities = await client.get_vehicle_capabilities(vin, force_refresh=self._capabilities_failed)
        if capabilities.source.startswith("unknown"):
            self._capabilities_failed = True
            raise ApiError(503, "capability_unavailable", "Capabilities unavailable")
        self._capabilities_failed = False

    async def _get_status_locked(self) -> CarStatus:
        client, vin = await self._ensure_ready_locked()
        realtime: VehicleRealtimeData | None
        try:
            realtime = await client.get_vehicle_realtime(vin)
        except BydDataUnavailableError:
            realtime = None
        gps: GpsInfo | None
        try:
            gps = await client.get_gps_info(vin)
        except (BydDataUnavailableError, BydEndpointNotSupportedError):
            gps = None
        return status_from_realtime(realtime, gps)

    async def get_status(self) -> CarStatus:
        async with self._lock:
            return await self._get_status_locked()

    async def _dispatch(
        self,
        client: BydClient,
        vin: str,
        command: Command,
        *,
        climate_params: ClimateStartParams | None,
        seat_params: SeatClimateParams | None,
        steering_params: SeatClimateParams | None,
    ) -> RemoteControlResult:
        if command is Command.LOCK:
            return await client.lock(vin)
        if command is Command.UNLOCK:
            return await client.unlock(vin)
        if command is Command.CLIMATE_START:
            assert climate_params is not None
            return await client.start_climate(vin, params=climate_params)
        if command is Command.CLIMATE_STOP:
            return await client.stop_climate(vin)
        if command is Command.SEAT_HEATING:
            assert seat_params is not None
            return await client.set_seat_climate(vin, params=seat_params)
        if command is Command.STEERING_WHEEL_HEATING:
            assert steering_params is not None
            return await client.set_seat_climate(vin, params=steering_params)
        if command is Command.BATTERY_HEATING_ON:
            return await client.set_battery_heat(vin, params=BatteryHeatParams(on=True))
        if command is Command.BATTERY_HEATING_OFF:
            return await client.set_battery_heat(vin, params=BatteryHeatParams(on=False))
        if command is Command.FIND_CAR:
            return await client.find_car(vin)
        if command is Command.FLASH_LIGHTS:
            return await client.flash_lights(vin)
        if command is Command.CLOSE_WINDOWS:
            return await client.close_windows(vin)
        raise AssertionError(f"unhandled command {command}")

    async def _run_locked(self, command: Command, on: bool, guard: CommandGuard) -> None:
        client, vin = await self._ensure_ready_locked()
        await self._ensure_command_access_locked(client, vin)
        await self._ensure_capabilities_locked(client, vin)
        climate_params: ClimateStartParams | None = None
        seat_params: SeatClimateParams | None = None
        steering_params: SeatClimateParams | None = None
        if command is Command.CLIMATE_START:
            hvac = await client.get_hvac_status(vin)
            climate_params = ClimateStartParams(
                temperature=21.0,
                time_span=minutes_to_time_span(20),
                temp_offset=hvac.temp_offset,
            )
        elif command is Command.SEAT_HEATING:
            hvac = await client.get_hvac_status(vin)
            seat_params = SeatClimateParams.from_current_state(hvac=hvac).with_change("main_heat", 1 if on else 3)
        elif command is Command.STEERING_WHEEL_HEATING:
            hvac = await client.get_hvac_status(vin)
            steering_params = SeatClimateParams.from_current_state(hvac=hvac).with_change(
                "steering_wheel_heat_state", 1 if on else 3
            )
        await client.ensure_session()
        self._active_guard = guard
        try:
            result = await self._dispatch(
                client,
                vin,
                command,
                climate_params=climate_params,
                seat_params=seat_params,
                steering_params=steering_params,
            )
            _require_confirmed_result(result)
        except BaseException as exc:
            if isinstance(exc, ApiError):
                api_error: ApiError | None = exc
            elif isinstance(exc, Exception):
                api_error = _post_trigger_error(exc, guard)
            else:
                api_error = None
            if guard.triggered and (api_error is None or api_error.code != "command_rejected"):
                await self._discard_after_error_locked()
            if api_error is None:
                raise
            raise api_error from exc
        finally:
            self._active_guard = None

    async def run(self, command: Command, on: bool = True, *, guard: CommandGuard) -> None:
        async with self._lock:
            await self._run_locked(command, on, guard)

    async def close(self) -> None:
        async with self._lock:
            await self._discard_client_locked()


def _map_byd_error(exc: Exception) -> ApiError | None:
    if isinstance(exc, ApiError):
        return exc
    specific = _specific_byd_error(exc)
    if specific is not None:
        return specific
    if isinstance(exc, BydServiceBusyError):
        return ApiError(503, "busy", "Service busy, try again")
    if isinstance(exc, BydDataUnavailableError):
        return ApiError(503, "car_unavailable", "Car unavailable")
    if isinstance(exc, BydAuthenticationError):
        return ApiError(502, "auth_failed", "BYD login failed")
    if isinstance(exc, BydTransportError):
        return ApiError(502, "byd_unreachable", "BYD unreachable")
    if isinstance(exc, (BydApiError, BydError)):
        return ApiError(502, "byd_error", "BYD error")
    return None


def _error_response(status: int, code: str, message: str) -> web.Response:
    return web.json_response(
        {"code": code, "message": message},
        status=status,
        headers={"Cache-Control": "no-store"},
    )


HTTP_ERRORS: dict[int, tuple[str, str]] = {
    400: ("invalid_request", "Bad request"),
    404: ("not_found", "Not found"),
    405: ("method_not_allowed", "Method not allowed"),
    413: ("payload_too_large", "Body too large"),
}


@web.middleware
async def error_middleware(
    request: web.Request,
    handler: Callable[[web.Request], Awaitable[web.StreamResponse]],
) -> web.StreamResponse:
    try:
        response = await handler(request)
    except ApiError as exc:
        return _error_response(exc.status, exc.code, exc.message)
    except web.HTTPException as exc:
        code, message = HTTP_ERRORS.get(exc.status, ("http_error", "Request error"))
        return _error_response(exc.status, code, message)
    except Exception as exc:
        api_error = _map_byd_error(exc)
        if api_error is not None:
            return _error_response(api_error.status, api_error.code, api_error.message)
        logger.error("Unhandled %s while serving %s", type(exc).__name__, request.method)
        return _error_response(500, "internal_error", "Server error")
    response.headers["Cache-Control"] = "no-store"
    return response


def _key_matches(provided: str, expected: str) -> bool:
    return hmac.compare_digest(provided.encode("utf-8"), expected.encode("utf-8"))


@web.middleware
async def api_key_middleware(
    request: web.Request,
    handler: Callable[[web.Request], Awaitable[web.StreamResponse]],
) -> web.StreamResponse:
    settings: Settings = request.app[SETTINGS_KEY]
    provided = request.headers.get(API_KEY_HEADER, "")
    if not _key_matches(provided, settings.api_key):
        raise ApiError(401, "invalid_api_key", "Wrong API key")
    return await handler(request)


def _client_connected(request: web.Request) -> bool:
    transport = request.transport
    return transport is not None and not transport.is_closing()


async def _read_on_flag(request: web.Request) -> bool:
    raw = await request.read()
    if not raw:
        return True
    try:
        body = json.loads(raw)
    except (json.JSONDecodeError, UnicodeDecodeError) as exc:
        raise ApiError(400, "invalid_request", "Bad request") from exc
    if not isinstance(body, dict):
        raise ApiError(400, "invalid_request", "Bad request")
    value = body.get("on")
    if not isinstance(value, bool):
        raise ApiError(400, "invalid_request", "Bad request")
    return value


async def _execute_command(request: web.Request, command: Command, on: bool = True) -> web.Response:
    settings: Settings = request.app[SETTINGS_KEY]
    coordinator = request.app[COMMAND_COORDINATOR_KEY]
    if coordinator.in_progress:
        raise ApiError(503, "busy", "Command in progress")
    if command is Command.UNLOCK and not settings.allow_unlock:
        raise ApiError(403, "unlock_disabled", "Unlock is disabled")
    coordinator.in_progress = True
    try:
        backend: CarBackend = request.app[BACKEND_KEY]
        guard = CommandGuard(
            lambda: _client_connected(request),
            deadline=time.monotonic() + COMMAND_TIMEOUT_SECONDS,
        )
        try:
            async with asyncio.timeout(COMMAND_TIMEOUT_SECONDS):
                await backend.run(command, on=on, guard=guard)
        except TimeoutError as exc:
            if guard.triggered:
                raise ApiError(504, "result_unknown", "Result unknown") from exc
            raise ApiError(504, "command_not_sent", "Command not sent") from exc
    finally:
        coordinator.in_progress = False
    return web.json_response({"ok": True})


async def handle_status(request: web.Request) -> web.Response:
    settings: Settings = request.app[SETTINGS_KEY]
    backend: CarBackend = request.app[BACKEND_KEY]
    try:
        async with asyncio.timeout(STATUS_TIMEOUT_SECONDS):
            status = await backend.get_status()
    except TimeoutError as exc:
        raise ApiError(504, "status_timeout", "Status timed out") from exc
    payload = status.as_json()
    payload["unlock_allowed"] = settings.allow_unlock
    return web.json_response(payload)


async def handle_lock(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.LOCK)


async def handle_unlock(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.UNLOCK)


async def handle_climate_start(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.CLIMATE_START)


async def handle_climate_stop(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.CLIMATE_STOP)


async def handle_seat_heating(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.SEAT_HEATING, on=await _read_on_flag(request))


async def handle_steering_wheel_heating(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.STEERING_WHEEL_HEATING, on=await _read_on_flag(request))


async def handle_battery_heating_on(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.BATTERY_HEATING_ON)


async def handle_battery_heating_off(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.BATTERY_HEATING_OFF)


async def handle_find_car(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.FIND_CAR)


async def handle_flash_lights(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.FLASH_LIGHTS)


async def handle_close_windows(request: web.Request) -> web.Response:
    return await _execute_command(request, Command.CLOSE_WINDOWS)


async def _backend_context(app: web.Application) -> AsyncIterator[None]:
    yield
    backend: CarBackend = app[BACKEND_KEY]
    await backend.close()


def create_app(settings: Settings, backend: CarBackend | None = None) -> web.Application:
    if backend is None:
        if settings.fake_car:
            backend = FakeCar()
        else:
            if settings.byd_config is None:
                raise ConfigError("BYD configuration is required when FAKE_CAR is off")
            backend = PybydCar(settings.byd_config, settings.byd_vin)

    app = web.Application(
        middlewares=[error_middleware, api_key_middleware],
        client_max_size=BODY_LIMIT_BYTES,
    )
    app[SETTINGS_KEY] = settings
    app[BACKEND_KEY] = backend
    app[COMMAND_COORDINATOR_KEY] = CommandCoordinator()
    app.cleanup_ctx.append(_backend_context)
    app.router.add_get("/status", handle_status)
    app.router.add_post("/lock", handle_lock)
    app.router.add_post("/unlock", handle_unlock)
    app.router.add_post("/climate/start", handle_climate_start)
    app.router.add_post("/climate/stop", handle_climate_stop)
    app.router.add_post("/seat-heating", handle_seat_heating)
    app.router.add_post("/steering-wheel-heating", handle_steering_wheel_heating)
    app.router.add_post("/battery-heating/on", handle_battery_heating_on)
    app.router.add_post("/battery-heating/off", handle_battery_heating_off)
    app.router.add_post("/find-car", handle_find_car)
    app.router.add_post("/flash-lights", handle_flash_lights)
    app.router.add_post("/close-windows", handle_close_windows)
    return app


def configure_logging() -> None:
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s %(message)s")
    # Keep pybyd's VIN/payload logs and aiohttp's parser/access logs, which can
    # include request content, out of the server output.
    logging.getLogger("pybyd").setLevel(logging.ERROR)
    logging.getLogger("aiohttp").setLevel(logging.CRITICAL + 1)


def main() -> None:
    configure_logging()
    try:
        settings = load_settings()
    except ConfigError as exc:
        logger.error("%s", exc)
        raise SystemExit(1) from exc
    app = create_app(settings)
    web.run_app(app, host="0.0.0.0", port=8000, access_log=None, handler_cancellation=True)


if __name__ == "__main__":
    main()
