import asyncio
import base64
import contextlib
import hashlib
import io
import os
import re
import secrets
import shlex
import sys

import aiohttp
from aiohttp import web

from relay import create_app, DEVICES, FILE_DEVICES, FILE_CHUNK


DIRECTORY = "/data/local/tmp/ls_relay_test_20270101"
BINARY = DIRECTORY + "/LS_KTool"
DEVICE_ID = "relay-integration-test"


async def adb(serial, *arguments):
    process = await asyncio.create_subprocess_exec("adb", "-s", serial, *arguments, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE)
    output, errors = await process.communicate()
    if process.returncode:
        raise RuntimeError("ADB command failed: " + errors.decode(errors="replace"))
    return output.decode("utf-8", errors="replace")


async def root(serial, command):
    return await adb(serial, "shell", "su -c '" + command + "'")


async def stop_device(serial):
    for process_id in (await root(serial, "pidof LS_KTool || true")).split():
        command = await root(serial, f"cat /proc/{int(process_id)}/cmdline 2>/dev/null || true")
        if command.split("\0")[0] == BINARY:
            await root(serial, f"kill {int(process_id)}")


async def wait_connected(app, relay_url, connected=True):
    async with asyncio.timeout(45), aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=10)) as client:
        while True:
            if app is not None:
                online = DEVICE_ID in app[DEVICES]
            else:
                async with client.get(relay_url + "/devices") as response:
                    response.raise_for_status()
                    online = any(device["id"] == DEVICE_ID for device in (await response.json())["devices"])
            if online == connected:
                return
            await asyncio.sleep(0.1)


async def start_device(serial, app, relay_url):
    await root(serial, f"cd {DIRECTORY}; export LS_RELAY_URL={relay_url} LS_DEVICE_ID={DEVICE_ID}; printf 5 | {BINARY}")
    await wait_connected(app, relay_url)
    text = await root(serial, f"cat {DIRECTORY}/log.txt")
    match = re.search(r"Authorization: Bearer ([a-f0-9]{64})", text)
    if match is None:
        raise RuntimeError("Device did not produce a startup key")
    return match[1]


async def verify_file_transfer(client, base, headers, help_info):
    source = DIRECTORY + "/transfer 'source.bin"
    destination = DIRECTORY + "/transfer 'destination.bin"
    limit = help_info["limits"]["shell_command_bytes"]
    block_size = help_info["chunked"]["chunk_size_bytes"]
    direct = help_info["workflow"]
    initialize, read_block, append_block = help_info["chunked"]["workflow"]

    async def execute(command, output_limit=65536, expected_success=True):
        async with client.post(base + "/api/rpc", headers=headers, json={
            "operation": "shell.execute",
            "params": {"command": command, "timeout_ms": 10000, "max_output_bytes": output_limit},
        }) as response:
            assert response.status == 200
            result = await response.json()
        data = result.get("data", {})
        if expected_success:
            assert result["ok"] and data["exit_code"] == 0 and not data["timed_out"] and not data["truncated"], "Transfer command failed"
        else:
            assert not result["ok"], "Invalid transfer unexpectedly succeeded"
        return data.get("stdout", "")

    async def step(template, encoded="", index=0, expected_success=True):
        command = template["request"]["params"]["command"]
        command = command.replace("'SOURCE_FILE'", shlex.quote(source)).replace("'DEST_FILE'", shlex.quote(destination))
        command = command.replace("'BASE64_DATA'", shlex.quote(encoded)).replace("CHUNK_INDEX", str(index))
        assert len(command.encode("utf-8")) <= limit, "Encoded block exceeds the command limit"
        return await execute(command, expected_success=expected_success)

    try:
        for size in (0, 17, block_size, block_size * 2 + 17):
            expected = b"\0" * (size - 4) + b"\xff\x80\0A" if size else b""
            if size:
                await execute(f"set -e; head -c {size - 4} /dev/zero > {shlex.quote(source)}; printf '\\377\\200\\000A' >> {shlex.quote(source)}")
            else:
                await execute(f": > {shlex.quote(source)}")
            await execute(f"printf stale > {shlex.quote(destination)}")
            if size < block_size:
                encoded = await step(direct[0])
                assert base64.b64decode("".join(encoded.split()), validate=True) == expected
                await step(direct[1], encoded)
            else:
                await step(initialize)
                index = 0
                while True:
                    encoded = await step(read_block, index=index)
                    decoded = base64.b64decode("".join(encoded.split()), validate=True)
                    assert decoded == expected[index * block_size:(index + 1) * block_size]
                    if not decoded:
                        break
                    if index == 0:
                        await step(append_block, encoded, index=1, expected_success=False)
                    await step(append_block, encoded, index=index)
                    await step(append_block, encoded, index=index, expected_success=False)
                    index += 1
                    if len(decoded) < block_size:
                        break
            actual = await execute(f"base64 {shlex.quote(destination)}", output_limit=1048576)
            assert base64.b64decode("".join(actual.split()), validate=True) == expected, "Reconstructed file differs from source"
        await execute(f"rm -f {shlex.quote(source)}")
        await step(read_block, expected_success=False)
        await execute(":" + " " * (limit - 1))
        await execute(":" + " " * limit, expected_success=False)
        print("File transfer: empty/binary/exact-block/multi-block, append ordering, missing source and command limit: PASS")
    finally:
        await execute(f"rm -f {shlex.quote(source)} {shlex.quote(destination)}")


