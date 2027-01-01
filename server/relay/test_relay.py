import asyncio
import base64
import unittest

from aiohttp.test_utils import AioHTTPTestCase

from relay import create_app, DEVICES


class RelayTest(AioHTTPTestCase):
    async def get_application(self):
        return create_app(request_timeout=0.2)

    async def test_help_and_offline(self):
        response = await self.client.get("/")
        self.assertIn("authorization", await response.json())
        response = await self.client.get("/devices/missing/health")
        self.assertEqual(response.status, 503)

    async def test_device_routing_and_authorization_passthrough(self):
        first = await self.client.ws_connect("/connect/phone-a?mode=rpc")
        second = await self.client.ws_connect("/connect/phone-b?mode=mcp")
        response = await self.client.get("/devices")
        devices = (await response.json())["devices"]
        self.assertEqual([entry["id"] for entry in devices], ["phone-a", "phone-b"])
        self.assertNotIn("key", str(devices))
        request = asyncio.create_task(self.client.post("/devices/phone-a/api/rpc", data=b'{"op":"test"}', headers={"Authorization": "Bearer test-only-key"}))
        envelope = await first.receive_json()
        self.assertEqual(envelope["headers"]["authorization"], "Bearer test-only-key")
        self.assertEqual(envelope["path"], "/api/rpc")
        self.assertEqual(base64.b64decode(envelope["body"]), b'{"op":"test"}')
        await first.send_json({"id": envelope["id"], "status": 401, "headers": {"WWW-Authenticate": "Bearer"}, "body": base64.b64encode(b"denied").decode()})
        response = await request
        self.assertEqual(response.status, 401)
        self.assertEqual(response.headers["WWW-Authenticate"], "Bearer")
        self.assertEqual(await response.read(), b"denied")
        await first.close()
        await second.close()

    async def test_timeout_disconnect_and_duplicate(self):
        socket = await self.client.ws_connect("/connect/phone-a?mode=rpc")
        duplicate = await self.client.get("/connect/phone-a?mode=rpc")
        self.assertEqual(duplicate.status, 409)
        response = await self.client.get("/devices/phone-a/health")
        self.assertEqual(response.status, 504)
        await socket.receive_json()
        self.assertEqual(len(self.app[DEVICES]["phone-a"].pending), 0)
        request = asyncio.create_task(self.client.get("/devices/phone-a/health"))
        await socket.receive_json()
        await socket.close()
        response = await request
        self.assertEqual(response.status, 502)

    async def test_no_key_is_still_forwarded_to_device(self):
        socket = await self.client.ws_connect("/connect/phone-a?mode=rpc")
        request = asyncio.create_task(self.client.get("/devices/phone-a/health"))
        envelope = await socket.receive_json()
        self.assertNotIn("authorization", envelope["headers"])
        await socket.send_json({"id": envelope["id"], "status": 401, "headers": {}, "body": ""})
        self.assertEqual((await request).status, 401)
        await socket.close()

    async def test_mcp_headers_and_notification_response(self):
        socket = await self.client.ws_connect("/connect/phone-mcp?mode=mcp")
        request = asyncio.create_task(self.client.post(
            "/devices/phone-mcp/mcp",
            headers={"Authorization": "Bearer test-only-key", "MCP-Protocol-Version": "2025-06-18"},
            json={"jsonrpc": "2.0", "method": "notifications/initialized"},
        ))
        envelope = await socket.receive_json()
        self.assertEqual(envelope["path"], "/mcp")
        self.assertEqual(envelope["headers"]["mcp-protocol-version"], "2025-06-18")
        self.assertNotIn("origin", envelope["headers"])
        await socket.send_json({"id": envelope["id"], "status": 202, "headers": {}, "body": ""})
        response = await request
        self.assertEqual(response.status, 202)
        self.assertEqual(await response.read(), b"")
        await socket.close()


if __name__ == "__main__":
    unittest.main()