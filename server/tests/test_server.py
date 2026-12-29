from __future__ import annotations

import asyncio
import json
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager
from typing import Any

import pytest
from aiohttp import web
from aiohttp.test_utils import TestClient, TestServer
from pybyd import BydConfig
from pybyd._crypto.aes import aes_decrypt_utf8, aes_encrypt_hex
from pybyd._crypto.bangcle import BangcleCodec
from pybyd._crypto.hashing import md5_hex, pwd_login_key
from pybyd.models import GpsInfo, VehicleRealtimeData

import app as server_app
from app import (
    ApiError,
    Command,
    CommandGuard,
    ConfigError,
    PybydCar,
    Settings,
    create_app,
    load_settings,
    status_from_realtime,
)

API_KEY = "a" * 32
VALID_HEADERS = {"X-API-Key": API_KEY}
VIN = "TESTVIN0000000001"
OTHER_VIN = "TESTVIN0000000002"
PASSWORD = "secret"
CONTROL_PIN = "123456"
SIGN_TOKEN = "sign-token-1234567890"
ENCRY_TOKEN = "encry-token-1234567890"
CONTENT_KEY = md5_hex(ENCRY_TOKEN)


def _fake_settings(*, allow_unlock: bool = False) -> Settings:
    return Settings(
        api_key=API_KEY,
        allow_unlock=allow_unlock,
        fake_car=True,
        byd_vin=None,
        byd_config=None,
    )


@asynccontextmanager
async def _fake_client() -> AsyncIterator[TestClient[web.Request, web.Application]]:
    test_client = TestClient(TestServer(create_app(_fake_settings())))
    await test_client.start_server()
    try:
        yield test_client
    finally:
        await test_client.close()


@asynccontextmanager
async def _unlock_client() -> AsyncIterator[TestClient[web.Request, web.Application]]:
    test_client = TestClient(TestServer(create_app(_fake_settings(allow_unlock=True))))
    await test_client.start_server()
    try:
        yield test_client
    finally:
        await test_client.close()