async def verify(serial, binary, relay_url=None):
    app = None
    runner = None
    if relay_url is None:
        relay_url = "http://127.0.0.1:19494"
        app = create_app()
        runner = web.AppRunner(app, access_log=None)
        await runner.setup()
        await web.TCPSite(runner, "127.0.0.1", 19494).start()
    elif not re.fullmatch(r"http://[A-Za-z0-9.-]+:[0-9]{1,5}", relay_url):
        raise ValueError("Expected an HTTP host and port without a path")
    installed_reverse = False
    owns_test_instance = False
    try:
        listeners = await root(serial, "ss -lnt | grep :9494 || true")
        if listeners.strip():
            raise RuntimeError("Device port 9494 is already occupied; existing service was not changed")
        if app is not None:
            mappings = await adb(serial, "reverse", "--list")
            if "tcp:19494" in mappings:
                raise RuntimeError("ADB reverse port 19494 is already in use")
            await adb(serial, "reverse", "tcp:19494", "tcp:19494")
            installed_reverse = True
        await root(serial, f"mkdir -p {DIRECTORY}")
        temporary = "/data/local/tmp/ls_relay_upload_20270101"
        await adb(serial, "push", os.path.abspath(binary), temporary)
        await root(serial, f"cp {temporary} {BINARY} && chmod 755 {BINARY} && rm {temporary}")
        owns_test_instance = True
        key = await start_device(serial, app, relay_url)
        base = f"{relay_url}/devices/{DEVICE_ID}"
        async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=20)) as client:
            for headers in ({}, {"Authorization": "Bearer invalid"}):
                async with client.get(base + "/health", headers=headers) as response:
                    assert response.status == 401, "Missing or wrong key was not rejected"
            headers = {"Authorization": "Bearer " + key}
            async with client.get(base + "/health", headers=headers) as response:
                assert response.status == 200, "Authorized health failed"
                assert (await response.json())["ok"]
            async with client.get(base + "/api/rpc", headers=headers) as response:
                assert response.status == 200
                rpc_help = await response.json()
                assert "shell.execute" in rpc_help["operations"]
            async with client.post(base + "/api/rpc", headers=headers, json={"operation": "shell.execute", "params": {"command": "printf relay-ok"}}) as response:
                result = await response.json()
                assert response.status == 200 and result["ok"]
                assert result["data"]["stdout"] == "relay-ok", "RPC response body mismatch"
            print("Android relay: missing/wrong key 401, authorized health/help/RPC: PASS")
            await verify_file_transfer(client, base, headers, rpc_help["file_transfer"])
            if app is not None:
                await app[DEVICES][DEVICE_ID].socket.close()
                await wait_connected(app, relay_url)
                async with client.get(base + "/health", headers=headers) as response:
                    assert response.status == 200, "Automatic reconnection failed"
                print("Android relay: automatic reconnection preserves current startup key: PASS")
            await stop_device(serial)
            await wait_connected(app, relay_url, connected=False)
            next_key = await start_device(serial, app, relay_url)
            assert next_key != key, "Startup key was reused"
            async with client.get(base + "/health", headers=headers) as response:
                assert response.status == 401, "Previous startup key remained valid"
            async with client.get(base + "/health", headers={"Authorization": "Bearer " + next_key}) as response:
                assert response.status == 200
            print("Android relay: restart rotates the key and rejects the previous key: PASS")
    finally:
        if owns_test_instance:
            await stop_device(serial)
        if installed_reverse:
            await adb(serial, "reverse", "--remove", "tcp:19494")
        if runner is not None:
            await runner.cleanup()


