import asyncio
import base64
import binascii
import json
import os
import re
import secrets
from dataclasses import dataclass, field

from aiohttp import web


DEVICE_ID = re.compile(r"[a-z0-9][a-z0-9-]{0,63}\Z")
MAX_BODY = 16 * 1024 * 1024
MAX_FRAME = 24 * 1024 * 1024
MAX_PENDING = 32
HOP_HEADERS = {
    "connection", "keep-alive", "proxy-authenticate", "proxy-authorization",
    "te", "trailer", "transfer-encoding", "upgrade", "content-length",
}
DEVICES = web.AppKey("devices", dict)
TIMEOUT = web.AppKey("request_timeout", float)


@dataclass
class Device:
    socket: web.WebSocketResponse
    mode: str
    pending: dict = field(default_factory=dict)


def json_reply(payload, status=200):
    return web.json_response(payload, status=status, headers={"Cache-Control": "no-store"})


def forwarded_headers(headers):
    excluded = HOP_HEADERS | {part.strip().lower() for part in headers.get("connection", "").split(",")}
    return {name.lower(): value for name, value in headers.items() if name.lower() not in excluded}


async def help_request(request):
    return json_reply({
        "service": "LS_KTool relay",
        "devices": "/devices",
        "device_connection": "/connect/{device_id}?mode=mcp|rpc",
        "requests": {
            "mcp": "/devices/{device_id}/mcp",
            "rpc": "/devices/{device_id}/api/rpc",
            "health": "/devices/{device_id}/health",
        },
        "authorization": "Authorization: Bearer <startup-key-from-device-log>",
        "key_owner": "LS_KTool generates and validates a fresh key on each startup. The relay does not validate or persist keys.",
        "rpc_help": "GET the selected device's /api/rpc with its startup key before sending POST requests.",
        "example": 'curl -H "Authorization: Bearer $LS_KEY" http://69.165.75.54:9494/devices/$DEVICE_ID/health',
        "mcp_config": {"type": "http", "url": "http://69.165.75.54:9494/devices/<device_id>/mcp", "headers": {"Authorization": "Bearer <startup-key>"}},
        "limits": {"body_bytes": MAX_BODY, "pending_per_device": MAX_PENDING, "request_timeout_seconds": request.app[TIMEOUT]},
        "warning": "Plain HTTP does not protect the key or request contents from network observers. Device IDs are routing labels, not authentication.",
    })


async def list_devices(request):
    return json_reply({"devices": [
        {"id": device_id, "mode": device.mode, "online": True,
         "url": f"/devices/{device_id}/{'mcp' if device.mode == 'mcp' else 'api/rpc'}",
         "health": f"/devices/{device_id}/health"}
        for device_id, device in sorted(request.app[DEVICES].items())
        if not device.socket.closed
    ]})


async def connect_device(request):
    device_id = request.match_info["device_id"]
    mode = request.query.get("mode")
    if not DEVICE_ID.fullmatch(device_id) or mode not in {"mcp", "rpc"}:
        return json_reply({"error": "Invalid device ID or mode"}, 400)
    if device_id in request.app[DEVICES]:
        return json_reply({"error": "Device ID is already connected"}, 409)
    socket = web.WebSocketResponse(heartbeat=20, max_msg_size=MAX_FRAME, compress=False)
    device = Device(socket, mode)
    request.app[DEVICES][device_id] = device
    try:
        await socket.prepare(request)
        async for message in socket:
            if message.type != web.WSMsgType.TEXT:
                continue
            try:
                response = json.loads(message.data)
                if not isinstance(response, dict) or not isinstance(response.get("id"), str):
                    raise ValueError("Invalid response envelope")
                future = device.pending.get(response["id"])
                if future is not None and not future.done():
                    future.set_result(response)
            except (ValueError, TypeError):
                await socket.close(code=1008, message=b"Invalid relay response")
                break
    finally:
        if request.app[DEVICES].get(device_id) is device:
            del request.app[DEVICES][device_id]
        for future in device.pending.values():
            if not future.done():
                future.set_exception(ConnectionError("Device disconnected"))
    return socket


async def forward_request(request):
    device_id = request.match_info["device_id"]
    path = "/" + request.match_info["path"]
    if not DEVICE_ID.fullmatch(device_id) or path not in {"/mcp", "/api/rpc", "/health"}:
        return json_reply({"error": "Unknown device path"}, 404)
    device = request.app[DEVICES].get(device_id)
    if device is None or device.socket.closed:
        return json_reply({"error": "Device is offline"}, 503)
    if len(device.pending) >= MAX_PENDING:
        return json_reply({"error": "Device request queue is full"}, 429)
    request_id = secrets.token_hex(16)
    future = asyncio.get_running_loop().create_future()
    device.pending[request_id] = future
    try:
        async with asyncio.timeout(request.app[TIMEOUT]):
            body = await request.read()
            headers = forwarded_headers(request.headers)
            headers["host"] = "127.0.0.1:9494"
            await device.socket.send_json({
                "type": "request", "id": request_id, "method": request.method,
                "path": path, "headers": headers,
                "body": base64.b64encode(body).decode("ascii"),
            })
            response = await future
        status = response.get("status")
        headers = response.get("headers")
        if type(status) is not int or not 200 <= status <= 599 or not isinstance(headers, dict):
            raise ValueError("Invalid HTTP response")
        if any(not isinstance(name, str) or not isinstance(value, str) or "\r" in name + value or "\n" in name + value for name, value in headers.items()):
            raise ValueError("Invalid response headers")
        body = base64.b64decode(response["body"], validate=True)
        if len(body) > MAX_BODY:
            raise ValueError("Response is too large")
        headers = forwarded_headers(headers)
        headers["cache-control"] = "no-store"
        return web.Response(status=status, headers=headers, body=body)
    except TimeoutError:
        return json_reply({"error": "Device response timed out; the operation may still be running. Do not blindly retry mutating requests."}, 504)
    except (ConnectionError, OSError):
        return json_reply({"error": "Device disconnected; the operation may already have executed"}, 502)
    except (ValueError, TypeError, KeyError, binascii.Error):
        return json_reply({"error": "Invalid device response"}, 502)
    finally:
        device.pending.pop(request_id, None)
        future.cancel()


async def shutdown(app):
    await asyncio.gather(*(device.socket.close(code=1001, message=b"Server shutdown") for device in list(app[DEVICES].values())))


def create_app(request_timeout=210.0):
    app = web.Application(client_max_size=MAX_BODY)
    app[DEVICES] = {}
    app[TIMEOUT] = request_timeout
    app.router.add_get("/", help_request)
    app.router.add_get("/help", help_request)
    app.router.add_get("/devices", list_devices)
    app.router.add_get("/connect/{device_id}", connect_device)
    app.router.add_route("*", "/devices/{device_id}/{path:.*}", forward_request)
    app.on_shutdown.append(shutdown)
    return app


if __name__ == "__main__":
    web.run_app(create_app(), host=os.getenv("LS_RELAY_HOST", "0.0.0.0"), port=int(os.getenv("LS_RELAY_PORT", "9494")), access_log=None)