class StubByd:
    def __init__(self) -> None:
        self.trigger_mode = "success"
        self.vehicles = [VIN]
        self.login_redirect_url: str | None = None
        self.slow_body_delay = 1.05
        self.trigger_started = asyncio.Event()
        self.trigger_release = asyncio.Event()
        self.latest_config_codes: list[str] = []
        self.hvac_code = "0"
        self.hvac_payload: dict[str, Any] = {}
        self.block_realtime = False
        self.realtime_started = asyncio.Event()
        self.realtime_release = asyncio.Event()
        self.paths: list[str] = []
        self.trigger_count = 0
        self.trigger_inners: list[dict[str, Any]] = []
        self._codec = BangcleCodec()
        self._server: TestServer | None = None

    async def start(self) -> str:
        await self._codec.async_load_tables()
        app = web.Application()
        app.router.add_route("*", "/{tail:.*}", self._handle)
        self._server = TestServer(app)
        await self._server.start_server()
        return str(self._server.make_url("/")).rstrip("/")

    async def close(self) -> None:
        if self._server is not None:
            await self._server.close()

    def _wrap(self, payload: dict[str, Any]) -> web.Response:
        envelope = self._codec.encode_envelope(json.dumps(payload, separators=(",", ":")))
        return web.json_response({"response": envelope})

    def _enc(self, obj: Any) -> dict[str, Any]:
        return {
            "code": "0",
            "respondData": aes_encrypt_hex(json.dumps(obj, separators=(",", ":")), CONTENT_KEY),
        }

    def _decode_trigger(self, body: str) -> dict[str, Any]:
        encoded = json.loads(body)["request"]
        outer = json.loads(self._codec.decode_envelope(encoded).decode("utf-8"))
        decoded = json.loads(aes_decrypt_utf8(outer["encryData"], CONTENT_KEY))
        assert isinstance(decoded, dict)
        return decoded

    async def _handle(self, request: web.Request) -> web.StreamResponse:
        self.paths.append(request.path)
        body = await request.text()
        if request.path == "/app/account/login":
            if self.login_redirect_url is not None:
                return web.Response(status=307, headers={"Location": self.login_redirect_url})
            token = {
                "token": {
                    "userId": "u1",
                    "signToken": SIGN_TOKEN,
                    "encryToken": ENCRY_TOKEN,
                    "refreshToken": "refresh-token-1234567890",
                }
            }
            return self._wrap({"code": "0", "respondData": aes_encrypt_hex(json.dumps(token), pwd_login_key(PASSWORD))})
        if request.path == "/app/token/refresh":
            token = {
                "newTokens": {
                    "userId": "u1",
                    "signToken": SIGN_TOKEN,
                    "encryToken": ENCRY_TOKEN,
                    "refreshToken": "refresh-token-1234567890",
                }
            }
            return self._wrap(self._enc(token))
        if request.path == "/app/account/getAllListByUserId":
            return self._wrap(self._enc([{"vin": vin, "energyType": 0} for vin in self.vehicles]))
        if request.path == "/vehicle/vehicleswitch/verifyControlPassword":
            return self._wrap(self._enc({"ok": True}))
        if request.path == "/vehicle/vehicleswitch/getLatestConfig":
            if self.latest_config_codes:
                code = self.latest_config_codes.pop(0)
                if code != "0":
                    return self._wrap({"code": code, "message": "error"})
            vehicle_config = {
                "cfFixedList": [
                    {"functionNo": "1005"},
                    {"functionNo": "1006"},
                    {"functionNo": "1001"},
                ]
            }
            return self._wrap(self._enc({vin: vehicle_config for vin in self.vehicles}))
        if request.path == "/control/getStatusNow":
            if self.hvac_code != "0":
                return self._wrap({"code": self.hvac_code, "message": "error"})
            return self._wrap(self._enc(self.hvac_payload))
        if request.path == "/vehicleInfo/vehicle/vehicleRealTimeRequest":
            if self.block_realtime:
                self.realtime_started.set()
                await self.realtime_release.wait()
            realtime = {
                "onlineState": 1,
                "time": 1700000000,
                "elecPercent": 72,
                "leftFrontDoorLock": 2,
                "rightFrontDoorLock": 2,
                "leftRearDoorLock": 2,
                "rightRearDoorLock": 2,
            }
            return self._wrap(self._enc(realtime))
        if request.path == "/control/getGpsInfo":
            return self._wrap(self._enc({"res": 2, "data": {"latitude": 52.3, "longitude": 4.8}}))
        if request.path in ("/control/remoteControl", "/control/remoteControlBatteryHeat"):
            self.trigger_count += 1
            if self.trigger_mode != "redirect":
                self.trigger_inners.append(self._decode_trigger(body))
            if self.trigger_mode == "success":
                return self._wrap(self._enc({"res": 2}))
            if self.trigger_mode == "failure":
                return self._wrap(self._enc({"res": 3, "message": "refused"}))
            if self.trigger_mode == "pending":
                return self._wrap(self._enc({"result": "accepted"}))
            if self.trigger_mode == "session_error":
                return self._wrap({"code": "1002", "message": "expired"})
            if self.trigger_mode == "token_error":
                return self._wrap({"code": "1030", "message": "refresh token"})
            if self.trigger_mode == "1003":
                return self._wrap({"code": "1003", "message": "clock skew"})
            if self.trigger_mode == "slow_1003":
                response = web.StreamResponse(status=200, headers={"Content-Type": "application/json"})
                await response.prepare(request)
                payload = json.dumps(
                    {"response": self._codec.encode_envelope(json.dumps({"code": "1003", "message": "clock skew"}))}
                ).encode()
                middle = len(payload) // 2
                await response.write(payload[:middle])
                await asyncio.sleep(self.slow_body_delay)
                await response.write(payload[middle:])
                await response.write_eof()
                return response
            if self.trigger_mode == "6024":
                return self._wrap({"code": "6024", "message": "busy"})
            if self.trigger_mode == "1009":
                return self._wrap({"code": "1009", "message": "service error"})
            if self.trigger_mode == "redirect":
                return web.Response(status=307, headers={"Location": "/redirected"})
            if self.trigger_mode == "poll_session_error":
                return self._wrap(self._enc({"requestSerial": "S1"}))
            if self.trigger_mode == "hang":
                self.trigger_started.set()
                await self.trigger_release.wait()
                return self._wrap(self._enc({"res": 2}))
            if self.trigger_mode == "lost":
                assert request.transport is not None
                request.transport.close()
                await asyncio.sleep(0)
                return web.Response(text="")
        if request.path in ("/control/remoteControlResult", "/control/remoteControlBatteryHeatResult"):
            if self.trigger_mode == "poll_session_error":
                return self._wrap({"code": "1002", "message": "expired"})
            return self._wrap(self._enc({"res": 2, "requestSerial": "S1"}))
        return web.Response(status=404)