async def verify_file_channel(serial, binary, relay_url=None, sizes=None):
    directory = "/data/local/tmp/ls_file_channel_" + secrets.token_hex(8)
    device_id = "file-test-" + secrets.token_hex(8)
    runner = None
    app = None
    process = None
    errors = None
    reverse = False
    if relay_url is None:
        relay_url = "http://127.0.0.1:19495"
        app = create_app()
        runner = web.AppRunner(app, access_log=None)
        await runner.setup()
        await web.TCPSite(runner, "127.0.0.1", 19495).start()
    try:
        if app is not None:
            if "tcp:19495" in await adb(serial, "reverse", "--list"):
                raise RuntimeError("ADB reverse port 19495 is already in use")
            await adb(serial, "reverse", "tcp:19495", "tcp:19495")
            reverse = True
        await adb(serial, "shell", "mkdir", directory)
        await adb(serial, "push", os.path.abspath(binary), directory + "/probe")
        await adb(serial, "shell", "chmod", "755", directory + "/probe")
        process = await asyncio.create_subprocess_exec(
            "adb", "-s", serial, "shell", "-T", directory + "/probe", relay_url, device_id,
            stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
        )
        errors = asyncio.create_task(process.stderr.read())
        key = (await asyncio.wait_for(process.stdout.readline(), 15)).decode().strip()
        assert re.fullmatch(r"[a-f0-9]{64}", key), "Probe did not produce a key"
        headers = {"Authorization": "Bearer " + key}
        url = f"{relay_url}/devices/{device_id}/files"
        path = directory + "/file with spaces \u4e2d\u6587.bin"
        trace = aiohttp.TraceConfig()

        async def upload_chunk_sent(session, context, params):
            if context.trace_request_ctx is not None:
                context.trace_request_ctx["queued"] += len(params.chunk)

        trace.on_request_chunk_sent.append(upload_chunk_sent)
        async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=180), trace_configs=[trace]) as client:
            client._retry_connection = False
            async with asyncio.timeout(30):
                while True:
                    async with client.get(url, params={"path": path}, headers=headers) as response:
                        if response.status != 503:
                            assert response.status == 404, "File channel open failed"
                            break
                    await asyncio.sleep(0.1)
            for request_headers in ({}, {"Authorization": "Bearer invalid"}):
                async with client.put(url, params={"path": path}, headers=request_headers, data=b"denied") as response:
                    assert response.status == 401, "Unauthorized upload was not rejected"
            async with client.get(url, params={"path": "/dev/null"}, headers=headers) as response:
                assert response.status == 400, "Special file was not rejected"
            for size in sizes if sizes is not None else (0, 17, FILE_CHUNK * 81 + 19):
                content = (bytes(range(256)) * ((size + 255) // 256))[:size]
                print(f"Dedicated file channel: testing {size} bytes", flush=True)
                started = asyncio.get_running_loop().time()
                progress = {"queued": 0}
                try:
                    async with client.put(url, params={"path": path, "overwrite": "1"}, headers=headers, data=io.BytesIO(content), expect100=True, trace_request_ctx=progress) as response:
                        result = await response.json()
                        assert response.status == 201 and result.get("bytes") == size, f"Binary upload failed: HTTP {response.status}, {result.get('error', '')}"
                except (aiohttp.ClientError, TimeoutError):
                    elapsed = asyncio.get_running_loop().time() - started
                    print(f"Dedicated file channel: upload failed after {elapsed:.2f}s; body bytes queued={progress['queued']}", flush=True)
                    try:
                        async with client.get(url, params={"path": directory + "/missing-diagnostic"}, headers=headers, timeout=aiohttp.ClientTimeout(total=10)) as response:
                            await response.read()
                            print(f"Dedicated file channel: device check before cleanup: HTTP {response.status}", flush=True)
                    except (aiohttp.ClientError, TimeoutError) as error:
                        print(f"Dedicated file channel: device check before cleanup: {type(error).__name__}", flush=True)
                    raise
                elapsed = asyncio.get_running_loop().time() - started
                print(f"Dedicated file channel: upload {size} bytes confirmed in {elapsed:.2f}s", flush=True)
                digest = hashlib.sha256()
                received = 0
                async with client.get(url, params={"path": path}, headers=headers) as response:
                    assert response.status == 200 and int(response.headers["Content-Length"]) == size
                    async for block in response.content.iter_chunked(FILE_CHUNK):
                        digest.update(block)
                        received += len(block)
                assert received == size and digest.digest() == hashlib.sha256(content).digest(), "Downloaded file mismatch"
                print(f"Dedicated file channel: upload/download {size} bytes: PASS")
            async with client.put(url, params={"path": path}, headers=headers, data=b"must-not-overwrite") as response:
                assert response.status == 409, "Existing file was overwritten without permission"
            sending = asyncio.Event()
            never = asyncio.Event()

            async def interrupted_body():
                yield b"partial upload"
                sending.set()
                await never.wait()

            request = asyncio.create_task(client.put(url, params={"path": path, "overwrite": "1"}, headers=headers, data=interrupted_body()))
            await asyncio.wait_for(sending.wait(), 10)
            request.cancel()
            with contextlib.suppress(asyncio.CancelledError, aiohttp.ClientError):
                await request
            async with client.get(url, params={"path": path}, headers=headers) as response:
                assert response.status == 200
                assert hashlib.sha256(await response.read()).digest() == hashlib.sha256(content).digest(), "Interrupted upload changed destination"
            print("Dedicated file channel: authentication, overwrite protection and interrupted upload: PASS")
    finally:
        if process is not None:
            process.stdin.close()
            await asyncio.wait_for(process.wait(), 20)
        if errors is not None:
            diagnostics = await errors
            if sys.exc_info()[0] is not None:
                print(diagnostics.decode("utf-8", errors="replace"), file=sys.stderr)
        await adb(serial, "shell", "rm", "-rf", directory)
        if reverse:
            await adb(serial, "reverse", "--remove", "tcp:19495")
        if runner is not None:
            await runner.cleanup()


if __name__ == "__main__":
    if sys.argv[1] == "--files-only":
        asyncio.run(verify_file_channel(sys.argv[2], sys.argv[3], sys.argv[4] if len(sys.argv) > 4 else None))
    else:
        asyncio.run(verify(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else None))