@asynccontextmanager
async def _real_app() -> AsyncIterator[tuple[TestClient[web.Request, web.Application], StubByd, PybydCar]]:
    stub = StubByd()
    base_url = await stub.start()
    config = BydConfig(
        username="user@example.com",
        password=PASSWORD,
        control_pin=CONTROL_PIN,
        base_url=base_url,
        mqtt_enabled=False,
    )
    car = PybydCar(config, None)
    test_client = TestClient(TestServer(create_app(_fake_settings(), backend=car)))
    await test_client.start_server()
    try:
        yield test_client, stub, car
    finally:
        await test_client.close()
        await stub.close()


@asynccontextmanager
async def _hit_server() -> AsyncIterator[tuple[str, list[str]]]:
    hits: list[str] = []

    async def handler(request: web.Request) -> web.Response:
        hits.append(request.path)
        return web.Response(text="hit")

    app = web.Application()
    app.router.add_route("*", "/{tail:.*}", handler)
    server = TestServer(app)
    await server.start_server()
    try:
        yield str(server.make_url("/")).rstrip("/"), hits
    finally:
        await server.close()


def _guard(*, can_send: bool = True, deadline: float | None = None) -> CommandGuard:
    return CommandGuard(lambda: can_send, deadline=deadline)


def test_load_settings_refuses_missing_or_short_api_key(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("FAKE_CAR", "true")
    monkeypatch.delenv("API_KEY", raising=False)
    with pytest.raises(ConfigError):
        load_settings()
    monkeypatch.setenv("API_KEY", "a" * 31)
    with pytest.raises(ConfigError):
        load_settings()
    monkeypatch.setenv("API_KEY", "a" * 32)
    settings = load_settings()
    assert settings.api_key == "a" * 32
    assert settings.fake_car is True
    assert settings.allow_unlock is False


def test_load_settings_fake_car_needs_no_byd_credentials(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("API_KEY", API_KEY)
    monkeypatch.setenv("FAKE_CAR", "true")
    monkeypatch.delenv("BYD_USERNAME", raising=False)
    monkeypatch.delenv("BYD_PASSWORD", raising=False)
    settings = load_settings()
    assert settings.byd_config is None


def test_load_settings_forces_mqtt_off(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("API_KEY", API_KEY)
    monkeypatch.delenv("FAKE_CAR", raising=False)
    monkeypatch.setenv("BYD_USERNAME", "user@example.com")
    monkeypatch.setenv("BYD_PASSWORD", "secret")
    monkeypatch.setenv("BYD_MQTT_ENABLED", "true")
    settings = load_settings()
    assert settings.byd_config is not None
    assert settings.byd_config.mqtt_enabled is False


@pytest.mark.parametrize(
    ("method", "path"),
    [
        ("GET", "/status"),
        ("POST", "/lock"),
        ("POST", "/unlock"),
        ("POST", "/climate/start"),
        ("POST", "/climate/stop"),
        ("POST", "/seat-heating"),
        ("POST", "/steering-wheel-heating"),
        ("POST", "/battery-heating/on"),
        ("POST", "/battery-heating/off"),
        ("POST", "/find-car"),
        ("POST", "/flash-lights"),
        ("POST", "/close-windows"),
    ],
)
async def test_every_endpoint_checks_api_key(method: str, path: str) -> None:
    async with _fake_client() as test_client:
        missing = await test_client.request(method, path)
        assert missing.status == 401
        assert await missing.json() == {"code": "invalid_api_key", "message": "Wrong API key"}
        assert missing.headers["Cache-Control"] == "no-store"
        wrong = await test_client.request(method, path, headers={"X-API-Key": "b" * 32})
        assert wrong.status == 401


async def test_unlock_switch() -> None:
    async with _fake_client() as test_client:
        response = await test_client.post("/unlock", headers=VALID_HEADERS)
        assert response.status == 403
        assert await response.json() == {"code": "unlock_disabled", "message": "Unlock is disabled"}
        body = await (await test_client.get("/status", headers=VALID_HEADERS)).json()
        assert body["locked"] is True
        assert body["unlock_allowed"] is False
    async with _unlock_client() as test_client:
        response = await test_client.post("/unlock", headers=VALID_HEADERS)
        assert response.status == 200
        assert await response.json() == {"ok": True}
        body = await (await test_client.get("/status", headers=VALID_HEADERS)).json()
        assert body["locked"] is False


async def test_chunked_body_and_http_errors() -> None:
    async def chunked(payload: bytes) -> AsyncIterator[bytes]:
        yield payload

    async with _fake_client() as test_client:
        assert (await test_client.post("/seat-heating", headers=VALID_HEADERS, json={"on": True})).status == 200
        response = await test_client.post("/seat-heating", headers=VALID_HEADERS, data=chunked(b'{"on": false}'))
        assert response.status == 200
        body = await (await test_client.get("/status", headers=VALID_HEADERS)).json()
        assert body["seat_heating"] is False
        assert (await test_client.post("/seat-heating", headers=VALID_HEADERS)).status == 200
        body = await (await test_client.get("/status", headers=VALID_HEADERS)).json()
        assert body["seat_heating"] is True

        bad_json = await test_client.post(
            "/seat-heating", headers=VALID_HEADERS, data=b"{", skip_auto_headers={"Content-Type"}
        )
        assert bad_json.status == 400
        assert await bad_json.json() == {"code": "invalid_request", "message": "Bad request"}
        too_large = await test_client.post("/seat-heating", headers=VALID_HEADERS, data=b'{"on": true}' + b"x" * 2048)
        assert too_large.status == 413
        assert await too_large.json() == {"code": "payload_too_large", "message": "Body too large"}
        missing = await test_client.get("/missing", headers=VALID_HEADERS)
        assert missing.status == 404
        assert await missing.json() == {"code": "not_found", "message": "Not found"}
        wrong_method = await test_client.post("/status", headers=VALID_HEADERS)
        assert wrong_method.status == 405
        assert await wrong_method.json() == {"code": "method_not_allowed", "message": "Method not allowed"}
        assert missing.headers["Cache-Control"] == "no-store"


@pytest.mark.parametrize(
    ("mode", "status", "body"),
    [
        ("success", 200, {"ok": True}),
        ("failure", 502, {"code": "command_rejected", "message": "Car rejected command"}),
        ("pending", 504, {"code": "result_unknown", "message": "Result unknown"}),
        ("1009", 504, {"code": "result_unknown", "message": "Result unknown"}),
    ],
)
async def test_command_result_outcomes(mode: str, status: int, body: dict[str, Any]) -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.trigger_mode = mode
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == status
        assert await response.json() == body
        assert stub.trigger_count == 1


@pytest.mark.parametrize(
    ("mode", "reauth_path"),
    [("session_error", "/app/account/login"), ("token_error", "/app/token/refresh")],
)
async def test_replay_after_session_error_is_refused(mode: str, reauth_path: str) -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.trigger_mode = mode
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == 504
        assert await response.json() == {"code": "result_unknown", "message": "Result unknown"}
        assert stub.trigger_count == 1
        assert reauth_path in stub.paths[stub.paths.index("/control/remoteControl") + 1 :]


async def test_6024_replay_is_result_unknown(monkeypatch: pytest.MonkeyPatch) -> None:
    original_sleep = asyncio.sleep
    delays: list[float] = []

    async def fast_sleep(delay: float, result: Any = None) -> Any:
        delays.append(delay)
        return await original_sleep(min(delay, 0.05), result)

    monkeypatch.setattr(asyncio, "sleep", fast_sleep)
    async with _real_app() as (test_client, stub, _car):
        stub.trigger_mode = "6024"
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == 504
        assert await response.json() == {"code": "result_unknown", "message": "Result unknown"}
        assert stub.trigger_count == 1
        assert 5.0 in delays


async def test_slow_1003_replay_is_result_unknown() -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.trigger_mode = "slow_1003"
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == 504
        assert await response.json() == {"code": "result_unknown", "message": "Result unknown"}
        assert stub.trigger_count == 1


async def test_redirect_trigger_is_refused() -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.trigger_mode = "redirect"
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == 504
        assert await response.json() == {"code": "result_unknown", "message": "Result unknown"}
        assert stub.trigger_count == 1
        assert "/redirected" not in stub.paths


async def test_redirect_on_login_never_reaches_second_host() -> None:
    async with _real_app() as (test_client, stub, _car), _hit_server() as (other_url, hits):
        stub.login_redirect_url = f"{other_url}/steal"
        response = await test_client.get("/status", headers=VALID_HEADERS)
        assert response.status == 502
        assert await response.json() == {"code": "byd_unreachable", "message": "BYD unreachable"}
        assert hits == []


async def test_session_expiry_during_poll_relogs_next_request(monkeypatch: pytest.MonkeyPatch) -> None:
    original_sleep = asyncio.sleep

    async def fast_sleep(delay: float, result: Any = None) -> Any:
        return await original_sleep(min(delay, 0.05), result)

    monkeypatch.setattr(asyncio, "sleep", fast_sleep)
    async with _real_app() as (test_client, stub, _car):
        stub.trigger_mode = "poll_session_error"
        first = await test_client.post("/lock", headers=VALID_HEADERS)
        assert first.status == 504
        assert await first.json() == {"code": "result_unknown", "message": "Result unknown"}
        assert stub.trigger_count == 1
        assert stub.paths.count("/app/account/login") == 1
        stub.trigger_mode = "success"
        second = await test_client.post("/lock", headers=VALID_HEADERS)
        assert second.status == 200
        assert stub.paths.count("/app/account/login") == 2


async def test_selected_vin_survives_reversed_vehicle_order() -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.vehicles = [VIN]
        stub.trigger_mode = "lost"
        first = await test_client.post("/lock", headers=VALID_HEADERS)
        assert first.status == 504
        assert stub.trigger_inners[-1]["vin"] == VIN
        stub.vehicles = [OTHER_VIN, VIN]
        stub.trigger_mode = "success"
        second = await test_client.post("/lock", headers=VALID_HEADERS)
        assert second.status == 200
        assert stub.trigger_inners[-1]["vin"] == VIN
        assert stub.paths.count("/app/account/login") == 2


async def test_selected_vin_missing_from_account_does_not_select_another() -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.vehicles = [VIN]
        assert (await test_client.post("/lock", headers=VALID_HEADERS)).status == 200
        stub.vehicles = [VIN, OTHER_VIN]
        stub.trigger_mode = "lost"
        assert (await test_client.post("/lock", headers=VALID_HEADERS)).status == 504
        triggers = stub.trigger_count
        stub.vehicles = [OTHER_VIN]
        stub.trigger_mode = "success"
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == 502
        assert await response.json() == {"code": "byd_error", "message": "Car not in account"}
        assert stub.trigger_count == triggers


async def test_multiple_vehicles_without_configured_vin_returns_error() -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.vehicles = [VIN, OTHER_VIN]
        for response in (
            await test_client.get("/status", headers=VALID_HEADERS),
            await test_client.post("/lock", headers=VALID_HEADERS),
        ):
            assert response.status == 502
            assert await response.json() == {"code": "byd_error", "message": "Set BYD_VIN on server"}
        assert stub.trigger_count == 0


async def test_timeout_after_trigger_discards_client(monkeypatch: pytest.MonkeyPatch) -> None:
    async with _real_app() as (test_client, stub, _car):
        assert (await test_client.post("/lock", headers=VALID_HEADERS)).status == 200
        assert stub.paths.count("/app/account/login") == 1
        monkeypatch.setattr(server_app, "COMMAND_TIMEOUT_SECONDS", 0.05)
        stub.trigger_mode = "hang"
        first = await test_client.post("/lock", headers=VALID_HEADERS)
        assert first.status == 504
        assert await first.json() == {"code": "result_unknown", "message": "Result unknown"}
        stub.trigger_release.set()
        await asyncio.sleep(0.01)
        monkeypatch.setattr(server_app, "COMMAND_TIMEOUT_SECONDS", 5.0)
        stub.trigger_mode = "success"
        second = await test_client.post("/lock", headers=VALID_HEADERS)
        assert second.status == 200
        assert stub.paths.count("/app/account/login") == 2


async def test_lost_trigger_response_is_unknown() -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.trigger_mode = "lost"
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == 504
        assert await response.json() == {"code": "result_unknown", "message": "Result unknown"}
        assert stub.trigger_count == 1


async def test_disconnect_or_expired_deadline_before_send() -> None:
    import time

    async with _real_app() as (_test_client, stub, car):
        with pytest.raises(ApiError) as exc_info:
            await car.run(Command.LOCK, guard=_guard(can_send=False))
        assert exc_info.value.code == "command_not_sent"
        assert stub.trigger_count == 0
        with pytest.raises(ApiError) as exc_info:
            await car.run(Command.LOCK, guard=_guard(deadline=time.monotonic() - 1))
        assert exc_info.value.code == "command_not_sent"
        assert stub.trigger_count == 0


async def test_temporary_capability_failure_is_retried_on_next_request() -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.latest_config_codes = ["1008", "0"]
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == 503
        assert await response.json() == {"code": "capability_unavailable", "message": "Capabilities unavailable"}
        assert stub.trigger_count == 0
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == 200
        assert stub.trigger_count == 1
        assert stub.paths.count("/vehicle/vehicleswitch/getLatestConfig") == 2


async def test_climate_start_uses_hvac_temp_offset() -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.hvac_payload = {"vdeTempRangeMin": 17.0, "vdeTempRangeMax": 33.0}
        response = await test_client.post("/climate/start", headers=VALID_HEADERS)
        assert response.status == 200
        params = json.loads(stub.trigger_inners[-1]["controlParamsMap"])
        assert params["mainSettingTemp"] == 5


async def test_command_waits_for_status_and_second_command_is_busy() -> None:
    async with _real_app() as (test_client, stub, _car):
        stub.block_realtime = True
        status_task = asyncio.create_task(test_client.get("/status", headers=VALID_HEADERS))
        await asyncio.wait_for(stub.realtime_started.wait(), timeout=1)
        first = asyncio.create_task(test_client.post("/lock", headers=VALID_HEADERS))
        await asyncio.sleep(0.05)
        second = await test_client.post("/lock", headers=VALID_HEADERS)
        assert second.status == 503
        assert await second.json() == {"code": "busy", "message": "Command in progress"}
        assert stub.trigger_count == 0
        stub.realtime_release.set()
        assert (await asyncio.wait_for(status_task, timeout=1)).status == 200
        assert (await asyncio.wait_for(first, timeout=1)).status == 200
        assert stub.trigger_count == 1


async def test_command_timing_out_while_waiting_for_status_is_not_sent(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(server_app, "COMMAND_TIMEOUT_SECONDS", 0.05)
    async with _real_app() as (test_client, stub, _car):
        stub.block_realtime = True
        status_task = asyncio.create_task(test_client.get("/status", headers=VALID_HEADERS))
        await asyncio.wait_for(stub.realtime_started.wait(), timeout=1)
        response = await test_client.post("/lock", headers=VALID_HEADERS)
        assert response.status == 504
        assert await response.json() == {"code": "command_not_sent", "message": "Command not sent"}
        assert stub.trigger_count == 0
        stub.realtime_release.set()
        assert (await asyncio.wait_for(status_task, timeout=1)).status == 200


def test_status_non_finite_and_out_of_range_values_become_null() -> None:
    status = status_from_realtime(
        VehicleRealtimeData.model_validate({"elecPercent": "Infinity", "enduranceMileage": "Infinity"}),
        GpsInfo.model_validate({"latitude": "Infinity", "longitude": 10}),
    )
    assert status.battery_percent is None
    assert status.range_km is None
    assert status.latitude is None
    assert status.longitude is None
    bad_coords = status_from_realtime(None, GpsInfo.model_validate({"latitude": 95, "longitude": 10}))
    assert bad_coords.latitude is None
    assert bad_coords.longitude is None
    json.dumps(status.as_json(), allow_nan=False)


def test_status_mapping() -> None:
    assert status_from_realtime(VehicleRealtimeData.model_validate({}), GpsInfo.model_validate({})).as_json() == {
        "battery_percent": None,
        "range_km": None,
        "locked": None,
        "climate": None,
        "seat_heating": None,
        "steering_wheel_heating": None,
        "battery_heating": None,
        "latitude": None,
        "longitude": None,
        "updated_at": None,
    }
    status = status_from_realtime(
        VehicleRealtimeData.model_validate(
            {
                "elecPercent": -1,
                "enduranceMileage": -1,
                "enduranceMileageV2": 200,
                "enduranceMileageV2Unit": "miles",
                "evEndurance": 300,
                "batteryHeatState": -1,
                "airRunState": 7,
                "mainSeatHeatState": 0,
                "steeringWheelHeatState": 0,
                "time": 1700000000,
            }
        ),
        GpsInfo.model_validate({"latitude": 0.0, "longitude": 0.0}),
    )
    assert status.as_json()["range_km"] is None
    assert status.as_json()["updated_at"] == 1700000000
    assert status.as_json()["battery_heating"] is None
    assert status.as_json()["climate"] is None
    assert (
        status_from_realtime(
            VehicleRealtimeData.model_validate({"enduranceMileageV2": 200, "enduranceMileageV2Unit": "km"}),
            None,
        ).range_km
        == 200
    )


@pytest.mark.parametrize(
    ("payload", "expected"),
    [
        (
            {
                "leftFrontDoorLock": 2,
                "rightFrontDoorLock": 2,
                "leftRearDoorLock": 2,
                "rightRearDoorLock": 2,
            },
            True,
        ),
        (
            {
                "leftFrontDoorLock": 2,
                "rightFrontDoorLock": 2,
                "leftRearDoorLock": 2,
                "rightRearDoorLock": 2,
                "slidingDoorLock": -1,
            },
            True,
        ),
        (
            {
                "leftFrontDoorLock": 2,
                "rightFrontDoorLock": 2,
                "leftRearDoorLock": 2,
                "rightRearDoorLock": 2,
                "slidingDoorLock": 1,
            },
            False,
        ),
        (
            {
                "leftFrontDoorLock": 1,
                "rightFrontDoorLock": -1,
                "leftRearDoorLock": -1,
                "rightRearDoorLock": -1,
            },
            False,
        ),
        (
            {
                "leftFrontDoorLock": 2,
                "rightFrontDoorLock": -1,
                "leftRearDoorLock": -1,
                "rightRearDoorLock": -1,
            },
            None,
        ),
        (
            {
                "leftFrontDoorLock": 2,
                "rightFrontDoorLock": 2,
                "leftRearDoorLock": 2,
                "rightRearDoorLock": 0,
            },
            None,
        ),
        ({}, None),
    ],
)
def test_locked_state(payload: dict[str, Any], expected: bool | None) -> None:
    assert status_from_realtime(VehicleRealtimeData.model_validate(payload), None).locked is expected
